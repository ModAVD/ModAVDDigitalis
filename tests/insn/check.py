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
import oracle, fp_observer, observed_failures, sigill_protocol, severity, guest_caps


class ProbeError(RuntimeError): pass


def strict_read(fd,size,timeout=60):
    deadline=time.monotonic()+timeout
    out=bytearray()
    while len(out)<size:
        if not select.select([fd],[],[],max(0,deadline-time.monotonic()))[0]:
            raise ProbeError("read timeout")
        data=os.read(fd,min(size-len(out),65536))
        if not data:
            fault=sigill_protocol.decode_tail(out,oracle.RECORD)
            if fault: raise fault
            raise ProbeError(f"short result: {len(out)}/{size} bytes")
        out.extend(data)
    return bytes(out)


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
    def __init__(self,cmd,profile=False,extra=None):
        env=dict(os.environ,**(extra or {}))
        if profile:
            env["BERBERIS_PROFILING"]="1"
            # The profile map is written before the translation is published.
            # Optimize on the guest thread, so that an acknowledged warm batch
            # means the mapped region is already the one that runs.
            env["BERBERIS_OPTIMIZER_THREAD"]="0"
        self.proc=subprocess.Popen(cmd,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                                   preexec_fn=clear_own_map if profile else None,bufsize=0)
        self.map=map_path(self.proc.pid) if profile else None
        self.elf=Path(cmd[-1]).name
    def ask(self,index,blobs,warm=0):
        if len(blobs) > oracle.MAX_CASES and not warm:
            return b"".join(self.ask(index,blobs[i:i+oracle.MAX_CASES]) for i in range(0,len(blobs),oracle.MAX_CASES))
        payload=struct.pack("<QQQ",index,len(blobs),warm)+b"".join(blobs)
        strict_write(self.proc.stdin.fileno(),payload)
        value=strict_read(self.proc.stdout.fileno(),1 if warm else len(blobs)*oracle.RECORD)
        if warm and value==sigill_protocol.MAGIC[:1]:
            wire=value+strict_read(self.proc.stdout.fileno(),sigill_protocol.WIRE.size-1)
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
        key,kind,native,qemu,guest=line.split("\t")
        # Host SME base availability can differ while both independent
        # machines reject the same optional operation. Bind each source's
        # complete frame, but do not claim identical host feature sets.
        arch=lambda data: re.sub(r" base=[01](?= \| observed-signo=)", " base=<host>",data)
        if (key in records or not re.fullmatch(r"[a-f0-9]{8}",key) or
            kind not in ("dual","qemu-only") or not all((native,qemu,guest)) or
            kind=="dual" and (arch(native)!=arch(qemu) or arch(native)==arch(guest))):
            raise ValueError(f"unqualified A7 optional receipt: {key}")
        records[key]=(kind,native,qemu,guest)
    return records

def table_records(item):
    if item.get("table")=="a7-optional-frames.tsv":
        modes=item.get("modes")
        if sorted(modes or [])!=sorted(oracle.MODES): raise ValueError("unqualified A7 optional modes")
        rs=[dict(key=k,case=0,mode=m,kind="a7-optional",expected_frame=n,actual_frame=g,reason=item["reason"])
            for k,(kind,n,q,g) in a7_optional_frames().items() if kind=="dual" for m in modes]
        if len(rs)!=len(modes)*item["count"]: raise ValueError("incomplete dual-reference frames")
        return rs
    # Fixed allowlisted paths: never load arbitrary paths from the manifest.
    if item.get("table")=="a7-known-sme-frames.tsv":
        modes=item.get("modes")
        if not isinstance(modes,list) or sorted(modes)!=sorted(oracle.MODES) or not item.get("reason"):
            raise ValueError("unqualified SME frame modes")
        rows=[]
        for line in (oracle.HERE/item["table"]).read_text().splitlines():
            if line.startswith("#") or not line: continue
            word,src,expected,actual=line.split("\t")
            if not re.fullmatch(r"[a-f0-9]{8}",word) or (src,expected,actual)!=("qemu","1","-6"):
                raise ValueError("malformed reproduced SME frame entry")
            rows.extend(dict(key=word,case=0,mode=m,reference_source=src,
                             expected_frame=sme_absence_frame(1),actual_frame=sme_absence_frame(-6),
                             kind="sme-absence-frame",reason=item["reason"]) for m in modes)
        if not rows or len(rows)!=len(modes)*item["count"]:
            raise ValueError("incomplete reproduced SME table")
        return rows
    if item.get("table")=="a7-known-traps.tsv":
        modes=item.get("modes")
        if not isinstance(modes,list) or not modes or set(modes)-set(oracle.MODES) or len(modes)!=len(set(modes)) or not item.get("reason"):
            raise ValueError("unqualified known signal-frame modes")
        rows=[]
        for line in (oracle.HERE/item["table"]).read_text().splitlines():
            if line.startswith("#") or not line: continue
            word,es,ec,actual_s,actual_c=line.split("\t")
            if not re.fullmatch(r"[a-f0-9]{8}",word) or es not in ("4","5") or ec!="1" or actual_s not in ("4","5") or not re.fullmatch(r"-?\d+",actual_c):
                raise ValueError("malformed known signal-frame observation")
            e=fixed_frame(es,ec);a=fixed_frame(actual_s,actual_c)
            if e==a: raise ValueError("known signal frames must differ")
            rows.extend(dict(key=word,case=0,mode=m,expected_frame=e,actual_frame=a,reason=item["reason"]) for m in modes)
        if not rows or len(rows)!=len(modes)*item["count"]:
            raise ValueError("incomplete exact signal-frame observation table")
        return rows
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
            rows.extend(dict(key=word,case=0,mode=m,kind="mte-frame",reference_values=reference.split(),
                             actual_frame=actual,reason=item["reason"]) for m in modes)
        if not rows or len(rows)!=len(modes)*item["count"]:
            raise ValueError("incomplete known MTE frame table")
        return rows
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
                continue  # keep the console small; the job artifacts retain the exact differences
            print(json.dumps({**observed,"encoding":entry["word"],"asm":entry["asm"],"seed":seed,
                              "input_bytes":blob.hex()}),file=sys.stderr)
    return observations,accepted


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
    profile=a.mode in ("lite-translate-or-interpret","two-gear")
    known=load_known()
    known_sigill=sigill_protocol.read_known(oracle.HERE/"known-sigill.txt")
    tracked=bool(a.mode in oracle.MODES and getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False))
    reviewed_dir=oracle.HERE/"known-fp"
    if tracked and reviewed_dir.is_dir() and "insn-registry insn/known-fp/" not in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines():
        raise ValueError("unregistered observed-value manifest directory")
    frozen=observed_failures.Registry(meta["category"],a.mode,reviewed_dir) if tracked else None
    seen=set()
    rows={}
    began=time.monotonic()
    caps=guest_caps.observe(a.mode,a.root,a.reference/meta["caps_elf"]) if a.mode in oracle.MODES else None
    if a.mode=="native":
        print(Path("/proc/cpuinfo").read_text().split("\n\n")[0])
        import ctypes
        libc=ctypes.CDLL(None); libc.getauxval.restype=ctypes.c_ulong
        print("HWCAP",hex(libc.getauxval(16)),"HWCAP2",hex(libc.getauxval(26)))
    if a.mode=="qemu":
        print(subprocess.check_output(["qemu-aarch64","--version"],text=True).splitlines()[0])
    for chunk in meta["chunks"]:
        elf=(a.reference/chunk["elf"]).resolve()
        native=a.mode=="native"; qemu=a.mode=="qemu"; digitalis=a.mode in oracle.MODES
        cmd=[str(elf)] if native else ["qemu-aarch64","-cpu","max",str(elf)] if qemu else [
                "bash",str(oracle.HERE/"run-guest.sh"),a.mode,str(a.root.resolve()),str(elf)]
        observer = fp_observer.Mailbox(chunk) if digitalis and getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False) else None
        ref_dir=a.reference/("native" if native else "answers")
        ref_dir.mkdir(exist_ok=True)
        worker=None
        for entry in chunk["entries"]:
            key=entry["key"]; word=entry["word"]
            if a.only and key!=a.only: continue
            if word not in receipts: raise ValueError(f"missing decode/tiers: {word}")
            defined,lite,heavy=receipts[word]
            blobs=oracle.entry_seeds(entry,meta,chunk)
            timings={}
            status="failed"
            row={**entry,"case_count":len(blobs),"heavy_only":defined and heavy and not lite,"expected_tier":
                 ("undefined" if not defined else "heavy" if a.mode=="two-gear" and heavy else
                  "lite" if profile and lite else "interpreter"),"status":status,"timing":timings}
            rows[key]=row
            source=None
            stage="formal"
            try:
                if worker is None:
                    t=time.monotonic()
                    extra={"BERBERIS_GEARUP_MIN_INSNS":"100000000"} if a.negative=="no-heavy" else None
                    if observer: extra = {**(extra or {}), **observer.env}
                    worker=Worker(cmd,profile,extra)
                    timings["start"]=time.monotonic()-t
                source=observed_failures.reference_source(a.reference/"answers",key) if digitalis else None
                if digitalis and source=="native+qemu-undefined" and defined:
                    # Do not synthesize register values for a word that both independent
                    # references rejected. Check an actual call, not a warm-up success.
                    value=worker.ask(entry["index"],[blobs[0]])
                    row["source"]=source
                    row["actual_result"]=value.hex()
                    raise ProbeError("native and QEMU received SIGILL; Digitalis returned a value")
                if a.mode=="two-gear" and heavy and defined:
                    stage="warm"
                    t=time.monotonic()
                    if worker.ask(entry["index"],[blobs[0]],oracle.WARM_COUNT)!=b"W":
                        raise ProbeError("bad warm acknowledgement")
                    timings["warm"]=time.monotonic()-t
                    t=time.monotonic()
                    row["heavy_before"]=worker.require(entry["pc"],("heavy",),start=entry["hot_pc"],end=entry["end_pc"])
                    timings["evidence"]=time.monotonic()-t
                    if a.negative=="no-heavy": raise ProbeError("negative control unexpectedly reached heavy")
                    if worker.ask(entry["index"],[blobs[0]],1024)!=b"W":
                        raise ProbeError("bad post-install warm acknowledgement")
                t=time.monotonic()
                stage="formal"
                if observer:
                    raw,row["executed_paths"]=observer.measure(worker,entry,blobs,a.mode,heavy,lite,defined)
                else:
                    raw=worker.ask(entry["index"],blobs)
                timings["measure"]=time.monotonic()-t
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
                    if problem: raise ProbeError(problem)
                if digitalis and not defined:
                    raise ProbeError("decoder said undefined but guest returned a result")
                if profile and row["expected_tier"]=="heavy":
                    row["tier_after"]=worker.require(entry["pc"],("heavy",),start=entry["hot_pc"],end=entry["end_pc"])
                elif profile and lite:
                    if entry.get("form")=="getpid-pair":
                        row["tier_after"]=worker.require_span(entry["pc"],entry["end_pc"],("lite","lite_range"))
                    else:
                        row["tier_after"]=worker.require(entry["pc"],("lite","lite_range"),end=entry["end_pc"])
                elif profile:
                    row["tier_after"]="no translated region; support receipt requires interpreter fallback"
                    if worker.evidence(entry["pc"],entry["hot_pc"]): raise ProbeError("unexpected translation for fallback case")
                if digitalis:
                    ref=(a.reference/"answers"/(key+".z")).read_bytes()
                    expected=zlib.decompress(ref)
                    if a.negative=="wrong-value":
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
                    severity_report=severity.Report(oracle.OWNERS[meta["category"]],entry,a.mode,
                        row["executed_paths"],meta["seed"],oracle.LAYOUT) if frozen else None
                    if system_values:
                        tail=oracle.OWNERS[meta["category"]].tail_inputs(meta["seed"],meta["weekly"])
                        accepted=system_value_result(expected,raw,blobs,entry,a.mode,meta["seed"],
                                                     known,chunk["stack"],tail,row)
                    else:
                        wrong,accepted=mismatch(expected,raw,blobs,entry,a.mode,meta["seed"],known,chunk["stack"],
                                                compact=bool(observer),severity_report=severity_report)
                    if severity_report is not None: row["severity"]=severity_report.as_dict()
                    if system_values and row["new_mismatches"] and meta["category"]=="sys-state-hints":
                        # Logs may be truncated: retain exact, normalized fixed-input
                        # identity plus register-by-register expected/actual bytes.
                        row["mismatches"]=row["new_mismatches"]
                    seen.update(accepted)
                    if frozen:
                        # Fixed inputs are compared exactly with the reviewed list. Inputs from
                        # another seed cannot be listed in advance: they are counted apart, and
                        # are red only when this test gets registers wrong that it never did.
                        paths=row["executed_paths"]
                        limit=len(blobs)-oracle.OWNERS[meta["category"]].tail_inputs(meta["seed"],meta["weekly"])
                        extra=[w for w in wrong if w["case"]>=limit]
                        wrong=[w for w in wrong if w["case"]<limit]
                        verdict=frozen.observe(key,wrong,paths)
                        if "added_fixed_start" in entry:
                            try:
                                frozen.confirm_transition(key,wrong,entry["added_fixed_start"])
                            except ValueError as exc:
                                row["status"]="failed"; row["error"]=str(exc); row["source"]=source
                                print(f"{key}: {exc}",file=sys.stderr)
                                continue  # preserve the other independent encodings' results
                        if verdict in ("failed","unexpected-pass"):
                            row["baseline_changes"]=frozen.changes(key,wrong,paths,entry.get("added_fixed_start",limit))
                        reviewed=frozen.reviewed_fields(key)
                        novel=[w for w in extra if frozenset(d["field"] for d in w["diffs"]) not in reviewed]
                        if extra:
                            row["random_wrong_inputs"]=len(extra)
                            row["random_mismatches"]=[{**w,"input_bytes":blobs[w["case"]].hex(),
                                "tier":paths[w["case"]]} for w in extra]
                        new_default=severity.new_default_errors(severity_report.details,limit)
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
                                continue
                            row["first_unregistered_mismatch"]=first
                            if serious:
                                print("DEFAULT FPCR: genuine new numerical discrepancy",file=sys.stderr)
                            print("first unregistered mismatch: "+json.dumps({**first,"encoding":entry["word"],
                                  "asm":entry["asm"],"seed":meta["seed"],"input_bytes":blobs[first["case"]].hex()}),file=sys.stderr)
                        row["status"]="known-failure" if verdict=="passed" and accepted else verdict
                    elif not system_values:
                        row["status"]="failed" if wrong else "known-failure" if accepted else "passed"
                    row["source"]=json.loads((a.reference/"answers"/(key+".json")).read_text())["source"]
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
                        if native_row.get("signal")!=-signal.SIGILL:
                            raise ProbeError("native reference failed for a non-ISA reason")
                        source="qemu"
                    (ref_dir/(key+".z")).write_bytes(zlib.compress(raw,1))
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":source}))
                    row["status"]="passed";row["source"]=source
            except (ProbeError,OSError) as exc:
                code=None
                if worker is not None:
                    code=worker.stop();worker=None
                row["error"]=str(exc)
                row["process_exit"]=code
                precise=(isinstance(exc,sigill_protocol.GuestFault) and exc.address==entry["pc"] and
                         code==sigill_protocol.EXIT)
                needs_witness=getattr(oracle.OWNERS[meta["category"]],"observe_tiers",False)
                if precise and digitalis and stage=="warm":
                    # A warm-up fault is not a formal result. Use one fresh, unwarmed
                    # worker and the fixed ordinary input, never retry a wrong value.
                    row["warm_fault_pc"]=exc.address
                    verifier=None
                    observed=None
                    try:
                        verifier=Worker(cmd,profile,observer.env if observer else None)
                        returned=verifier.ask(entry["index"],[blobs[0]])
                        row["formal_after_warm_result"]=returned.hex()
                    except (ProbeError,OSError) as exc2:
                        observed=exc2
                    finally:
                        verification_exit=verifier.stop() if verifier else None
                    precise=(isinstance(observed,sigill_protocol.GuestFault) and observed.address==entry["pc"] and
                             verification_exit==sigill_protocol.EXIT)
                    if precise:
                        stage="formal"
                        row["fresh_formal_after_warm"]=True
                    else:
                        row["error"]="warm guest SIGILL was not confirmed on an independent ordinary input"
                if precise:
                    row["guest_fault_pc"]=exc.address
                    row["guest_fault_stage"]=stage
                a7=meta["category"] in ("crypto-aes-poly","crypto-sha-sm","sys-state-hints")
                genuine=precise or (not needs_witness and not a7 and code==-signal.SIGILL)
                row["signal"]=-signal.SIGILL if genuine else None if code==-signal.SIGILL else code
                if digitalis and genuine and stage=="formal" and getattr(exc,"sample",0):
                    row["guest_fault_input"]=exc.sample
                    row["error"]=f"guest SIGILL only at input {exc.sample}; earlier inputs returned values"
                elif digitalis and genuine and stage=="formal":
                    answer=observed_failures.reference_source(a.reference/"answers",key)
                    if answer is not None:
                        row["status"]=sigill_protocol.verdict(known_sigill,key,a.mode,answer)
                        row["source"]=answer
                        # A QEMU-only positive reference is still positive;
                        # never relabel it as physical native evidence.
                        row["reference_supported"]=answer in ("native","qemu","native+qemu")
                        if row["status"]=="failed":
                            row["error"]="unregistered guest SIGILL on an encoding that a reference executes"
                    else:
                        row["error"]="guest SIGILL, but independent reference failed/missing (not confirmed)"
                elif qemu and genuine and native_rows[key].get("signal")==-signal.SIGILL:
                    row["status"]="undefined-confirmed"
                    row["source"]="native+qemu-undefined"
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":row["source"]}))
                elif native and genuine:
                    row["status"]="native-unsupported"
                print(f"{key} {entry['asm']} mode={a.mode} seed={meta['seed']} {row['status']}: {exc}; exit={code}\n"
                      f"reproduce: {sys.executable} tests/insn/check.py --reference {a.reference} "
                      f"--inventory {a.inventory} --mode {a.mode} --root {a.root or '.'} "
                      f"--only {key} --results repro.json",file=sys.stderr)
                if a.negative:
                    if a.negative=="no-heavy" and "missing expected tier evidence" in str(exc):
                        print("negative control: absent heavy rejected",file=sys.stderr)
                        raise SystemExit(1)
                    raise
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
    # XPASS always fails; compare the fixed case/diff tuple, not output hash.
    unexpected=set(k for k in known if k[1]==a.mode and k[0] in rows)-seen
    for key in unexpected:
        rows[key[0]]["status"]="unexpected-pass"
    a.results.write_text(json.dumps({"mode":a.mode,"category":meta["category"],"seed":meta["seed"],
                        "elapsed":time.monotonic()-began,"guest_caps":caps,"rows":rows},indent=2))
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
