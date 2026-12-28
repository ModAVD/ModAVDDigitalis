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
import oracle


class ProbeError(RuntimeError): pass


class GuestUndefined(ProbeError):
    def __init__(self,word,pc,undefined_line,signal_line):
        super().__init__(f"guest SIGILL at 0x{pc:x}, encoding {word}")
        self.evidence={"word":word,"pc":pc,"signal":4,"undefined_line":undefined_line,
                       "signal_line":signal_line}


class GuestDiagnostic:
    """Parse only this worker's current query; never turn a timeout into SIGILL."""
    UNDEFINED=re.compile(r"\bUndefined arm64 instruction 0x([0-9a-f]{1,8}) at 0x([0-9a-f]+)$")
    SIGNAL=re.compile(r"\bGuest signal 4 \(fault_addr=0x([0-9a-f]+), pc=0x([0-9a-f]+)\) has no guest handler$")
    def __init__(self):
        self.partial=b""
        self.undefined=None
    def feed(self,data):
        sys.stderr.buffer.write(data)
        sys.stderr.buffer.flush()
        lines=(self.partial+data).split(b"\n")
        self.partial=lines.pop()
        for b in lines:
            line=b.decode("utf-8","replace").rstrip("\r")
            if match:=self.UNDEFINED.search(line):
                self.undefined=(f"{int(match[1],16):08x}",int(match[2],16),line)
            elif match:=self.SIGNAL.search(line):
                if self.undefined and int(match[1],16)==int(match[2],16)==self.undefined[1]:
                    raise GuestUndefined(*self.undefined,line)
                raise ProbeError("unhandled guest SIGILL without matching undefined word/PC")
            elif re.search(r"\bGuest signal [0-9]+ \(fault_addr=0x[0-9a-f]+, pc=0x[0-9a-f]+\) has no guest handler$",line):
                # Other terminal signals are ordinary failures, never undefined.
                raise ProbeError("unhandled guest fault: "+line)
        if len(self.partial)>65536:
            raise ProbeError("unterminated guest diagnostic")


def strict_read(fd,size,timeout=60,stderr_fd=None,diagnostics=None):
    deadline=time.monotonic()+timeout
    out=bytearray()
    while len(out)<size:
        fds=[fd]+([stderr_fd] if stderr_fd is not None else [])
        ready=select.select(fds,[],[],max(0,deadline-time.monotonic()))[0]
        if not ready:
            raise ProbeError("read timeout")
        if stderr_fd is not None and stderr_fd in ready:
            data=os.read(stderr_fd,65536)
            if data:
                diagnostics.feed(data)
            else:
                stderr_fd=None
        if fd in ready:
            data=os.read(fd,min(size-len(out),65536))
            if not data:
                raise ProbeError(f"short result: {len(out)}/{size} bytes")
            out.extend(data)
    return bytes(out)


def exact_guest_undefined(evidence,entry):
    if not entry or not evidence or evidence.get("signal")!=4 or evidence.get("word")!=entry["word"] or evidence.get("pc")!=entry["pc"]:
        return False
    word=GuestDiagnostic.UNDEFINED.search(evidence.get("undefined_line",""))
    sig=GuestDiagnostic.SIGNAL.search(evidence.get("signal_line",""))
    return bool(word and sig and int(word[1],16)==int(entry["word"],16)
                and int(word[2],16)==int(sig[1],16)==int(sig[2],16)==entry["pc"])


def guest_rejection_status(defined,evidence,entry,source,native,qemu):
    """Runtime rejection cannot turn a supported decoding into a pass."""
    if defined is not False or not exact_guest_undefined(evidence,entry):
        return None
    if (not native or not qemu or native.get("word")!=entry["word"] or qemu.get("word")!=entry["word"]
            or native.get("pc")!=entry["pc"] or qemu.get("pc")!=entry["pc"]):
        return None
    native_sigill=(native.get("status")=="native-unsupported" and native.get("signal")==-signal.SIGILL)
    qemu_sigill=(qemu.get("status")=="undefined-confirmed" and qemu.get("signal")==-signal.SIGILL)
    if source=="native+qemu-undefined" and native_sigill and qemu_sigill:
        return "undefined-confirmed"
    # A real architectural value with a decoder-negative receipt is not an
    # undefined architecture encoding. Keep this as a product capability
    # rejection, with the original independently observed value available.
    if source=="native+qemu" and native.get("status")=="passed" and qemu.get("status")=="passed" and qemu.get("source")==source:
        return "decoder-unsupported-confirmed"
    if source=="native-only-qemu-sigill" and native.get("status")=="passed" and qemu.get("status")=="reference-native-only" and qemu.get("signal")==-signal.SIGILL:
        return "decoder-unsupported-confirmed"
    if source=="qemu" and native_sigill and qemu.get("status")=="passed" and qemu.get("source")==source:
        return "decoder-unsupported-confirmed"
    return None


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
    def ask(self,index,blobs,warm=0):
        payload=struct.pack("<QQQ",index,len(blobs),warm)+b"".join(blobs)
        strict_write(self.proc.stdin.fileno(),payload)
        return strict_read(self.proc.stdout.fileno(),1 if warm else len(blobs)*oracle.RECORD,
                           stderr_fd=self.proc.stderr.fileno() if self.proc.stderr else None,
                           diagnostics=GuestDiagnostic() if self.proc.stderr else None)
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


def mismatch(expected,actual,blobs,entry,mode,seed,known,stack=None):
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
    ref_receipts={}
    if a.mode in oracle.MODES and meta["category"].startswith("mem-"):
        for ref in ("native","qemu"):
            report=a.reference/(ref+".json")
            # A missing reference result must not remove the remaining shards
            # from the report. Nothing can be confirmed using this absence.
            if report.is_file():
                data=json.loads(report.read_text())
                if (data.get("mode")==ref and data.get("category")==meta["category"]
                        and data.get("seed")==meta["seed"]):
                    ref_receipts[ref]=data["rows"]
    seen=set()
    rows={}
    began=time.monotonic()
    # Append-only, flushed milestones survive an interrupted cloud shard. Do
    # not reconstruct a successful result file from them; the aggregate gate
    # still requires complete JSON for every planned entry and mode.
    progress=a.results.with_suffix(".progress.jsonl")
    progress.write_text("")
    def journal(key,event,**details):
        msg={"key":key,"event":event,"elapsed":round(time.monotonic()-began,3),**details}
        with progress.open("a",encoding="utf-8") as file:
            file.write(json.dumps(msg,separators=(",",":"))+"\n")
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
        ref_dir=a.reference/("native" if native else "answers")
        ref_dir.mkdir(exist_ok=True)
        worker=None
        for entry in chunk["entries"]:
            key=entry["key"]; word=entry["word"]
            if a.only and key!=a.only: continue
            if word not in receipts: raise ValueError(f"missing decode/tiers: {word}")
            defined,lite,heavy=receipts[word]
            timings={}
            status="failed"
            row={**entry,"case_count":0,"heavy_only":defined and heavy and not lite,"expected_tier":
                 ("undefined" if not defined else "heavy" if a.mode=="two-gear" and heavy else
                  "lite" if profile and lite else "interpreter"),"status":status,"timing":timings}
            rows[key]=row
            journal(key,"started",word=word,mode=a.mode)
            try:
                blobs=oracle.entry_seeds(entry,meta,chunk)
                row["case_count"]=len(blobs)
                if worker is None:
                    t=time.monotonic()
                    extra={"BERBERIS_GEARUP_MIN_INSNS":"100000000"} if a.negative=="no-heavy" else None
                    worker=Worker(cmd,profile,extra,guest_diagnostics=digitalis and meta["category"].startswith("mem-"))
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
                raw=worker.ask(entry["index"],blobs)
                timings["measure"]=time.monotonic()-t
                if isinstance(entry["chain"],dict) and entry["chain"].get("matched_store"):
                    oracle.OWNERS[meta["category"]].check_matched_store(
                        entry,blobs,raw,chunk["symbols"],oracle.LAYOUT)
                if isinstance(entry["chain"],dict) and entry["chain"].get("mops"):
                    descriptor=oracle.OWNERS[meta["category"]]
                    raw,row["mops_implementation_options"]=descriptor.mops_result(
                        entry,blobs,raw,chunk["symbols"],oracle.LAYOUT,native or qemu)
                if digitalis and not defined:
                    raise ProbeError("decoder said undefined but guest returned a result")
                if profile and row["expected_tier"]=="heavy":
                    row["tier_after"]=worker.require(entry["pc"],("heavy",),start=entry["hot_pc"],end=entry["end_pc"])
                elif profile and lite:
                    start=entry["hot_pc"] if isinstance(entry["chain"],dict) and entry["chain"].get("leading") else entry["pc"]
                    row["tier_after"]=worker.require(entry["pc"],("lite","lite_range"),start=start,end=entry["end_pc"])
                elif profile:
                    row["tier_after"]="no translated region; support receipt requires interpreter fallback"
                    if worker.evidence(entry["pc"],entry["hot_pc"]): raise ProbeError("unexpected translation for fallback case")
                if digitalis:
                    answer_meta=a.reference/"answers"/(key+".json")
                    if answer_meta.is_file():
                        oracle_source=json.loads(answer_meta.read_text())["source"]
                        if oracle_source in ("native-and-pinned-qemu-sigill","native+qemu-undefined"):
                            row["status"]="reference-unavailable"; row["source"]=oracle_source
                            row["error"]="guest ran; neither ARM nor pinned QEMU returned a value; not passed"
                            continue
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
                    wrong,accepted=mismatch(expected,raw,blobs,entry,a.mode,meta["seed"],known,chunk["stack"])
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
            except (ProbeError,OSError,ValueError,KeyError,OverflowError) as exc:
                code=None
                if worker is not None:
                    code=worker.stop();worker=None
                row["error"]=str(exc)
                row["signal"]=code
                if isinstance(exc,GuestUndefined):
                    row["guest_undefined"]=exc.evidence
                    # The host may hang after its own explicit terminal guest
                    # signal. Keep the host exit (-SIGKILL, etc.) separate.
                    answer_path=a.reference/"answers"/(key+".json")
                    try:
                        source=json.loads(answer_path.read_text())["source"] if answer_path.is_file() else None
                    except (OSError,ValueError,KeyError):
                        source=None
                    row["source"]=source
                    status=guest_rejection_status(defined,exc.evidence,entry,source,
                                ref_receipts.get("native",{}).get(key),ref_receipts.get("qemu",{}).get(key))
                    if status=="decoder-unsupported-confirmed":
                        # Check the real reference record is still present,
                        # complete and bound to this run (never merely a label).
                        reference_path=a.reference/"answers"/(key+".z")
                        if not reference_path.is_file():
                            status=None
                        else:
                            try:
                                reference=zlib.decompress(reference_path.read_bytes())
                            except (OSError,zlib.error):
                                reference=b""
                            if len(reference)!=len(blobs)*oracle.RECORD:
                                status=None
                            else:
                                row["reference_value_sha256"]=hashlib.sha256(reference).hexdigest()
                    if status is not None:
                        row["status"]=status
                    elif not exact_guest_undefined(exc.evidence,entry):
                        row["error"]="guest SIGILL at a different word/PC; not a tested target"
                    elif defined:
                        row["error"]="supported decoder word raised guest SIGILL; not a confirmed unsupported instruction"
                    else:
                        row["error"]="guest SIGILL without independent complete reference classification"
                elif digitalis and meta["category"].startswith("mem-") and code==-signal.SIGILL:
                    row["error"]="host SIGILL without exact guest word/PC; no target attribution"
                elif (digitalis and code==-signal.SIGILL and isinstance(entry["chain"],dict)
                        and entry["chain"].get("setup_may_sigill")):
                    row["error"]="fixture setup or tested instruction raised SIGILL; no target attribution"
                elif not defined and digitalis and code==-signal.SIGILL:
                    row["status"]="undefined-confirmed"
                    evidence_path=a.reference/"answers"/(key+".json")
                    if evidence_path.is_file():
                        answer=json.loads(evidence_path.read_text())
                        row["source"]=answer["source"]
                        row["reference_supported"]=answer["source"] in ("native+qemu","native-only-qemu-sigill")
                    else:
                        row["status"]="failed"; row["error"]="undefined without a reference receipt"
                elif qemu and code==-signal.SIGILL and native_rows[key].get("status")=="passed":
                    # The real ARM host completed this exact word. A pinned
                    # QEMU lacking an optional extension is not a value oracle
                    # here. Never use this for disagreement, timeout or SEGV.
                    nr=a.reference/"native"/(key+".z")
                    payload=nr.read_bytes()
                    if len(zlib.decompress(payload))!=len(blobs)*oracle.RECORD:
                        raise ProbeError("truncated independent native reference")
                    (ref_dir/(key+".z")).write_bytes(payload)
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":"native-only-qemu-sigill"}))
                    row["status"]="reference-native-only";row["source"]="native-only-qemu-sigill"
                elif qemu and not defined and code==-signal.SIGILL and native_rows[key].get("signal")==-signal.SIGILL:
                    row["status"]="undefined-confirmed"
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":"native+qemu-undefined"}))
                elif qemu and defined and code==-signal.SIGILL and native_rows[key].get("signal")==-signal.SIGILL:
                    row["status"]="reference-unavailable";row["source"]="native-and-pinned-qemu-sigill"
                    (ref_dir/(key+".json")).write_text(json.dumps({"source":row["source"]}))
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
            finally:
                journal(key,"finished",status=row["status"],cases=row["case_count"],
                        signal=row.get("signal"),error=row.get("error","")[:240])
        if worker: worker.stop()
    if not rows: raise ValueError("no selected probes")
    # XPASS always fails; compare the fixed case/diff tuple, not output hash.
    unexpected=set(k for k in known if k[1]==a.mode and k[0] in rows)-seen
    for key in unexpected:
        rows[key[0]]["status"]="unexpected-pass"
    a.results.write_text(json.dumps({"mode":a.mode,"category":meta["category"],"seed":meta["seed"],
                        "elapsed":time.monotonic()-began,"rows":rows},indent=2))
    if a.negative: raise ValueError("negative control produced no expected rejection")
    if any(v["status"] in ("failed","unexpected-pass","reference-unavailable") for v in rows.values()):
        raise SystemExit(1)


if __name__=="__main__":
    # QEMU needs the native receipts to distinguish unsupported hardware and
    # a failed native harness. Import only the expected artifact path.
    if "--mode" in sys.argv and sys.argv[sys.argv.index("--mode")+1]=="qemu":
        folder=Path(sys.argv[sys.argv.index("--reference")+1])
        native_rows=json.loads((folder/"native.json").read_text())["rows"]
    main()
