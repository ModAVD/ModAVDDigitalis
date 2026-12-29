# SPDX-License-Identifier: Apache-2.0
"""Persistent per-ELF worker, recover at the next encoding after a failing sample."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import signal
import struct
import subprocess
import sys
import time
import zlib
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle, fp_observer, observed_failures, sigill_protocol, severity, guest_caps, known_outcomes


class ProbeError(RuntimeError): pass


class TerminalGuestFault(ProbeError):
    """Early failure, never an accepted SIGILL receipt."""
    LINE=re.compile(r"\bGuest signal (\d+) \(fault_addr=0x([0-9a-f]+), pc=0x([0-9a-f]+)\) has no guest handler$")
    def __init__(self,line):
        self.line=line
        number,address,pc=self.LINE.search(line).groups()
        self.fault={"number":int(number),"address":int(address,16),"pc":int(pc,16)}
        super().__init__("terminal guest diagnostic without protocol receipt: "+line)


class GuestDiagnostic:
    TERMINAL=re.compile(r"\bGuest signal [0-9]+ \(fault_addr=0x[0-9a-f]+, pc=0x[0-9a-f]+\) has no guest handler$")
    def __init__(self):
        self.partial=b""
    def feed(self,data):
        sys.stderr.buffer.write(data)
        sys.stderr.buffer.flush()
        lines=(self.partial+data).split(b"\n")
        self.partial=lines.pop()
        for b in lines:
            line=b.decode("utf-8","replace").rstrip("\r")
            if self.TERMINAL.search(line):
                raise TerminalGuestFault(line)
        if len(self.partial)>65536:
            raise ProbeError("unterminated guest diagnostic")


def strict_read(fd,size,timeout=60,stderr_fd=None,diagnostics=None):
    deadline=time.monotonic()+timeout
    out=bytearray()
    while len(out)<size:
        fds=[fd]+([stderr_fd] if stderr_fd is not None else [])
        ready=select.select(fds,[],[],max(0,deadline-time.monotonic()))[0]
        if not ready:
            done=(f"{len(out)//oracle.RECORD} of {size//oracle.RECORD} inputs" if size%oracle.RECORD==0
                  else f"{len(out)} of {size} bytes")
            raise ProbeError(f"read timeout: received {done} of this request")
        if stderr_fd is not None and stderr_fd in ready:
            data=os.read(stderr_fd,65536)
            if data:
                diagnostics.feed(data)
            else:
                stderr_fd=None
        if fd in ready:
            data=os.read(fd,min(size-len(out),65536))
            if not data:
                fault=sigill_protocol.decode_tail(out,oracle.RECORD)
                if fault:
                    fault.sample=(len(out)-sigill_protocol.WIRE.size)//oracle.RECORD
                    raise fault
                # The guest is gone. Its last words may still be in the other pipe.
                while stderr_fd is not None and select.select([stderr_fd],[],[],5)[0]:
                    data=os.read(stderr_fd,65536)
                    if not data: break
                    diagnostics.feed(data)
                raise ProbeError(f"short result: {len(out)}/{size} bytes")
            out.extend(data)
    return bytes(out)


def exact_memory_sigill(row,target):
    # Bound to a formal input and a received guest wire record, not a process
    # return status, timeout, warm fault, or a no-handler diagnostic.
    return bool(row and target and row.get("word")==target["word"]
                and row.get("pc")==target["pc"] and row.get("guest_fault_pc")==target["pc"]
                and row.get("guest_fault_word")==target["word"] and row.get("guest_fault_number")==4
                and row.get("guest_fault_stage")=="formal" and row.get("process_exit")==sigill_protocol.EXIT
                and row.get("signal")==-signal.SIGILL and not row.get("guest_fault_input",0))


# Linux arm64 UAPI asm/hwcap.h: HWCAP2_MOPS is bit 43.
HWCAP2_MOPS=1<<43


def mops_group_refused(row,target):
    # SIGILL at the first prologue proves only that the group does not run,
    # *not* that the selected M/E word was executed or SIGILL.
    if not row or not target or not isinstance(target.get("chain"),dict) or not target["chain"].get("mops"):
        return False
    sites=target.get("mops_prerequisites",[])
    if not sites or len(sites)!=len(target["chain"].get("leading",[])):
        return False
    if any(site["pc"]!=target["pc"]-4*(len(sites)-i) or
           target["chain"]["leading"][i]!=".inst 0x"+site["word"] for i,site in enumerate(sites)):
        return False
    # Require the *first* preceding P. Anything later is not explained by
    # the absence of the feature.
    first=sites[0]
    return bool(row.get("word")==target["word"] and row.get("pc")==target["pc"]
                and row.get("guest_fault_pc")==first["pc"] and row.get("guest_fault_word")==first["word"]
                and row.get("guest_fault_number")==4 and row.get("guest_fault_stage")=="formal"
                and row.get("process_exit")==sigill_protocol.EXIT and row.get("signal")==-signal.SIGILL
                and not row.get("guest_fault_input",0))


def native_mops_feature_unavailable(row,target):
    # Missing capability data is not a negative bit.
    hwcap=row.get("native_hwcap2") if row else None
    return bool(isinstance(hwcap,int) and hwcap>=0 and not hwcap&HWCAP2_MOPS and mops_group_refused(row,target))


def guest_refusal(row,target):
    """Where the guest raised SIGILL: at the encoding, at the first instruction of its CPY/SET group
    (the encoding itself was then not reached), or None."""
    return "encoding" if exact_memory_sigill(row,target) else "group" if mops_group_refused(row,target) else None


def memory_reference_kind(source,target,native,qemu):
    """Verify the exact independent receipt pair, without guessing a value."""
    if not all(row and row.get("word")==target["word"] and row.get("pc")==target["pc"]
               for row in (native,qemu)):
        return None
    ns=exact_memory_sigill(native,target) and native.get("status")=="native-unsupported"
    qs=exact_memory_sigill(qemu,target)
    nv=native.get("status")=="passed"
    qv=qemu.get("status")=="passed"
    if source=="native+qemu-undefined" and ns and qs and qemu.get("status")=="undefined-confirmed":
        return "dual-sigill"
    if source=="native+qemu" and nv and qv and qemu.get("source")==source:
        return "value"
    if source=="native-only-qemu-sigill" and nv and qs and qemu.get("status")=="reference-native-only":
        return "value"
    if source=="qemu" and ns and qv and qemu.get("source")==source:
        return "value"
    if (source=="qemu-mops-native-feature-unavailable" and
            native.get("status")=="native-mops-feature-unavailable" and native_mops_feature_unavailable(native,target)
            and qv and qemu.get("source")==source and qemu.get("mops_value_verified") is True):
        return "value"
    return None


def memory_index_path(mode,defined,lite,heavy,receipt,word=None):
    # A single target instruction in each formal mem-index dispatch. Region
    # entry and exact-PC interpreter observations are distinct from perf-map
    # installation. Reject ambiguity rather than infer a tier from the map.
    le,he,interp=(receipt[name] for name in ("lite","heavy","interpreted"))
    if type(le) is not bool or type(he) is not bool or type(interp) is not int or interp not in (0,1):
        return "?", "invalid single-target witness"
    if (le and he) or (not le and not he and not interp):
        return "?", "ambiguous or missing executed path"
    path=("h" if interp else "H") if he else ("l" if interp else "L") if le else "I"
    if mode=="interpret-only" or (defined and not lite and not (mode=="two-gear" and heavy)):
        valid=path=="I"
    elif mode=="two-gear" and defined and heavy:
        valid=path in ("H","h")
    elif defined and lite:
        valid=path in ("L","l")
    else:
        valid=False
    if word in oracle.a9_memory.INDEX and not oracle.a9_memory.direct_path(mode,path):
        return path, "exact target did not execute directly in the requested tier"
    return path, None if valid else "executed path does not satisfy requested tier"


class MemoryIndexWitness(fp_observer.Mailbox):
    """Reuse the existing private CI-only witness, but preserve wrong-tier bytes."""
    def measure_memory(self,worker,entry,blobs,mode,heavy,lite,defined):
        index=entry["index"]
        offset=fp_observer.HEADER.size+fp_observer.SLOT.size*index
        result,records=bytearray(),[]
        for blob in blobs:
            struct.pack_into("<5Q",self.mem,offset+16,1,0,1,0,0)
            struct.pack_into("<Q",self.mem,16,index)
            try:
                try:
                    result.extend(worker.ask(index,[blob]))
                except sigill_protocol.GuestFault as fault:
                    fault.sample=len(records)
                    raise
                _,_,la,lb,ha,hb,interp=fp_observer.SLOT.unpack_from(self.mem,offset)
            finally:
                struct.pack_into("<Q",self.mem,16,fp_observer.DISARM)
            witness={"lite":la==lb,"heavy":ha==hb,"interpreted":interp}
            path,error=memory_index_path(mode,defined,lite,heavy,witness,entry["word"])
            records.append({**witness,"path":path,"error":error})
        return bytes(result),records


def tier_evidence(worker,row,entry,wanted,start,label,allow_values):
    try:
        row[label]=worker.require(entry["pc"],wanted,start=start,end=entry["end_pc"])
    except ProbeError as exc:
        if not allow_values:
            raise
        # The value and tier gates are independent. If the formal dispatch has
        # observable bytes, compare them even when the requested tier failed.
        # This row remains failed; such bytes never become a tier/value pass.
        row.setdefault("tier_evidence_errors",[]).append(f"{label}: {exc}")


def a9_measure_phases(worker,observer,entry,blobs,mode,heavy,lite,defined,expected,row):
    """Fixed, valid data inputs in one hot context; no per-case retry."""
    length=oracle.RECORD
    if len(expected)!=len(blobs)*length:
        raise ProbeError("A9 independent reference length mismatch")
    phases=[]
    row["a9_phases"]=phases
    warm_count=oracle.WARM_COUNT+1024
    def snapshot():
        return [{"tier":tier,"published":installed,"guest_bytes":end-entry["hot_pc"],
                 "covers_target":entry["pc"]+4<=end}
                for tier,_,end,installed in worker.regions(entry["hot_pc"])]
    for name,warm_case,indices,_ in oracle.a9_memory.phase_plan(entry["word"],len(blobs)):
        stage={"phase":name,"warm_case":warm_case,"indices":indices,"warm_count":0}
        phases.append(stage)
        if worker.ask(entry["index"],[blobs[warm_case]],warm_count)!=b"W":
            raise ProbeError("bad phased warm acknowledgement")
        stage["warm_count"]=warm_count
        # The optimizer is synchronous in the existing profiling worker;
        # bound the publication wait once per phase, not once per sample.
        try:
            worker.require(entry["pc"],("heavy",),start=entry["hot_pc"],end=entry["end_pc"])
            stage["published_before"]=True
        except ProbeError:
            stage["published_before"]=False
        stage["before"]=snapshot()
        raw,paths=observer.measure_memory(worker,entry,[blobs[i] for i in indices],mode,heavy,lite,defined)
        stage["paths"]=paths
        stage["after"]=snapshot()
        expected_phase=b"".join(expected[i*length:(i+1)*length] for i in indices)
        stage["expected_sha256"]=hashlib.sha256(expected_phase).hexdigest()
        stage["actual_sha256"]=hashlib.sha256(raw).hexdigest()
        stage["byte_equal"]=raw==expected_phase
    row["a9_warm_count"]=len(phases)*warm_count
    if not oracle.a9_memory.complete_phases(entry["word"],len(blobs),warm_count,phases):
        row.setdefault("tier_evidence_errors",[]).append("A9 phase publication/path/value evidence differs")
    # The last phase includes every original input in order. The existing
    # full-record comparator also independently checks those bytes below.
    return raw,paths


def strict_write(fd,data):
    deadline=time.monotonic()+60
    view=memoryview(data)
    while view:
        if not select.select([],[fd],[],max(0,deadline-time.monotonic()))[1]:
            raise ProbeError("write timeout")
        view=view[os.write(fd,view[:4096]):]


def map_path(pid):
    return Path(f"/data/local/tmp/perf-{pid}.map")


def clear_own_map():
    map_path(os.getpid()).unlink(missing_ok=True)


class Worker:
    def __init__(self,cmd,profile=False,extra=None,guest_diagnostics=False):
        env=dict(os.environ,**(extra or {}))
        if profile:
            env["BERBERIS_PROFILING"]="1"
            # The profile map is written before the translation is published.
            # Optimize on the guest thread, so that an acknowledged warm batch
            # means the mapped region is already the one that runs.
            env["BERBERIS_OPTIMIZER_THREAD"]="0"
        self.proc=subprocess.Popen(cmd,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE if guest_diagnostics else None,
                                   preexec_fn=clear_own_map if profile else None,bufsize=0)
        self.map=map_path(self.proc.pid) if profile else None
        self.elf=Path(cmd[-1]).name
        self.auth_indices=set()
    def ask(self,index,blobs,warm=0):
        if len(blobs) > oracle.MAX_CASES and not warm:
            result = bytearray()
            for i in range(0,len(blobs),oracle.MAX_CASES):
                try:
                    result.extend(self.ask(index,blobs[i:i+oracle.MAX_CASES]))
                except sigill_protocol.GuestFault as fault:
                    # strict_read counts inputs within the current request;
                    # keep the sample number relative to the whole test.
                    fault.sample += i
                    raise
            return bytes(result)
        payload=struct.pack("<QQQ",index,len(blobs),warm)+b"".join(blobs)
        strict_write(self.proc.stdin.fileno(),payload)
        kwargs={"stderr_fd":self.proc.stderr.fileno(),"diagnostics":GuestDiagnostic()} if self.proc.stderr else {}
        if index in self.auth_indices:
            if self.marker(**kwargs)!=b"A":raise ProbeError("signed-setup witness missing")
        if warm:return self.marker(**kwargs)
        return strict_read(self.proc.stdout.fileno(),len(blobs)*oracle.RECORD,**kwargs)
    def marker(self,**kwargs):
        value=strict_read(self.proc.stdout.fileno(),1,**kwargs)
        if value==sigill_protocol.MAGIC[:1]:
            wire=value+strict_read(self.proc.stdout.fileno(),sigill_protocol.WIRE.size-1,**kwargs)
            fault=sigill_protocol.decode_tail(wire,oracle.RECORD)
            if fault: raise fault
        return value
    def regions(self,start):
        """Every mapped translation starting at this guest PC, oldest first."""
        if self.map is None or not self.map.exists(): return []
        self.map.chmod(0o600)
        found=[]
        for line in self.map.read_text(errors="replace").splitlines():
            match=re.search(r"(?:^|\s)(\S+)_(heavy|lite|lite_range)_0x([0-9a-f]+)\+(\d+)$",line)
            if match and match[1].endswith(self.elf) and int(match[3],16)==start:
                host=re.match(r"(?:0x)?([0-9a-f]+)\s",line)
                # A failed code allocation is logged too, with a null address.
                installed=host is not None and int(host[1],16)!=0
                found.append((match[2],line,start+int(match[4]),installed))
        return found
    def evidence(self,pc,start=None):
        start=pc if start is None else start
        return [(tier,line) for tier,line,stop,_ in self.regions(start) if start<=pc and pc+4<=stop]
    def require(self,pc,wanted,timeout=3,start=None,end=None):
        first=pc if start is None else start
        last=pc+4 if end is None else end
        deadline=time.monotonic()+timeout
        while True:
            # Judge only the newest translation at this start: a later fallback
            # that covers less must not leave an older heavy record standing.
            evidence=self.regions(first)
            if evidence:
                tier,line,stop,installed=evidence[-1]
                if tier in wanted and installed and first<=pc and last<=stop: return line
            if time.monotonic()>=deadline:
                raise ProbeError(f"missing expected tier evidence {wanted} at exact PC 0x{pc:x}: {evidence[-4:]}")
            time.sleep(.025)
    def require_span(self,start,end,wanted,timeout=3):
        """Join real adjacent translations for a straight-line chain containing SVC.
        An SVC terminates a block even though normal execution returns to the
        next instruction. Do not waive evidence for the rest of the chain.
        """
        deadline=time.monotonic()+timeout
        while True:
            cursor=start;parts=[]
            while cursor<end:
                choices=self.regions(cursor)
                if not choices: break
                tier,line,stop,installed=choices[-1]
                if not installed or tier not in wanted or stop<=cursor or stop%4: break
                parts.append(line);cursor=stop
            if cursor>=end: return " | ".join(parts)
            if time.monotonic()>=deadline:
                raise ProbeError(f"incomplete {wanted} span: missing installed block at {cursor:#x} through {end:#x}")
            time.sleep(.025)
    def stop(self):
        # A failed sample is recorded before this worker is replaced; no retry
        # of that sample. Only the later samples use a fresh process.
        if self.proc.poll() is None:
            self.proc.stdin.close()
            try: self.proc.wait(timeout=.25)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        if self.map: self.map.unlink(missing_ok=True)
        return self.proc.returncode


def load_receipts(path):
    def read(name,count):
        out={}
        for line in (path/name).read_text().splitlines():
            word,*flags=line.split()
            if word in out or len(flags)!=count or set(flags)-{"0","1"}:
                raise ValueError(f"bad receipt {name}: {line}")
            out[word]=tuple(flag=="1" for flag in flags)
        return out
    decode=read("decode.txt",1); tiers=read("tiers.txt",2)
    if not decode or decode.keys()!=tiers.keys(): raise ValueError("incomplete decoder/tier receipts")
    # Distinguish per-word support, including mixed-tier mnemonics. The
    # upstream table is still gated by the upstream tests in the component.
    return {word:(decode[word][0],*tiers[word]) for word in decode}


def expand_modes(item):
    """Share storage only; each comparison still binds the exact individual mode."""
    if "modes" not in item:
        if item.get("mode") not in oracle.MODES: raise ValueError("invalid known mismatch mode")
        return [item]
    modes=item["modes"]
    if ("mode" in item or not isinstance(modes,list) or not modes or
        any(not isinstance(m,str) or m not in oracle.MODES for m in modes) or len(set(modes))!=len(modes)):
        raise ValueError("known mismatch needs distinct explicit guest modes")
    common={k:v for k,v in item.items() if k!="modes"}
    if not re.fullmatch(r"[0-9a-f]{64}",common.get("input","")) or not common.get("diffs"):
        raise ValueError("known mismatch needs an exact input and field differences")
    return [dict(common,mode=m) for m in modes]

def fixed_frame(signo,code):
    return (f"signo={signo} code={code} pc=1 address=1 sp=1 nzcv=a0000000 "
            "fpsimd=1 fpcr=400000 fpsr=8000000 registers=exact")

def judge_frame(actual,expected,record):
    if actual==expected: return "unexpected-pass" if record else "passed"
    if record and record.get("expected_frame")==expected and record.get("actual_frame")==actual:
        return "known-failure"
    return "failed"

def sme_absence_frame(code):
    return (f"hwcap=0 cpuinfo=-1 runs=0 illegal=1 code={code} addr=1 state=1 base=0"
            f" | observed-signo=4 observed-code={code} pc-offset=0 addr-matches-pc=1")

def a7_optional_frames():
    records={}
    for line in (oracle.HERE/"a7-optional-frames.tsv").read_text().splitlines():
        if not line or line.startswith("#"): continue
        key,kind,native,qemu=line.split("\t")
        # Host SME base availability can differ while both independent
        # machines reject the same optional operation. Bind each source's
        # complete frame, but do not claim identical host feature sets.
        arch=lambda data: re.sub(r" base=[01](?= \| observed-signo=)", " base=<host>",data)
        if (key in records or not re.fullmatch(r"[a-f0-9]{8}",key) or
            kind not in ("dual","qemu-only") or not all((native,qemu)) or
            kind=="dual" and arch(native)!=arch(qemu)):
            raise ValueError(f"unqualified A7 optional receipt: {key}")
        # The guest lacks an ARM Features line. Keep every other field,
        # including each input's value and the exact fault metadata.
        guest=native.replace("cpuinfo=0 ", "cpuinfo=-1 ")
        records[key]=(kind,native,qemu,guest)
    return records

def table_records(item):
    if item.get("table")=="a7-known-mte-frames.tsv":
        modes=item.get("modes")
        if not isinstance(modes,list) or sorted(modes)!=sorted(oracle.MODES) or not item.get("reason"):
            raise ValueError("unqualified MTE frame modes")
        rows=[]
        value=r"[0-9a-f]{16}:[0-9a-f]{8}:1"
        for line in (oracle.HERE/item["table"]).read_text().splitlines():
            if line.startswith("#") or not line: continue
            word,reference,actual=line.split("\t")
            frame=re.fullmatch(r"hwcap=[01] cpuinfo=(?:-1|0|1)((?: [0-9a-f]{16}:[0-9a-f]{8}:[01]){4}) runs=1"
                r" \| observed-signo=\d+ observed-code=-?\d+ pc-offset=-?\d+ addr-matches-pc=[01]",actual)
            if (not re.fullmatch(r"[a-f0-9]{8}",word) or not frame or
                    not re.fullmatch(f"{value}(?: {value}){{3}}",reference) or
                    [v.rsplit(":",1)[0] for v in frame[1].split()]==[v.rsplit(":",1)[0] for v in reference.split()]):
                raise ValueError("malformed known MTE frame")
            rows.extend(dict(key=oracle.IRG_FRAME_KEY if word==oracle.IRG_WORD else word,case=0,mode=m,kind="mte-frame",reference_values=reference.split(),
                             actual_frame=actual,reason=item["reason"]) for m in modes)
        if not rows or len(rows)!=len(modes)*item["count"]:
            raise ValueError("incomplete known MTE frame table")
        return rows
    if item.get("table")=="known-state-values.tsv": return state_value_records(item)
    if "table" not in item: return expand_modes(item)
    if item["table"]!="a7-known-values.tsv" or not item.get("reason") or not item.get("modes"):
        raise ValueError("unrecognized known value table")
    rows=[]
    for line in (oracle.HERE/item["table"]).read_text().splitlines():
        if line.startswith("#") or not line: continue
        key,case,input_id,field,expected,actual=line.split("\t")
        if (not re.fullmatch(r"[a-f0-9]{8}",key) or not re.fullmatch(r"[0-9]+",case)
            or field not in oracle.LAYOUT.offset or not re.fullmatch(r"[0-9a-f]+",expected)
            or not re.fullmatch(r"[0-9a-f]+",actual) or expected==actual
            or len(expected)!=2*oracle.LAYOUT.offset[field][1] or len(actual)!=len(expected)):
            raise ValueError("malformed exact known observation")
        rows.extend(expand_modes(dict(key=key,case=int(case),input=input_id,modes=item["modes"],
            diffs=[dict(field=field,expected=expected,actual=actual)],reason=item["reason"])))
    if not rows or len(rows)!=len(item["modes"])*item["count"]:
        raise ValueError("incomplete exact known observation table")
    return rows

def state_value_records(item,lines=None):
    """Known wrong values that may change several fields: key, modes, case, input,
    field=expected>actual joined by ";" in record order, and the CI run they come from."""
    if set(item)!={"table","count","reason"} or not item["reason"]: raise ValueError("unqualified known state table")
    if lines is None: lines=(oracle.HERE/item["table"]).read_text().splitlines()
    rows=[]; count=0; order=list(oracle.LAYOUT.offset)
    for line in lines:
        if line.startswith("#") or not line: continue
        key,modes,case,input_id,changes,run=line.split("\t")
        diffs=[]
        for change in changes.split(";"):
            match=re.fullmatch(r"(\w+)=([0-9a-f]+)>([0-9a-f]+)",change)
            if (not match or match[1] not in order or match[2]==match[3] or
                    {len(match[2]),len(match[3])}!={2*oracle.LAYOUT.offset[match[1]][1]}):
                raise ValueError("malformed known state difference: "+change)
            diffs.append(dict(field=match[1],expected=match[2],actual=match[3]))
        fields=[order.index(d["field"]) for d in diffs]
        if (not re.fullmatch(r"[0-9a-f]{8}",key) or not re.fullmatch(r"[0-9]+",case)
                or not re.fullmatch(r"[0-9]{8,}",run) or fields!=sorted(set(fields))):
            raise ValueError("malformed known state row: "+line[:80])
        rows.extend(expand_modes(dict(key=key,case=int(case),input=input_id,diffs=diffs,reason=item["reason"],
                                      modes=list(oracle.MODES) if modes=="all" else modes.split(","))))
        count+=1
    if not count or count!=item["count"]: raise ValueError("incomplete known state table")
    return rows

def load_known():
    rows={}
    for line in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines():
        if not line or line.startswith("#"): continue
        if not line.startswith("insn "):
            # Other lanes may have their own explicitly labelled lines.
            if line.startswith(("program ","android ")) or line=="insn-registry insn/known-fp/": continue
            raise ValueError("unrecognized failure record")
        item=json.loads(line[5:])
        for record in table_records(item):
            key=(record["key"],record["mode"],record["case"])
            if key in rows: raise ValueError(f"duplicate known mismatch {key}")
            rows[key]=record
    return rows


def mismatch(expected,actual,blobs,entry,mode,seed,known,stack=None,compact=False,severity_report=None,random_from=None):
    if len(expected)!=len(actual): raise ProbeError("reference or result length changed")
    observations=[]; accepted=set()
    for i,blob in enumerate(blobs):
        a=actual[i*oracle.RECORD:(i+1)*oracle.RECORD]
        e=expected[i*oracle.RECORD:(i+1)*oracle.RECORD]
        if a==e: continue
        diffs=[]
        for name,(offset,size) in oracle.LAYOUT.offset.items():
            if a[offset:offset+size]!=e[offset:offset+size]:
                diffs.append({"field":name,"expected":e[offset:offset+size].hex(),
                              "actual":a[offset:offset+size].hex()})
        key=(entry["key"],mode,i)
        normalized=bytearray(blob)
        off=oracle.LAYOUT["SP"]
        if stack is not None and int.from_bytes(blob[off:off+8],"little")==stack:
            # The fixed harness SP is relocated when an ELF gains entries.
            # Do not let that irrelevant layout address change a fixed input ID.
            normalized[off:off+8]=b"\x00"*8
        observed={"key":key[0],"mode":mode,"case":i,
                  "input":hashlib.sha256(normalized).hexdigest(),"diffs":diffs}
        if severity_report is not None: severity_report.add(i,blob,e,a,observed)
        previous=known.get(key)
        if previous and all(previous.get(k)==v for k,v in observed.items()):
            accepted.add(key)
        else:
            observations.append(observed)
            if (severity_report is not None or (random_from is not None and i>=random_from) or
                    (compact and len(observations)>1)):
                continue  # full discrepancies are in artifacts, report novel random fields separately
            print(json.dumps({**observed,"encoding":entry["word"],"asm":entry["asm"],"seed":seed,
                              "input_bytes":blob.hex()}),file=sys.stderr)
    return observations,accepted


def fp_value_result(expected,actual,blobs,entry,mode,seed,known,stack,tail,row,owner,frozen,source):
    # Exact fixed registry comparison and distinct random error features.
    # This is the production verdict used by the CI-only negative controls.
    key=entry["key"]
    paths=row["executed_paths"]
    limit=len(blobs)-tail
    if not 0<=tail<len(blobs) or source not in ("native+qemu","qemu"):
        raise ProbeError("invalid FP value input count or missing independent source")
    severity_report=severity.Report(owner,entry,mode,paths,seed,oracle.LAYOUT)
    wrong,accepted=mismatch(expected,actual,blobs,entry,mode,seed,known,stack,
                            compact=True,severity_report=severity_report)
    row["source"]=source
    row["severity"]=severity_report.as_dict()
    extra=[w for w in wrong if w["case"]>=limit]
    wrong=[w for w in wrong if w["case"]<limit]
    verdict=frozen.observe(key,wrong,paths)
    previous_cases=frozen.reviewed_cases(key)
    if previous_cases:
        row["fp_registry_reference"]={
            "cases":observed_failures.runs(sorted(previous_cases)),
            "source":source,"exact":verdict=="known-failure"}
    boundaries=("added_fixed_start", "narrow_fixed_start", "rounding_fixed_start")
    for name in boundaries:
        if name in entry:
            row[name]=entry[name]
    try:
        ordered=[entry[name] for name in boundaries if name in entry]
        if ordered!=sorted(ordered) or any(not 0<=b<=limit for b in ordered):
            raise ValueError(f"{key}: invalid fixed-input stage boundaries")
        if "added_fixed_start" in entry:
            # Independently validate the #41 or #59 archive on its own
            # fixed-input stage, even when later appends have more errors.
            end=entry.get("narrow_fixed_start",entry.get("rounding_fixed_start",limit))
            frozen.confirm_transition(key,wrong,entry["added_fixed_start"],end=end)
        if key in frozen.narrow_transition:
            if "narrow_fixed_start" not in entry:
                raise ValueError(f"{key}: narrowing fixed-input boundary missing")
            frozen.confirm_transition(key,wrong,entry["narrow_fixed_start"],frozen.narrow_transition,
                                      end=entry.get("rounding_fixed_start",limit))
        if key in frozen.rounding_transition:
            if "rounding_fixed_start" not in entry:
                raise ValueError(f"{key}: rounding fixed-input boundary missing")
            frozen.confirm_transition(key,wrong,entry["rounding_fixed_start"],frozen.rounding_transition,end=limit)
    except ValueError as exc:
        row["status"]="failed"; row["error"]=str(exc); row["source"]=source
        if previous_cases: row["fp_registry_reference"]["exact"]=False
        print(f"{key}: {exc}",file=sys.stderr)
        return accepted  # preserve other independent results
    if verdict in ("failed","unexpected-pass"):
        row["baseline_changes_start"]=entry.get("rounding_fixed_start",limit)
        row["baseline_changes"]=frozen.changes(key,wrong,paths,row["baseline_changes_start"])
    reviewed=frozen.reviewed_fields(key)
    novel=[w for w in extra if not {d["field"] for d in w["diffs"]} <= reviewed]
    if extra:
        row["random_wrong_inputs"]=len(extra)
        row["random_mismatches"]=[{**w,"input_bytes":blobs[w["case"]].hex(),
            "tier":paths[w["case"]]} for w in extra]
    new_default,_=severity_report.new_default_errors(limit)
    if new_default: verdict="failed"
    if novel: verdict="failed"
    if wrong: row["wrong_value_inputs"]=len(wrong)
    if verdict in ("failed","unexpected-pass"):
        missing=sorted(frozen.reviewed_cases(key).keys()-{w["case"] for w in wrong})
        if missing:
            row["missing_reviewed_cases"]=missing
            row["error"]="listed errors did not appear at cases: "+",".join(map(str,missing))
            if verdict=="unexpected-pass": print(key+": "+row["error"],file=sys.stderr)
    if verdict=="failed":
        serious=next((d for d in severity_report.details if d["group"]=="default" and
                      d["case"]<limit and frozen.first_new(key,[d],paths)),
                     new_default[0] if new_default else None)
        first=serious or frozen.first_new(key,wrong,paths) or (novel[0] if novel else None)
        if first is None:
            if row.get("missing_reviewed_cases"):
                print(key+": "+row["error"],file=sys.stderr)
            else:
                row["error"]="fixed input fingerprint or measured execution receipt changed"
            row["status"]="failed"
            row["source"]=source
            return accepted
        row["first_unregistered_mismatch"]=first
        if serious:
            print("DEFAULT FPCR: genuine new numerical discrepancy",file=sys.stderr)
        print("first unregistered mismatch: "+json.dumps({**first,"encoding":entry["word"],
              "asm":entry["asm"],"seed":seed,"input_bytes":blobs[first["case"]].hex()}),file=sys.stderr)
    row["status"]="known-failure" if verdict=="passed" and accepted else verdict
    return accepted


def memory_field_class(name):
    # A misplaced write may cross the measured area's sentinel at a different
    # address on a fresh random input. Keep the actual differing bytes/field
    # names, but compare the three memory areas as one reviewed field class.
    return "memory" if name in ("memory","pre_guard","post_guard") else name


def memory_random_novel_fields(diffs,reviewed):
    return sorted({d["field"] for d in diffs if memory_field_class(d["field"]) not in reviewed})


def memory_input_tier(row,mode,case):
    witnesses=row.get("memory_index_witness")
    if witnesses is not None:
        return witnesses[case]["path"],"exact-input-mailbox"
    if mode=="interpret-only":
        return "I","configured-interpret-only"
    if row.get("tier_evidence_errors"):
        return "?","required-tier-evidence-missing"
    expected=row["expected_tier"]
    return {"heavy":"H","lite":"L","interpreter":"I"}[expected],(
        "latest-installed-region" if expected in ("heavy","lite") else "support-receipt-no-region")


def memory_value_result(expected,actual,blobs,entry,mode,seed,known,stack,tail,row):
    # Only the fixed prefix is eligible for exact reviewed mismatch matching.
    # No random input may consume an existing fixed receipt (or vice versa).
    limit=len(blobs)-tail
    if not 0<=tail<len(blobs):
        raise ProbeError("invalid memory random input count")
    reviewed={(entry["key"],mode,i):known[entry["key"],mode,i] for i in range(limit)
              if (entry["key"],mode,i) in known}
    wrong,accepted=mismatch(expected,actual,blobs,entry,mode,seed,reviewed,stack,random_from=limit)
    fixed=[w for w in wrong if w["case"]<limit]
    missing=sorted(i for k,m,i in reviewed.keys()-accepted)
    fields={memory_field_class(d["field"]) for record in reviewed.values() for d in record["diffs"]}
    random=[]; novel=[]
    for w in wrong:
        case=w["case"]
        if case<limit:
            continue
        unexpected=memory_random_novel_fields(w["diffs"],fields)
        tier,basis=memory_input_tier(row,mode,case)
        start=case*oracle.RECORD
        receipt={**w,"input_bytes":blobs[case].hex(),
                 "expected_bytes":expected[start:start+oracle.RECORD].hex(),
                 "actual_bytes":actual[start:start+oracle.RECORD].hex(),
                 "tier":tier,"tier_basis":basis,"unreviewed_fields":unexpected}
        random.append(receipt)
        if unexpected:
            novel.append(case)
    # Fixed exact input/field/byte differences and missing reviewed cases
    # remain a hard gate. A random mismatch is not a value pass; a differing
    # value in reviewed same-key/same-mode field classes is reported separately.
    row.update(numeric_compared=True,fixed_input_count=limit,random_input_count=tail,
               accepted_known_cases=sorted(i for k,m,i in accepted),new_mismatches=fixed,
               random_wrong_inputs=len(random),random_mismatches=random,
               random_novel_inputs=len(novel))
    if missing:
        row["missing_reviewed_cases"]=missing
    if novel:
        print(f"{entry['key']} {mode}: novel random wrong fields at inputs {novel}",file=sys.stderr)
    row["status"]="failed" if fixed or missing or novel else "known-failure" if accepted else "passed"
    return accepted


def system_random_novel_fields(diffs,reviewed):
    return sorted({d["field"] for d in diffs}-set(reviewed))


def system_value_result(expected,actual,blobs,entry,mode,seed,known,stack,tail,row):
    """Exact gate on the fixed inputs; this run's own random inputs are judged apart.

    Single-sample probes (whole-block KATs, status reads) have no random inputs.
    """
    if tail>=len(blobs): tail=0
    limit=len(blobs)-tail
    # No random input may consume a fixed receipt.
    reviewed={(entry["key"],mode,i):known[entry["key"],mode,i] for i in range(limit)
              if (entry["key"],mode,i) in known}
    wrong,accepted=mismatch(expected,actual,blobs,entry,mode,seed,reviewed,stack,random_from=limit)
    fixed=[w for w in wrong if w["case"]<limit]
    missing=sorted(i for k,m,i in reviewed.keys()-accepted)
    fields={d["field"] for record in reviewed.values() for d in record["diffs"]}
    # The caller has already required the receipt of this tier.
    tier={"heavy":"H","lite":"L","interpreter":"I"}[row["expected_tier"]]
    basis=("configured-interpret-only" if mode=="interpret-only" else
           "latest-installed-region" if tier in "HL" else "support-receipt-no-region")
    random=[{**w,"input_bytes":blobs[w["case"]].hex(),"tier":tier,"tier_basis":basis,
             "unreviewed_fields":system_random_novel_fields(w["diffs"],fields)}
            for w in wrong if w["case"]>=limit]
    novel=[r["case"] for r in random if r["unreviewed_fields"]]
    row.update(system_compared=True,fixed_input_count=limit,random_input_count=tail,
               new_mismatches=fixed,random_wrong_inputs=len(random),random_mismatches=random,
               random_novel_inputs=len(novel))
    if missing:
        row["missing_reviewed_cases"]=missing
    if fixed or missing or novel:
        row["error"]=(f"{len(fixed)} fixed sample(s) disagreed with the independent reference; "
                      f"listed cases absent: {missing}; random inputs with unlisted wrong registers: {novel}")
    row["status"]="failed" if fixed or missing or novel else "known-failure" if accepted else "passed"
    return accepted


def main():
    p=argparse.ArgumentParser()
    p.add_argument("--reference",type=Path,required=True)
    p.add_argument("--inventory",type=Path,required=True)
    p.add_argument("--root",type=Path)
    p.add_argument("--mode",choices=("native","qemu",*oracle.MODES),required=True)
    p.add_argument("--results",type=Path,required=True)
    p.add_argument("--only")
    p.add_argument("--negative",choices=("wrong-value","no-heavy"))
    a=p.parse_args()
    meta=json.loads((a.reference/"manifest.json").read_text())
    receipts=load_receipts(a.inventory)
    if meta["category"]=="sys-traps":
        import traps
        caps=guest_caps.observe(a.mode,a.root,a.reference/meta["caps_elf"]) if a.mode in oracle.MODES else None
        return traps.run(a,meta,receipts,caps)
    if meta["category"]=="sys-isolated":
        import isolated_run
        caps=guest_caps.observe(a.mode,a.root,a.reference/meta["caps_elf"]) if a.mode in oracle.MODES else None
        return isolated_run.run(a,meta,receipts,caps)
    profile=a.mode in ("lite-translate-or-interpret","two-gear")
    known=load_known()
    known_sigill=sigill_protocol.read_known(oracle.HERE/"known-sigill.txt")
    memory=meta["category"].startswith("mem-")
    ref_receipts={}
    if memory and a.mode in oracle.MODES:
        for ref in ("native","qemu"):
            report=a.reference/(ref+".json")
            if report.is_file():
                data=json.loads(report.read_text())
                if (data.get("mode")==ref and data.get("category")==meta["category"]
                        and data.get("seed")==meta["seed"]):
                    ref_receipts[ref]=data["rows"]
    tracked=bool(a.mode in oracle.MODES and getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False))
    reviewed_dir=oracle.HERE/"known-fp"
    if tracked and reviewed_dir.is_dir() and "insn-registry insn/known-fp/" not in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines():
        raise ValueError("unregistered observed-value manifest directory")
    frozen=observed_failures.Registry(meta["category"],a.mode,reviewed_dir) if tracked else None
    seen=set()
    rows={}
    observations={}
    waiting=oracle.OWNERS[meta["category"]].pending_words() if memory else {}
    began=time.monotonic()
    progress=a.results.with_suffix(".progress.jsonl")
    progress.write_text("")
    def journal(key,event,**details):
        msg={"key":key,"event":event,"elapsed":round(time.monotonic()-began,3),**details}
        with progress.open("a",encoding="utf-8") as file:
            file.write(json.dumps(msg,separators=(",",":"))+"\n")
    native_hwcap2=None
    caps=guest_caps.observe(a.mode,a.root,a.reference/meta["caps_elf"]) if a.mode in oracle.MODES else None
    if a.mode=="native":
        print(Path("/proc/cpuinfo").read_text().split("\n\n")[0])
        import ctypes
        libc=ctypes.CDLL(None,use_errno=True); libc.getauxval.restype=ctypes.c_ulong
        ctypes.set_errno(0)
        hwcap2=int(libc.getauxval(26))
        if not ctypes.get_errno():
            native_hwcap2=hwcap2
        print("HWCAP",hex(libc.getauxval(16)),"HWCAP2",hex(hwcap2))
    if a.mode=="qemu":
        print(subprocess.check_output(["qemu-aarch64","--version"],text=True).splitlines()[0])
    for chunk in meta["chunks"]:
        elf=(a.reference/chunk["elf"]).resolve()
        native=a.mode=="native"; qemu=a.mode=="qemu"; digitalis=a.mode in oracle.MODES
        cmd=[str(elf)] if native else ["qemu-aarch64","-cpu","max",str(elf)] if qemu else [
                "bash",str(oracle.HERE/"run-guest.sh"),a.mode,str(a.root.resolve()),str(elf)]
        index_witness=digitalis and meta["category"]=="mem-index"
        # Observer table uses original sparse indices, including layout slots
        # that are deliberately not executed or included in results.
        observer = (MemoryIndexWitness({"entries":chunk["entries"]+chunk.get("pending_layout_slots",[])}) if index_witness else
                    fp_observer.Mailbox(chunk) if digitalis and getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False) else None)
        ref_dir=a.reference/("native" if native else "answers")
        ref_dir.mkdir(exist_ok=True)
        worker=None
        for entry in chunk["entries"]:
            key=entry["key"]; word=entry["word"]
            if a.only and key!=a.only: continue
            if word not in receipts: raise ValueError(f"missing decode/tiers: {word}")
            defined,lite,heavy=receipts[word]
            blobs=[]
            timings={}
            status="failed"
            row={**entry,"case_count":0,"heavy_only":defined and heavy and not lite,"expected_tier":
                 ("undefined" if not defined else "heavy" if a.mode=="two-gear" and heavy else
                  "lite" if profile and lite else "interpreter"),"status":status,"timing":timings}
            rows[key]=row
            source=None
            stage="formal"
            journal(key,"started",word=word,mode=a.mode)
            try:
                owner=oracle.OWNERS[meta["category"]]
                if digitalis and hasattr(owner,"pending_mode") and (reason:=owner.pending_mode(entry,a.mode)):
                    row["status"]="not-measured"
                    row["pending_mode_reason"]=reason
                    continue
                blobs=oracle.entry_seeds(entry,meta,chunk)
                row["case_count"]=len(blobs)
                for boundary in ("added_fixed_start", "narrow_fixed_start", "rounding_fixed_start"):
                    if boundary in entry:
                        row[boundary]=entry[boundary]
                phased_a9=(digitalis and index_witness and not a.negative and
                           word in oracle.a9_memory.INDEX and a.mode=="two-gear" and heavy and defined)
                source=observed_failures.reference_source(a.reference/"answers",key) if digitalis else None
                # Such a word can read memory that has nothing to do with it, so what it returns
                # may depend on the words before it. A process of its own makes it repeatable.
                undefined_by_both=digitalis and source=="native+qemu-undefined" and defined
                if (phased_a9 or undefined_by_both) and worker is not None:
                    worker.stop()
                    worker=None
                if worker is None:
                    t=time.monotonic()
                    extra={"BERBERIS_GEARUP_MIN_INSNS":"100000000"} if a.negative=="no-heavy" else None
                    if observer: extra = {**(extra or {}), **observer.env}
                    worker=Worker(cmd,profile,extra,guest_diagnostics=digitalis and memory)
                    if meta["category"]=="branch-auth":worker.auth_indices={e["index"] for e in chunk["entries"]}
                    timings["start"]=time.monotonic()-t
                if undefined_by_both:
                    # Do not synthesize register values for a word that both independent
                    # references rejected. Check an actual call, not a warm-up success.
                    value=worker.ask(entry["index"],[blobs[0]])
                    row["source"]=source
                    row["actual_result"]=value.hex()
                    if word in oracle.a9_memory.OFFSET:
                        # Keep current bytes and exact input, not a mnemonic-wide
                        # expected-failure marker imported from the previous build.
                        row["a9_input_sha256"]=hashlib.sha256(blobs[0]).hexdigest()
                        row["a9_return_sha256"]=hashlib.sha256(value).hexdigest()
                    if ((word,a.mode) in oracle.a9_memory.KNOWN_RETURNS and
                            memory_reference_kind(source,entry,ref_receipts.get("native",{}).get(key),
                                                  ref_receipts.get("qemu",{}).get(key))=="dual-sigill" and
                            oracle.a9_memory.matches_return(word,a.mode,row,oracle.RECORD)):
                        row["status"]="known-failure"
                        row["a9_return_registry"]="52516199862"
                        continue
                    if memory:
                        row["actual_outcome"]=known_outcomes.returned(value)
                        if known_outcomes.accepts(row,entry,source,memory_reference_kind(source,entry,
                                ref_receipts.get("native",{}).get(key),ref_receipts.get("qemu",{}).get(key))):
                            row["status"]="known-failure"
                            row["known_outcome"]=known_outcomes.RUN
                            continue
                    raise ProbeError("native and QEMU received SIGILL; Digitalis returned a value")
                flow=entry["chain"].get("flow") if isinstance(entry.get("chain"),dict) else None
                warm_blob=blobs[0]
                if profile and flow=="interior-entry":
                    # Warm the full block *before* ever jumping to its
                    # interior instruction. Preserve an actual range receipt.
                    if worker.ask(entry["index"],[warm_blob],oracle.WARM_COUNT)!=b"W":
                        raise ProbeError("bad full-entry warm acknowledgement")
                    j=entry["index"];syms=chunk["symbols"]
                    allowed=("heavy",) if a.mode=="two-gear" else ("lite","lite_range")
                    row["prior_full_block"]=worker.require(syms[f"flow_mid_{j}"],allowed,
                        start=syms[f"flow_full_{j}"],end=syms[f"flow_mid_{j}"]+4)
                    warm_blob=blobs[1]
                if a.mode=="two-gear" and flow=="promote-loop" and not a.negative:
                    # Exactly one long call between the before/after reads.
                    # Its loop counter is never reset during promotion.
                    expected_loop=zlib.decompress((a.reference/"answers"/(key+".z")).read_bytes())
                    if worker.ask(entry["index"],[blobs[0]])!=expected_loop[:oracle.RECORD]:
                        raise ProbeError("short pre-promotion loop result differs")
                    row["loop_before"]=worker.require(entry["pc"],("lite","lite_range"),
                        start=entry["hot_pc"],end=entry["end_pc"])
                    if any(t=="heavy" and installed for t,_,_,installed in worker.regions(entry["hot_pc"])):
                        raise ProbeError("loop was already heavy before the long call")
                    actual_long=worker.ask(entry["index"],[blobs[7]])
                    row["loop_after"]=worker.require(entry["pc"],("heavy",),
                        start=entry["hot_pc"],end=entry["end_pc"])
                    if actual_long!=expected_loop[7*oracle.RECORD:8*oracle.RECORD]:
                        raise ProbeError("loop lost architectural state during promotion")
                if a.mode=="two-gear" and heavy and defined and not phased_a9:
                    stage="warm"
                    t=time.monotonic()
                    if worker.ask(entry["index"],[warm_blob],oracle.WARM_COUNT)!=b"W":
                        raise ProbeError("bad warm acknowledgement")
                    timings["warm"]=time.monotonic()-t
                    t=time.monotonic()
                    tier_evidence(worker,row,entry,("heavy",),entry["hot_pc"],"heavy_before",memory and not a.negative)
                    timings["evidence"]=time.monotonic()-t
                    if a.negative=="no-heavy": raise ProbeError("negative control unexpectedly reached heavy")
                    if worker.ask(entry["index"],[warm_blob],1024)!=b"W":
                        raise ProbeError("bad post-install warm acknowledgement")
                t=time.monotonic()
                stage="formal"
                if index_witness:
                    if phased_a9:
                        if memory_reference_kind(source,entry,ref_receipts.get("native",{}).get(key),
                                                 ref_receipts.get("qemu",{}).get(key))!="value" or source!="native+qemu":
                            raise ProbeError("A9 phased warm requires matching independent value references")
                        expected=zlib.decompress((a.reference/"answers"/(key+".z")).read_bytes())
                        raw,row["memory_index_witness"]=a9_measure_phases(
                            worker,observer,entry,blobs,a.mode,heavy,lite,defined,expected,row)
                    else:
                        raw,row["memory_index_witness"]=observer.measure_memory(worker,entry,blobs,a.mode,heavy,lite,defined)
                    if word in oracle.a9_memory.INDEX:
                        if not phased_a9:
                            row["a9_warm_count"]=oracle.WARM_COUNT+1024 if a.mode=="two-gear" and heavy and defined else 0
                        row["a9_tier_support"]={"defined":defined,"lite":lite,"heavy":heavy}
                        if profile and not phased_a9:
                            row["a9_regions"]=[{"tier":tier,"published":installed,"guest_bytes":stop-entry["hot_pc"],
                                                "covers_target":entry["pc"]+4<=stop}
                                               for tier,_,stop,installed in worker.regions(entry["hot_pc"])]
                    for i,w in enumerate(row["memory_index_witness"]):
                        if w["error"]:
                            row.setdefault("tier_evidence_errors",[]).append(f"formal input {i}: {w['path']} {w['error']}")
                elif observer:
                    raw,row["executed_paths"]=observer.measure(worker,entry,blobs,a.mode,heavy,lite,defined)
                else:
                    raw=worker.ask(entry["index"],blobs)
                timings["measure"]=time.monotonic()-t
                if memory and isinstance(entry["chain"],dict):
                    descriptor=oracle.OWNERS[meta["category"]]
                    if entry["chain"].get("matched_store"):
                        try:
                            descriptor.check_matched_store(entry,blobs,raw,chunk["symbols"],oracle.LAYOUT)
                        except ValueError as exc:
                            if not digitalis: raise
                            # Keep the actual guest bytes for the independent
                            # value comparison, even if its direct check failed.
                            row["architectural_check_error"]=str(exc)
                    if entry["chain"].get("mops"):
                        raw,row["mops_implementation_options"]=descriptor.mops_result(
                            entry,blobs,raw,chunk["symbols"],oracle.LAYOUT,native or qemu)
                        if native or qemu:
                            row["mops_value_verified"]=True
                owner=oracle.OWNERS[meta["category"]]
                if hasattr(owner,"known_answer"):
                    problem=owner.known_answer(entry, raw, oracle.LAYOUT)
                    if not problem and hasattr(owner,"input_answer"):
                        problem=owner.input_answer(entry,raw,blobs,oracle.LAYOUT)
                    if problem and digitalis and entry.get("form") in ("umax-imm","umin-imm","rmif"):
                        # Both physical/reference and Digitalis samples remain
                        # independently checked. Retain the full synthetic
                        # scalar observations instead of just 'first case 0'.
                        ref=a.reference/"answers"/(key+".z")
                        expected=zlib.decompress(ref.read_bytes())
                        if owner.input_answer(entry,expected,blobs,oracle.LAYOUT):
                            raise ProbeError("independent scalar result disagrees with the model")
                        details,_=mismatch(expected,raw,blobs,entry,a.mode,meta["seed"],{},chunk["stack"],compact=True)
                        row["scalar_differences"]=details
                        row["source"]=json.loads((a.reference/"answers"/(key+".json")).read_text())["source"]
                        # The reference still gives the architectural answer. Let the exact
                        # per-field comparison below judge the guest bytes.
                        problem=None
                    if problem: raise ProbeError(problem)
                if not digitalis and hasattr(owner,"check_reference"):
                    try:owner.check_reference(entry,blobs,raw,oracle.LAYOUT,chunk["symbols"])
                    except ValueError as exc:raise ProbeError(str(exc)) from exc
                if hasattr(owner,"condition_edges"):
                    try:
                        if (edges:=owner.condition_edges(entry,blobs,raw,oracle.LAYOUT)) is not None:
                            row["branch_condition_edges"]=edges
                    except ValueError as exc:raise ProbeError(str(exc)) from exc
                if digitalis and not defined:
                    raise ProbeError("decoder said undefined but guest returned a result")
                if phased_a9:
                    # The shared-worker phase checks retained both exact map
                    # histories and formal-input paths.
                    pass
                elif profile and row["expected_tier"]=="heavy":
                    tier_evidence(worker,row,entry,("heavy",),entry["hot_pc"],"tier_after",memory and not a.negative)
                elif profile and lite:
                    if entry.get("form")=="getpid-pair":
                        row["tier_after"]=worker.require_span(entry["pc"],entry["end_pc"],("lite","lite_range"))
                    elif hasattr(owner,"Fixture"):
                        row["tier_after"]=worker.require(entry["pc"],("lite","lite_range"),start=entry["hot_pc"],end=entry["end_pc"])
                    else:
                        # A9 prefixes the old alignment slot without changing the operand chain.
                        prefixed=word in oracle.a9_memory.INDEX or (isinstance(entry["chain"],dict) and entry["chain"].get("leading"))
                        start=entry["hot_pc"] if memory and prefixed else entry["pc"]
                        tier_evidence(worker,row,entry,("lite","lite_range"),start,"tier_after",memory and not a.negative)
                elif profile:
                    row["tier_after"]="no translated region; support receipt requires interpreter fallback"
                    if worker.evidence(entry["pc"],entry["hot_pc"]):
                        if memory and not a.negative:
                            row.setdefault("tier_evidence_errors",[]).append("unexpected translation for fallback case")
                        else:
                            raise ProbeError("unexpected translation for fallback case")
                if digitalis:
                    kind=memory_reference_kind(source,entry,ref_receipts.get("native",{}).get(key),
                                               ref_receipts.get("qemu",{}).get(key)) if memory else None
                    if memory and kind=="value" and source in known_outcomes.SINGLE:
                        # One reference only: never a comparison that can pass, but a listed
                        # difference from it must stay exactly the listed one.
                        expected=zlib.decompress((a.reference/"answers"/(key+".z")).read_bytes())
                        row["source"]=source
                        if len(expected)==len(raw)==len(blobs)*oracle.RECORD:
                            row["reference_value_sha256"]=hashlib.sha256(expected).hexdigest()
                            row["actual_value_sha256"]=hashlib.sha256(raw).hexdigest()
                            row["actual_outcome"]=known_outcomes.values(expected,raw)
                            if known_outcomes.accepts(row,entry,source,kind):
                                row["status"]="known-failure"
                                row["known_outcome"]=known_outcomes.RUN
                                continue
                    if memory and (source!="native+qemu" or
                            memory_reference_kind(source,entry,ref_receipts.get("native",{}).get(key),
                                                  ref_receipts.get("qemu",{}).get(key))!="value"):
                        raise ProbeError("both independent matching numeric reference receipts required")
                    ref=(a.reference/"answers"/(key+".z")).read_bytes()
                    expected=zlib.decompress(ref)
                    if memory:
                        if len(expected)!=len(blobs)*oracle.RECORD or len(raw)!=len(expected):
                            raise ProbeError("memory value record length mismatch")
                        row["reference_value_sha256"]=hashlib.sha256(expected).hexdigest()
                        row["actual_value_sha256"]=hashlib.sha256(raw).hexdigest()
                    if a.negative=="wrong-value":
                        if row.get("tier_evidence_errors"):
                            raise ProbeError("negative value control lacks requested tier evidence")
                        if raw!=expected: raise ProbeError("negative control precondition failed")
                        controls=[("X0",oracle.LAYOUT["X0"],1,"X0")]
                        descriptor=oracle.OWNERS[meta["category"]]
                        if hasattr(descriptor,"negative_field"):
                            target=descriptor.negative_field(entry)
                            if target!="X0":
                                controls.append((target,oracle.LAYOUT[target]+(3 if target=="NZCV" else 0),
                                                 16 if target=="NZCV" else 1,target))
                        if hasattr(descriptor,"negative_offsets"):
                            controls.extend(descriptor.negative_offsets(entry,oracle.LAYOUT))
                        for label,offset,mask,field in controls:
                            flip=bytearray(expected); flip[offset]^=mask
                            observed,_=mismatch(bytes(flip),raw,blobs,entry,a.mode,meta["seed"],{},chunk["stack"])
                            if (len(observed)!=1 or observed[0]["case"]!=0 or
                                    [d["field"] for d in observed[0]["diffs"]]!=[field]):
                                raise ProbeError("corruption not caught on intended field: "+label)
                        for label,_,_,_ in controls:
                            print(f"negative control: wrong {label} rejected",file=sys.stderr)
                        raise SystemExit(1)
                    system_values=oracle.OWNERS[meta["category"]].__name__=="system"
                    if memory:
                        tail=oracle.OWNERS[meta["category"]].tail_inputs(meta["seed"],meta["weekly"])
                        accepted=memory_value_result(expected,raw,blobs,entry,a.mode,meta["seed"],
                                                     known,chunk["stack"],tail,row)
                    elif system_values:
                        tail=oracle.OWNERS[meta["category"]].tail_inputs(meta["seed"],meta["weekly"])
                        accepted=system_value_result(expected,raw,blobs,entry,a.mode,meta["seed"],
                                                     known,chunk["stack"],tail,row)
                        if row["new_mismatches"] and meta["category"]=="sys-state-hints":
                            # Logs may be truncated: retain exact, normalized fixed-input
                            # identity plus register-by-register expected/actual bytes.
                            row["mismatches"]=row["new_mismatches"]
                    elif frozen:
                        owner=oracle.OWNERS[meta["category"]]
                        tail=owner.tail_inputs(meta["seed"],meta["weekly"])
                        accepted=fp_value_result(expected,raw,blobs,entry,a.mode,meta["seed"],known,
                            chunk["stack"],tail,row,owner,frozen,source)
                    else:
                        wrong,accepted=mismatch(expected,raw,blobs,entry,a.mode,meta["seed"],known,chunk["stack"],
                                                compact=bool(observer))
                    seen.update(accepted)
                    if not frozen and not memory and not system_values:
                        row["status"]="failed" if wrong else "known-failure" if accepted else "passed"
                    elif memory and row.get("architectural_check_error") and row["status"]=="passed":
                        raise ProbeError("direct memory invariant failed despite equal reference bytes")
                    row["source"]=json.loads((a.reference/"answers"/(key+".json")).read_text())["source"]
                    if memory and row.get("tier_evidence_errors"):
                        row["numeric_status"]=row["status"]
                        row["status"]="failed"
                        row["error"]="; ".join(row["tier_evidence_errors"])
                elif native:
                    (ref_dir/(key+".z")).write_bytes(zlib.compress(raw,1))
                    row["status"]="passed";row["source"]="native"
                else:
                    # Run QEMU once for all three Digitalis modes.
                    nr=a.reference/"native"/(key+".z")
                    if nr.exists():
                        reference_errors,_=mismatch(zlib.decompress(nr.read_bytes()),raw,blobs,entry,"qemu",
                                meta["seed"],{},chunk["stack"],
                                compact=getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False))
                        if reference_errors:
                            row["reference_mismatches"]=reference_errors
                            raise ProbeError("native/QEMU disagreement")
                        source="native+qemu"
                    else:
                        native_row=native_rows[key]
                        if (memory and native_row.get("status")=="native-mops-feature-unavailable"
                                and native_mops_feature_unavailable(native_row,entry)
                                and row.get("mops_value_verified") is True):
                            # Exact independent full triple passed, including
                            # the selected phase. Keep the single-oracle
                            # provenance and native feature gap explicit.
                            source="qemu-mops-native-feature-unavailable"
                        else:
                            if (native_row.get("signal")!=-signal.SIGILL or
                                    (memory and (native_row.get("status")!="native-unsupported" or
                                                 not exact_memory_sigill(native_row,entry)))):
                                raise ProbeError("native reference failed for a non-ISA reason")
                            source="qemu"
                    (ref_dir/(key+".z")).write_bytes(zlib.compress(raw,1))
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":source}))
                    row["status"]="passed";row["source"]=source
            except (ProbeError,OSError,ValueError,KeyError,OverflowError,zlib.error) as exc:
                row["status"]="failed"
                code=None
                if worker is not None:
                    code=worker.stop();worker=None
                row["error"]=str(exc)
                row["process_exit"]=code
                precise=(isinstance(exc,sigill_protocol.GuestFault) and exc.address==entry["pc"] and
                         code==sigill_protocol.EXIT)
                needs_witness=(getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False) or getattr(oracle.OWNERS[meta["category"]],"signal_receipt",False))
                prerequisites=entry.get("mops_prerequisites",[])
                # As on an Arm CPU without the feature, a CPY/SET group may stop at its first instruction.
                group=bool(memory and digitalis and prerequisites and code==sigill_protocol.EXIT and
                           isinstance(exc,sigill_protocol.GuestFault) and exc.address==prerequisites[0]["pc"])
                if (precise or group) and digitalis and stage=="warm":
                    # A warm-up fault is not a formal result. Use one fresh, unwarmed
                    # worker and the fixed ordinary input, never retry a wrong value.
                    row["warm_fault_pc"]=exc.address
                    verifier=None
                    observed=None
                    try:
                        verifier=Worker(cmd,profile,observer.env if observer else None,guest_diagnostics=memory)
                        if meta["category"]=="branch-auth":verifier.auth_indices={e["index"] for e in chunk["entries"]}
                        returned=verifier.ask(entry["index"],[blobs[0]])
                        row["formal_after_warm_result"]=returned.hex()
                    except (ProbeError,OSError) as exc2:
                        observed=exc2
                    finally:
                        verification_exit=verifier.stop() if verifier else None
                    confirmed=(isinstance(observed,sigill_protocol.GuestFault) and observed.address==exc.address and
                               verification_exit==sigill_protocol.EXIT)
                    precise=precise and confirmed; group=group and confirmed
                    if confirmed:
                        stage="formal"
                        row["fresh_formal_after_warm"]=True
                    else:
                        row["error"]="warm guest SIGILL was not confirmed on an independent ordinary input"
                if precise:
                    row["guest_fault_pc"]=exc.address
                    row["guest_fault_stage"]=stage
                    row["guest_fault_word"]=word
                    row["guest_fault_number"]=4
                    if getattr(exc,"sample",0):
                        row["guest_fault_input"]=exc.sample
                native_feature_gap=False
                refusal=None
                if group and not precise:
                    fault=dict(guest_fault_pc=exc.address,guest_fault_word=prerequisites[0]["word"],guest_fault_number=4,
                               guest_fault_stage=stage,guest_fault_input=exc.sample)
                    if mops_group_refused({**row,**fault,"signal":-signal.SIGILL},entry):
                        row.update(fault); refusal="group"
                if (memory and native and not precise and prerequisites and isinstance(exc,sigill_protocol.GuestFault)
                        and exc.number==signal.SIGILL and exc.address==prerequisites[0]["pc"]):
                    row.update(native_hwcap2=native_hwcap2,guest_fault_pc=exc.address,
                               guest_fault_word=prerequisites[0]["word"],guest_fault_number=exc.number,
                               guest_fault_stage=stage,guest_fault_input=exc.sample,signal=-signal.SIGILL)
                    native_feature_gap=native_mops_feature_unavailable(row,entry)
                a7=meta["category"] in ("crypto-aes-poly","crypto-sha-sm","sys-state-hints")
                genuine=precise or (not memory and not needs_witness and not a7 and code==-signal.SIGILL)
                row["signal"]=-signal.SIGILL if genuine or native_feature_gap or refusal else None if code==-signal.SIGILL else code
                if native_feature_gap:
                    row["status"]="native-mops-feature-unavailable"
                    row["error"]="native HWCAP2 lacks MOPS; first prerequisite P raised exact SIGILL, selected phase not reached"
                elif genuine and stage=="formal" and getattr(exc,"sample",0):
                    row["guest_fault_input"]=exc.sample
                    row["error"]=f"guest SIGILL only at input {exc.sample}; earlier inputs returned values"
                elif digitalis and genuine and stage=="formal":
                    answer=observed_failures.reference_source(a.reference/"answers",key)
                    if answer is not None:
                        row["source"]=answer
                        if memory:
                            kind=memory_reference_kind(answer,entry,ref_receipts.get("native",{}).get(key),
                                                        ref_receipts.get("qemu",{}).get(key))
                            row["actual_outcome"]=known_outcomes.UNDEFINED
                            refusal=guest_refusal(row,entry)
                            if kind=="value" and answer!="native+qemu":
                                kind=None  # Judged below, against the listed outcome only.
                            if kind=="value":
                                try:
                                    reference=zlib.decompress((a.reference/"answers"/(key+".z")).read_bytes())
                                except (OSError,zlib.error):
                                    reference=b""
                                if len(reference)!=len(blobs)*oracle.RECORD:
                                    kind=None
                                else:
                                    row["reference_value_sha256"]=hashlib.sha256(reference).hexdigest()
                            if kind is not None:
                                row["status"]=sigill_protocol.verdict(known_sigill,key,a.mode,answer)
                                row["reference_supported"]=kind=="value"
                            else:
                                row["error"]="guest SIGILL, independent exact reference receipt/value missing"
                        else:
                            row["status"]=sigill_protocol.verdict(known_sigill,key,a.mode,answer)
                            # Preserve the QEMU-only positive provenance for system tests; it is not native evidence.
                            row["reference_supported"]=(answer in ("native","qemu","native+qemu") if a7 else answer=="native+qemu")
                        if row["status"]=="failed" and row.get("reference_supported"):
                            row["error"]="unregistered guest SIGILL on an encoding that a reference executes"
                    else:
                        row["error"]="guest SIGILL, but independent reference failed/missing (not confirmed)"
                elif qemu and memory and genuine and native_rows[key].get("status")=="passed":
                    # ARM produced an actual value even though QEMU lacks an
                    # optional feature; retain that independent native answer.
                    nr=a.reference/"native"/(key+".z")
                    payload=nr.read_bytes()
                    if len(zlib.decompress(payload))==len(blobs)*oracle.RECORD:
                        (ref_dir/(key+".z")).write_bytes(payload)
                        (ref_dir/(key+".json")).write_text(json.dumps({"source":"native-only-qemu-sigill"}))
                        row["status"]="reference-native-only";row["source"]="native-only-qemu-sigill"
                elif qemu and genuine and native_rows[key].get("signal")==-signal.SIGILL and (not memory or exact_memory_sigill(native_rows[key],entry)):
                    row["status"]="undefined-confirmed"
                    row["source"]="native+qemu-undefined"
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":row["source"]}))
                elif native and genuine:
                    row["status"]="native-unsupported"
                elif digitalis and memory and isinstance(exc,TerminalGuestFault):
                    # The first fixed input also warms, so a fault there is the same observation.
                    row["terminal_fault"]=exc.fault
                    answer=observed_failures.reference_source(a.reference/"answers",key)
                    kind=memory_reference_kind(answer,entry,ref_receipts.get("native",{}).get(key),
                                               ref_receipts.get("qemu",{}).get(key))
                    row["source"]=answer
                    row["actual_outcome"]=known_outcomes.of_row(row,entry)
                    if known_outcomes.accepts(row,entry,answer,kind):
                        row["status"]="known-failure"
                        row["known_outcome"]=known_outcomes.RUN
                if refusal:
                    # Only QEMU has a value for this encoding. The guest is right to refuse it while it does
                    # not declare the extension, and the list says so. Not a value pass.
                    answer=observed_failures.reference_source(a.reference/"answers",key)
                    row["actual_outcome"]=known_outcomes.UNDEFINED
                    if known_outcomes.confirms_undefined(entry,answer,memory_reference_kind(answer,entry,
                            ref_receipts.get("native",{}).get(key),ref_receipts.get("qemu",{}).get(key)),caps,
                            guest_refusal(row,entry)):
                        row.update(status="undefined-confirmed",source=answer,reference_supported=False,
                                   refused_at=refusal,known_outcome=known_outcomes.RUN)
                        row.pop("error",None)
                print(f"{key} {entry['asm']} mode={a.mode} seed={meta['seed']} {row['status']}: {exc}; exit={code}\n"
                      f"reproduce: {sys.executable} tests/insn/check.py --reference {a.reference} "
                      f"--inventory {a.inventory} --mode {a.mode} --root {a.root or '.'} "
                      f"--only {key} --results repro.json",file=sys.stderr)
                if a.negative:
                    if a.negative=="no-heavy" and "missing expected tier evidence" in str(exc):
                        print("negative control: absent heavy rejected",file=sys.stderr)
                        raise SystemExit(1)
                    raise
            finally:
                if digitalis and meta["category"]=="branch-zero" and worker is not None:
                    # All tier evidence of this word is taken by now. See
                    # "Raw self-branches" in README.md for why the next word
                    # gets a new process. Inputs and checks stay the same.
                    worker.stop();worker=None
                journal(key,"finished",status=row["status"],cases=row["case_count"],
                        signal=row.get("signal"),error=row.get("error","")[:240])
        # Words that lack only a measurement of the current translator. Recorded apart from the
        # rows and never judged: they stay pending whatever happens here.
        for slot in (chunk.get("pending_layout_slots",[]) if digitalis and memory and not a.only else []):
            if waiting[slot["word"]]["reason"]!=known_outcomes.REMEASURE: continue
            if worker is None:
                worker=Worker(cmd,profile,observer.env if observer else None,guest_diagnostics=True)
            try:
                observed=known_outcomes.returned(worker.ask(slot["index"],[oracle.entry_seeds(slot,meta,chunk)[0]]))
            except (ProbeError,OSError,ValueError) as exc:
                worker.stop();worker=None
                observed=(known_outcomes.signal(exc.fault,slot["pc"]) if isinstance(exc,TerminalGuestFault)
                          else f"no result: {exc}")
            observations[slot["key"]]=observed
            print(f"pending, recorded only: {slot['key']} {slot['asm']} {a.mode}: {observed}")
        if worker: worker.stop()
        if observer: observer.close()
    if not rows: raise ValueError("no selected probes")
    if frozen and not a.only:
        frozen.write(a.results.with_name(frozen.basename))
        checked={key for key,row in rows.items() if row.get("status") in ("passed","failed","known-failure","unexpected-pass") and "executed_paths" in row}
        missing=frozen.unexpected_absences(checked)
        for key in missing & rows.keys():
            rows[key]["status"]="failed"
            rows[key]["error"]="reviewed value error not measured: "+rows[key].get("error","missing formal comparison")
        missing-=rows.keys()
        if missing: raise ValueError(f"reviewed FP errors became unscheduled: {sorted(missing)}")
    for key,row in rows.items():
        if (key,a.mode) in known_sigill and row["status"]!="undefined-confirmed":
            row["error"]="reviewed SIGILL did not occur: "+row.get("error",row["status"])
            row["status"]="failed"
    # Each independently reviewed ordinary return must still occur exactly.
    if a.mode in oracle.MODES:
        for (key,mode),known_return in oracle.a9_memory.KNOWN_RETURNS.items():
            if mode==a.mode and key in rows and (
                    rows[key]["status"]!="known-failure" or
                    rows[key].get("a9_return_registry")!=known_return["run"]):
                rows[key]["status"]="failed"
                rows[key]["error"]="reviewed A9 return missing or changed: "+rows[key].get("error","")
        # The same for the listed outcomes of undeclared extensions.
        for key in known_outcomes.ROWS.keys()&rows.keys():
            wanted="undefined-confirmed" if known_outcomes.expects_undefined(key) else "known-failure"
            if rows[key]["status"]!=wanted or rows[key].get("known_outcome")!=known_outcomes.RUN:
                rows[key]["status"]="failed"
                rows[key]["error"]=(f"listed outcome missing or changed: {known_outcomes.ROWS[key]['outcome']}, "
                                     f"now {rows[key].get('actual_outcome')}: "+rows[key].get("error",""))
    # XPASS always fails; compare the fixed case/diff tuple, not output hash.
    unexpected=set(k for k in known if k[1]==a.mode and k[0] in rows)-seen
    for key in unexpected:
        row=rows[key[0]]
        if memory and not row.get("numeric_compared"):
            row["status"]="failed"
            row["known_value_not_measured"]=True
        else:
            row["status"]="unexpected-pass"
    a.results.write_text(json.dumps({"mode":a.mode,"category":meta["category"],"seed":meta["seed"],
                        "elapsed":time.monotonic()-began,"guest_caps":caps,"rows":rows,
                        **({"pending_observations":observations} if observations else {})},indent=2))
    if a.negative: raise ValueError("negative control produced no expected rejection")
    if any(v["status"]=="failed" or v["status"]=="unexpected-pass" for v in rows.values()):
        raise SystemExit(1)


if __name__=="__main__":
    # QEMU needs the native receipts to distinguish unsupported hardware and
    # a failed native harness. Import only the expected artifact path.
    if "--mode" in sys.argv and sys.argv[sys.argv.index("--mode")+1]=="qemu":
        folder=Path(sys.argv[sys.argv.index("--reference")+1])
        native_rows=json.loads((folder/"native.json").read_text())["rows"]
    main()
