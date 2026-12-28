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
import tempfile
import time
import zlib
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle, fp_observer


class ProbeError(RuntimeError): pass


UNDEFINED_LOG=re.compile(r"\bUndefined arm64 instruction 0x([0-9a-f]{1,8}) at 0x([0-9a-f]+)$")
FATAL_LOG=re.compile(r"\bGuest signal (\d+) \(fault_addr=(0x[0-9a-f]+), pc=(0x[0-9a-f]+)\) has no guest handler$")


class GuestFault(ProbeError):
    def __init__(self,line,guest_signal,guest_pc,fault_addr,undefined_line):
        super().__init__("terminal guest diagnostic: "+line)
        self.guest_signal=guest_signal
        self.guest_pc=guest_pc
        self.evidence={"signal":guest_signal,"pc":guest_pc,"fault_addr":fault_addr,
                       "undefined_line":undefined_line,"signal_line":line}


def unsupported_guest_rejection(defined,evidence,entry):
    """Only a decoder-undefined target and two exact guest messages count.

    Host SIGKILL, long waits, and actual SIGILL on a decoder-supported encoding
    are not substitutes. Revalidate the raw receipt also in the final summary.
    """
    if defined or not evidence or evidence.get("signal")!=signal.SIGILL:
        return False
    word=UNDEFINED_LOG.search(evidence.get("undefined_line") or "")
    fault=FATAL_LOG.search(evidence.get("signal_line") or "")
    return bool(word and fault and int(fault[1])==signal.SIGILL and
                int(word[1],16)==int(entry["word"],16) and
                int(word[2],16)==int(fault[2],16)==int(fault[3],16)==
                evidence.get("fault_addr")==evidence.get("pc")==entry["pc"])


def wait_ready(fd,writing,deadline,stalled):
    """Keep the original I/O deadline; inspect terminal diagnostics only on stalls."""
    while True:
        remaining=max(0,deadline-time.monotonic())
        limit=min(remaining,.25) if stalled else remaining
        ready=select.select([] if writing else [fd], [fd] if writing else [],[],limit)
        if ready[1 if writing else 0]: return
        if stalled: stalled()
        if time.monotonic()>=deadline:
            raise ProbeError("write timeout" if writing else "read timeout")


def strict_read(fd,size,timeout=60,stalled=None):
    deadline=time.monotonic()+timeout
    out=bytearray()
    while len(out)<size:
        wait_ready(fd,False,deadline,stalled)
        data=os.read(fd,min(size-len(out),65536))
        if not data:
            if stalled: stalled()
            raise ProbeError(f"short result: {len(out)}/{size} bytes")
        out.extend(data)
    return bytes(out)


def strict_write(fd,data,stalled=None):
    deadline=time.monotonic()+60
    view=memoryview(data)
    while view:
        wait_ready(fd,True,deadline,stalled)
        view=view[os.write(fd,view[:4096]):]


def map_path(pid):
    return Path(f"/data/local/tmp/perf-{pid}.map")


def clear_own_map():
    map_path(os.getpid()).unlink(missing_ok=True)


class Worker:
    def __init__(self,cmd,profile=False,extra=None,terminal_diagnostics=False):
        env=dict(os.environ,**(extra or {}))
        if profile:
            env["BERBERIS_PROFILING"]="1"
            # The profile map is written before the translation is published.
            # Optimize on the guest thread, so that an acknowledged warm batch
            # means the mapped region is already the one that runs.
            env["BERBERIS_OPTIMIZER_THREAD"]="0"
        # A known guest fault can leave the host runner stuck while dumping its
        # registers. A private regular file cannot backpressure the child;
        # probe it only when the protocol stalls, and preserve stderr verbatim.
        self.diagnostic_file=tempfile.TemporaryFile() if terminal_diagnostics else None
        self.diagnostic_pos=0
        self.diagnostic_tail=b""
        self.undefined_line=None
        try:
            self.proc=subprocess.Popen(cmd,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                                       stderr=self.diagnostic_file,
                                       preexec_fn=clear_own_map if profile else None,bufsize=0)
        except BaseException:
            if self.diagnostic_file: self.diagnostic_file.close()
            raise
        self.map=map_path(self.proc.pid) if profile else None
        self.elf=Path(cmd[-1]).name
    def ask(self,index,blobs,warm=0):
        if len(blobs) > oracle.MAX_CASES and not warm:
            return b"".join(self.ask(index,blobs[i:i+oracle.MAX_CASES]) for i in range(0,len(blobs),oracle.MAX_CASES))
        payload=struct.pack("<QQQ",index,len(blobs),warm)+b"".join(blobs)
        monitor=self.check_terminal if self.diagnostic_file else None
        if monitor:
            # Associate diagnostics with this request, not stale messages from
            # an unrelated site or an earlier input in the persistent ELF.
            self.diagnostic_pos=os.fstat(self.diagnostic_file.fileno()).st_size
            self.diagnostic_tail=b""
            self.undefined_line=None
        strict_write(self.proc.stdin.fileno(),payload,stalled=monitor)
        return strict_read(self.proc.stdout.fileno(),1 if warm else len(blobs)*oracle.RECORD,
                           stalled=monitor)
    def check_terminal(self):
        if not self.diagnostic_file: return
        fd=self.diagnostic_file.fileno()
        end=os.fstat(fd).st_size
        while self.diagnostic_pos<end:
            data=os.pread(fd,min(65536,end-self.diagnostic_pos),self.diagnostic_pos)
            if not data: break
            self.diagnostic_pos+=len(data)
            lines=(self.diagnostic_tail+data).split(b"\n")
            self.diagnostic_tail=lines.pop()
            for raw in lines:
                line=raw.decode(errors="replace").rstrip("\r")
                if UNDEFINED_LOG.search(line):
                    self.undefined_line=line
                elif match:=FATAL_LOG.search(line):
                    raise GuestFault(line,int(match[1]),int(match[3],16),
                                     int(match[2],16),self.undefined_line)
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
        if self.diagnostic_file:
            self.diagnostic_file.seek(0)
            while block:=self.diagnostic_file.read(65536):
                sys.stderr.buffer.write(block)
            sys.stderr.buffer.flush()
            self.diagnostic_file.close()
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


def load_known():
    rows={}
    for line in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines():
        if not line or line.startswith("#"): continue
        if not line.startswith("insn "):
            # Other lanes may have their own explicitly labelled lines.
            if line.startswith(("program ","android ")): continue
            raise ValueError("unrecognized failure record")
        item=json.loads(line[5:])
        key=(item["key"],item["mode"],item["case"])
        if key in rows: raise ValueError(f"duplicate known mismatch {key}")
        rows[key]=item
    return rows


def mismatch(expected,actual,blobs,entry,mode,seed,known,stack=None,compact=False):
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
        previous=known.get(key)
        if previous and all(previous.get(k)==v for k,v in observed.items()):
            accepted.add(key)
        else:
            observations.append(observed)
            if compact and len(observations) > 1: continue  # all records remain in the shard JSON
            print(json.dumps({**observed,"encoding":entry["word"],"asm":entry["asm"],"seed":seed,
                              "input_bytes":blob.hex()}),file=sys.stderr)
    return observations,accepted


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
    profile=a.mode in ("lite-translate-or-interpret","two-gear")
    known=load_known()
    seen=set()
    rows={}
    began=time.monotonic()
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
            try:
                if worker is None:
                    t=time.monotonic()
                    extra={"BERBERIS_GEARUP_MIN_INSNS":"100000000"} if a.negative=="no-heavy" else None
                    if observer: extra = {**(extra or {}), **observer.env}
                    worker=Worker(cmd,profile,extra,terminal_diagnostics=bool(observer))
                    timings["start"]=time.monotonic()-t
                if a.mode=="two-gear" and heavy and defined:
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
                if observer:
                    raw,row["executed_paths"]=observer.measure(worker,entry,blobs,a.mode,heavy,lite,defined)
                else:
                    raw=worker.ask(entry["index"],blobs)
                timings["measure"]=time.monotonic()-t
                if digitalis and not defined:
                    raise ProbeError("decoder said undefined but guest returned a result")
                if profile and row["expected_tier"]=="heavy":
                    row["tier_after"]=worker.require(entry["pc"],("heavy",),start=entry["hot_pc"],end=entry["end_pc"])
                elif profile and lite:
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
                        if hasattr(descriptor,"negative_offsets"):
                            controls.extend(descriptor.negative_offsets(entry,oracle.LAYOUT))
                        for label,offset,mask,field in controls:
                            flip=bytearray(expected)
                            flip[offset]^=mask
                            observed,_=mismatch(bytes(flip),raw,blobs,entry,a.mode,meta["seed"],{},chunk["stack"])
                            if (len(observed)!=1 or observed[0]["case"]!=0 or
                                    [d["field"] for d in observed[0]["diffs"]]!=[field]):
                                raise ProbeError("corrupted result did not fail on the intended field: "+label)
                        # Print success diagnostics only after every check of
                        # this category passed (CI greps the X0 control line).
                        for label,_,_,_ in controls:
                            print(f"negative control: wrong {label} rejected",file=sys.stderr)
                        raise SystemExit(1)
                    wrong,accepted=mismatch(expected,raw,blobs,entry,a.mode,meta["seed"],known,chunk["stack"],compact=bool(observer))
                    if observer and wrong: row["unregistered_mismatches"]=wrong
                    seen.update(accepted)
                    row["status"]="failed" if wrong else "known-failure" if accepted else "passed"
                    row["source"]=json.loads((a.reference/"answers"/(key+".json")).read_text())["source"]
                elif native:
                    (ref_dir/(key+".z")).write_bytes(zlib.compress(raw,1))
                    row["status"]="passed";row["source"]="native"
                else:
                    # Run QEMU once for all three Digitalis modes.
                    nr=a.reference/"native"/(key+".z")
                    if nr.exists():
                        if mismatch(zlib.decompress(nr.read_bytes()),raw,blobs,entry,"qemu",meta["seed"],{},chunk["stack"])[0]:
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
                fault=exc if isinstance(exc,GuestFault) else None
                if worker is not None:
                    if fault is None:
                        try: worker.check_terminal()
                        except GuestFault as diagnostic: fault=diagnostic
                    code=worker.stop();worker=None
                row["error"]=str(exc)
                row["signal"]=code
                # Record guest signal/PC, both log lines and actual host return
                # separately. Exact guest rejection is nonnumeric, and only
                # applicable to an instruction already declared unsupported.
                if fault is not None:
                    row["guest_fault"]=fault.evidence
                    row["terminal_diagnostic"]=str(fault)
                rejected=(unsupported_guest_rejection(defined,row.get("guest_fault"),entry)
                          if observer else not defined and code==-signal.SIGILL)
                if digitalis and rejected:
                    # No valid oracle receipt means no successful support check.
                    # A missing answer never aborts all subsequent encodings.
                    try:
                        answer=json.loads((a.reference/"answers"/(key+".json")).read_text())
                        source=answer["source"]
                        if source not in ("native+qemu","qemu","native+qemu-undefined"):
                            raise ValueError(f"unknown oracle source {source}")
                    except (OSError,ValueError,KeyError) as missing:
                        row["error"]+=f"; missing independent receipt: {missing}"
                    else:
                        row["reference_supported"]=source in ("native+qemu","qemu")
                        row["status"]=("decoder-unsupported-confirmed" if row["reference_supported"]
                                       else "undefined-confirmed") if observer else "undefined-confirmed"
                        row["source"]=source
                elif qemu and not defined and code==-signal.SIGILL and native_rows[key].get("signal")==-signal.SIGILL:
                    row["status"]="undefined-confirmed"
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":"native+qemu-undefined"}))
                elif native and code==-signal.SIGILL:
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
    # XPASS always fails; compare the fixed case/diff tuple, not output hash.
    unexpected=set(k for k in known if k[1]==a.mode and k[0] in rows)-seen
    for key in unexpected:
        rows[key[0]]["status"]="unexpected-pass"
    a.results.write_text(json.dumps({"mode":a.mode,"category":meta["category"],"seed":meta["seed"],
                        "elapsed":time.monotonic()-began,"rows":rows},indent=2))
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
