# SPDX-License-Identifier: Apache-2.0
"""Run, judge and list the sys-isolated words: one process per word, one clock per input."""
import json
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import sys
import time
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check, isolated, oracle

LISTED="known-isolated.tsv"
COLUMNS="word mode case input expected actual run".split()
GUEST_FAULT=re.compile(rb"Guest signal (\d+) \(fault_addr=(\S+), pc=(\S+)\) has no")


class Ended(Exception):
    """The process gave no result for this input. str() is the outcome that is compared."""


class Hung(Ended): pass


class Probe(check.Worker):
    # A hang is an input that is still running after SOFT seconds AND has used
    # BURN seconds of its own CPU time. On a slow or busy machine the CPU time
    # is missing, so the wait goes on, up to HARD, and the real result counts.
    SOFT,BURN,HARD,SETUP=2.0,1.5,30.0,120.0

    def __init__(self,cmd,profile=False):
        super().__init__(cmd,profile,guest_diagnostics=True)
        self.log=b""

    def cpu(self):
        fields=Path(f"/proc/{self.proc.pid}/stat").read_text().rsplit(")",1)[1].split()
        return (int(fields[11])+int(fields[12]))/os.sysconf("SC_CLK_TCK")

    def drain(self,wait):
        """Return whether stdout is readable. Keep the end of stderr and never let that pipe fill up."""
        fds=[self.proc.stdout]+([self.proc.stderr] if self.proc.stderr else [])
        ready=select.select(fds,[],[],wait)[0]
        if self.proc.stderr in ready:
            data=os.read(self.proc.stderr.fileno(),65536)
            if data: self.log=(self.log+data)[-65536:]
            else: self.proc.stderr.close(); self.proc.stderr=None
        return self.proc.stdout in ready

    def receive(self,size,pc=None):
        """Read size bytes. With pc, this is a measured input: a hang or an exit is its outcome."""
        began=time.monotonic(); spent=self.cpu(); out=b""
        while len(out)<size:
            if self.drain(.05):
                data=os.read(self.proc.stdout.fileno(),size-len(out))
                if not data:
                    if out or pc is None: raise check.ProbeError(f"process ended after {len(out)}/{size} bytes: {self.log[-300:]!r}")
                    raise Ended(self.exit_text(pc))
                out+=data
                continue
            waited=time.monotonic()-began
            if pc is None:
                if waited>=self.SETUP: raise check.ProbeError("setup or warm-up did not finish")
            elif out: raise check.ProbeError("partial result record")
            elif waited>=self.SOFT and self.cpu()-spent>=self.BURN: raise Hung("timeout=spinning")
            elif waited>=self.HARD: raise Hung("timeout=blocked")
        return out

    def exit_text(self,pc):
        try: code=self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired: raise check.ProbeError("output closed by a process that did not exit")
        while self.proc.stderr and select.select([self.proc.stderr],[],[],0)[0]: self.drain(0)
        if 90<=code<=99: raise check.ProbeError(f"the fixture itself failed: exit {code}")
        fault=GUEST_FAULT.search(self.log)
        if not fault: return f"exit={code}"
        number=lambda text: 0 if text==b"(nil)" else int(text,16)
        return (f"exit={code} unhandled={int(fault[1])} pc={isolated.relative(number(fault[3]),pc)} "
                f"addr={isolated.relative(number(fault[2]),pc)}")

    def warm(self,index,state,count):
        check.strict_write(self.proc.stdin.fileno(),struct.pack("<QQ",index,count)+state)
        if self.receive(1)!=b"W": raise check.ProbeError("a warm-up call ended in a signal")

    def sample(self,index,state,pc):
        check.strict_write(self.proc.stdin.fileno(),struct.pack("<QQ",index,0)+state)
        if self.receive(1)!=b"S": raise check.ProbeError("missing start marker")
        return self.receive(isolated.RECORD.size,pc)

    def end(self):
        if self.proc.poll() is None: self.proc.kill()
        self.proc.wait(timeout=10)  # an unkillable process must stop the job, not be left behind
        for pipe in (self.proc.stdin,self.proc.stdout,self.proc.stderr):
            if pipe: pipe.close()
        return self.stop()


def measure(cmd,entry,profile,wanted,blobs,warm,probe=Probe):
    """Return one (outcome, frame or None) per input, plus tier notes and problems."""
    index,pc=entry["index"],entry["pc"]
    results=[]; notes={}; problems=[]; worker=None
    def fresh():
        started=probe(cmd,profile)
        try:
            if profile and wanted and warm is not None:
                started.warm(index,warm,oracle.WARM_COUNT if wanted==("heavy",) else 1)
                notes["heavy_before" if wanted==("heavy",) else "lite_before"]=started.require(pc,wanted)
                started.warm(index,warm,1024)
        except BaseException:
            started.end()
            raise
        return started
    try:
        for case,blob in enumerate(blobs):
            if worker is None: worker=fresh()
            frame=None
            try:
                frame=worker.sample(index,blob,pc)
                text=isolated.outcome(entry,blob,frame)
            except Ended as end: text=str(end)
            if profile and wanted:
                try: notes["tier_after"]=worker.require(pc,wanted,timeout=3 if frame else 0)
                except check.ProbeError as exc:
                    # A process that is gone cannot always show its map again.
                    if frame: problems.append(f"input {case}: {exc}")
                    else: notes.setdefault("tier_not_shown",[]).append(case)
            if frame is None:
                worker.end(); worker=None
                if text.startswith("timeout="):
                    # Only a hang that a second, new process repeats is a result.
                    again=fresh()
                    try: again.sample(index,blob,pc); second="a result"
                    except Ended as end: second=str(end)
                    finally: again.end()
                    if second!=text: problems.append(f"input {case}: {text}, then {second} in a new process")
            results.append((text,frame))
    finally:
        if worker: worker.end()
    return results,notes,problems


def read_listed(path,planned=None):
    """Reviewed wrong outcomes: {(word, mode): {case: (input, expected, actual)}}."""
    listed={}
    for text in path.read_text().splitlines():
        if not text or text.startswith("#"): continue
        fields=text.split("\t")
        if len(fields)!=len(COLUMNS): raise ValueError(f"malformed {path.name} row: {text}")
        word,modes,case,digest,expect,actual,run=fields
        modes=oracle.MODES if modes=="all" else modes.split(",")
        if (not re.fullmatch(r"[0-9a-f]{8}",word) or not re.fullmatch(r"\d",case) or not re.fullmatch(r"[0-9a-f]{16}",digest)
                or not re.fullmatch(r"\d{8,}",run) or not expect or not actual or expect==actual
                or set(modes)-set(oracle.MODES) or len(set(modes))!=len(modes)):
            raise ValueError(f"malformed {path.name} row: {text}")
        if planned is not None and word not in planned: raise ValueError(f"{path.name}: {word} is not scheduled")
        for mode in modes:
            cases=listed.setdefault((word,mode),{})
            if int(case) in cases: raise ValueError(f"{path.name}: duplicate {word} {mode} {case}")
            cases[int(case)]=(digest,expect,actual)
    return listed


def judge(digests,expect,actual,listed):
    """(status, new wrong cases, listed cases that are right now). Nothing is matched loosely."""
    if not len(digests)==len(expect)==len(actual): raise ValueError("incomplete inputs")
    wrong={i:(digests[i],expect[i],actual[i]) for i in range(len(actual)) if expect[i]!=actual[i]}
    new=[i for i in wrong if listed.get(i)!=wrong[i]]
    gone=[i for i in listed if i not in wrong]
    return "failed" if new else "unexpected-pass" if gone else "known-failure" if wrong else "passed",new,gone


def tier(mode,flags,warm):
    defined,lite,heavy=flags
    if not defined: return "undefined",()
    if mode=="two-gear" and heavy and warm is not None: return "heavy",("heavy",)
    if mode!="interpret-only" and mode in oracle.MODES and lite: return "lite",("lite","lite_range")
    return "interpreter",()


def negative_control(entry,blobs,frames,digests,expect,actual,listed):
    """Damage a real result. Each change alone must be rejected, also when the word has a listed error."""
    case=next(i for i,f in enumerate(frames) if f)
    changes=(("X5","x5",lambda v:v^1),("NZCV","nzcv",lambda v:v^(1<<28)),
             ("trap PC","kind",lambda v:isolated.TAKEN if v==isolated.FALL else isolated.FALL))
    for label,field,change in changes:
        values=isolated.unpack(frames[case]); values[field]=change(values[field])
        damaged=list(actual); damaged[case]=isolated.outcome(entry,blobs[case],isolated.pack(values))
        if judge(digests,expect,damaged,listed)[0]!="failed": raise ValueError("damaged result accepted: "+label)
        print(f"negative control: wrong {label} rejected",file=sys.stderr)
    raise SystemExit(1)


def run(args,meta,receipts,caps=None,machine=None):
    mode=args.mode; digitalis=mode in oracle.MODES
    began=time.monotonic()
    answers=args.reference/"answers"; answers.mkdir(exist_ok=True)
    native=json.loads((args.reference/"native.json").read_text())["rows"] if mode=="qemu" else {}
    planned={e["key"] for chunk in meta["chunks"] for e in chunk["entries"]}
    listed=read_listed(isolated.HERE/LISTED,planned)
    rows={}
    for chunk in meta["chunks"]:
        elf=(args.reference/chunk["elf"]).resolve()
        cmd=[str(elf)] if mode=="native" else ["qemu-aarch64","-cpu","max",str(elf)] if mode=="qemu" else [
            "bash",str(isolated.HERE/"run-guest.sh"),mode,str(args.root.resolve()),str(elf)]
        for entry in chunk["entries"]:
            key=entry["key"]
            if args.only and args.only!=key: continue
            flags=receipts[entry["word"]]
            warm=isolated.warm_state(entry,chunk["symbols"])
            name,wanted=tier(mode,flags,warm)
            digests,blobs=zip(*isolated.states(entry,chunk["symbols"]),strict=True)
            row=rows[key]={**entry,"case_count":len(blobs),"heavy_only":flags[0] and flags[2] and not flags[1],
                           "expected_tier":name,"status":"failed","inputs":digests}
            if mode=="two-gear" and flags[2] and name!="heavy": row["heavy_not_measured"]=True
            started=time.monotonic()
            try:
                results,notes,problems=measure(cmd,entry,mode in oracle.MODES[1:],wanted,blobs,warm)
                actual=[text for text,_ in results]; frames=[frame for _,frame in results]
                expect=[isolated.expected(entry,b,f) for b,f in zip(blobs,frames,strict=True)]
                row.update(notes,outcomes=actual,expected=expect)
                proof=answers/(key+".json")
                if digitalis:
                    reference=json.loads(proof.read_text()); row["source"]=reference["source"]
                    if entry["form"]!="dc-zva" and reference["outcomes"]!=expect:
                        raise check.ProbeError("the stored reference no longer gives the architectural answer")
                    known=listed.get((key,mode),{})
                    if args.negative=="wrong-value": negative_control(entry,blobs,frames,digests,expect,actual,known)
                    row["status"],new,gone=judge(digests,expect,actual,known)
                    row["wrong"]=[i for i,(e,a) in enumerate(zip(expect,actual,strict=True)) if e!=a]
                    if new or gone:
                        row["error"]="; ".join([f"input {i}: expected [{expect[i]}] got [{actual[i]}]" for i in new]+
                                               [f"input {i}: the listed error is gone" for i in gone])
                elif mode=="native" and entry["form"]=="cmpbr" and set(actual)=={isolated.line(isolated.UNDEFINED)}:
                    row.update(status="native-unsupported",source="native")
                elif actual!=expect:
                    raise check.ProbeError("reference disagrees with the architectural answer: "+"; ".join(
                        f"input {i}: [{e}] got [{a}]" for i,(e,a) in enumerate(zip(expect,actual,strict=True)) if e!=a))
                elif mode=="native": row.update(status="passed",source="native")
                else:
                    first=native.get(key,{}).get("status")
                    if first not in ("passed","native-unsupported"):
                        raise check.ProbeError("no usable native receipt")
                    row.update(status="passed",source="native+qemu" if first=="passed" else "qemu")
                    proof.write_text(json.dumps({"source":row["source"],"outcomes":actual}))
                if problems: raise check.ProbeError("; ".join(problems))
            except (check.ProbeError,OSError,ValueError) as exc:
                row["status"]="failed"; row["error"]="; ".join(filter(None,(row.get("error"),str(exc))))
            row["elapsed"]=round(time.monotonic()-started,3)
            if row["status"] in ("failed","unexpected-pass"):
                print(f"{key} {entry['form']} {mode}: {row['status']}: {row.get('error','')[:600]}",flush=True)
    if not rows: raise ValueError("no selected words")
    args.results.write_text(json.dumps({"mode":mode,"category":meta["category"],"seed":meta["seed"],
        "elapsed":time.monotonic()-began,"guest_caps":caps,"rows":rows,**({"machine":machine} if machine else {})},indent=2))
    if args.negative: raise ValueError("negative control produced no expected rejection")
    if any(r["status"] in ("failed","unexpected-pass") for r in rows.values()):
        print(f"reproduce: {sys.executable} tests/insn/check.py --reference {args.reference} --inventory {args.inventory} "
              f"--mode {mode} --root {args.root or '.'} --only <word> --results repro.json",file=sys.stderr)
        raise SystemExit(1)


def report(by_key,errors):
    """Compare the list with the shards again: a row whose word or mode did not run is an error."""
    listed=read_listed(isolated.HERE/LISTED)
    kinds={}; unmeasured=set()
    for (word,mode),cases in sorted(listed.items()):
        row=by_key.get(word,{}).get(mode,{})
        if row.get("status")!="known-failure" or set(row.get("wrong",()))!=set(cases):
            errors.append(f"listed isolated-word error without a matching result: {word}/{mode}")
        for _,_,actual in cases.values():
            kind=actual.split()[0].split("=")[0]
            kinds[kind]=kinds.get(kind,0)+1
    forms={}
    for key,modes in by_key.items():
        for mode,row in modes.items():
            if row.get("form") not in ("cmpbr","blr-xzr","dc-zva"): continue
            count=forms.setdefault((row["form"],mode),{})
            count[row["status"]]=count.get(row["status"],0)+1
            if row.get("heavy_not_measured"): unmeasured.add(key)
    lines=["","## Words that run alone (CMPBR, BLR XZR, DC ZVA)",
           "Listed wrong inputs by how the guest ended (word, mode and input each count): "+
           (", ".join(f"{k} {n}" for k,n in sorted(kinds.items())) or "none")+
           ". Not passes. Exact lines: tests/insn/"+LISTED+".",
           "CMPBR has one executing reference, QEMU 11.1.4; its answers are also checked against the architecture.",
           "","| Words | Mode | Result |","|---|---|---|"]
    lines += [f"| {form} | {mode} | "+", ".join(f"{k} {n}" for k,n in sorted(count.items()))+" |"
              for (form,mode),count in sorted(forms.items())]
    if unmeasured:
        lines += ["","Every call ends in a signal, so two-gear ran these in the lite tier and heavy is not measured: "+
                  ", ".join(f"`{w}`" for w in sorted(unmeasured))+"."]
    return lines
