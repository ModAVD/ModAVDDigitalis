# SPDX-License-Identifier: Apache-2.0
"""Quick gate for isolated.py and isolated_run.py: lists, clock, fixture and model on QEMU.

The optional argument is the pinned QEMU 11.1.4. Without it the CMPBR words are
skipped here (the baseline emulator lacks them); the reference job still runs them.
"""
import argparse
import os
from pathlib import Path
import sys
import tempfile
import time
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check, isolated, isolated_run, oracle

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("qemu", nargs="?")
args = parser.parse_args()


def rejects(action,text=""):
    try: action()
    except (ValueError,check.ProbeError) as exc:
        if text not in str(exc): raise
    else: raise AssertionError("accepted: "+text)


# The lists. One reviewed error at input 1 of two inputs.
digests,expect=["a"*16,"b"*16],["taken state=same","fall state=same"]
listed={1:("b"*16,"fall state=same","sig=11 code=2 pc=pc+0x10 addr=pc+0x10 state=same")}
wrong=listed[1][2]
verdict=lambda actual,known=listed,ids=digests: isolated_run.judge(ids,expect,actual,known)[0]
assert verdict(expect,{})=="passed"
assert verdict([expect[0],wrong])=="known-failure"
assert verdict(expect)=="unexpected-pass"
assert verdict([expect[0],wrong],{})=="failed"
assert verdict(["fall state=same",wrong])=="failed"
for changed in (wrong.replace("code=2","code=1"),wrong.replace("pc=pc+0x10","pc=pc+0x14"),
                wrong.replace("state=same","X5=0x1"),"taken state=same","timeout=spinning","timeout=blocked","exit=139"):
    assert verdict([expect[0],changed])=="failed"
assert verdict([expect[0],wrong],ids=["a"*16,"c"*16])=="failed"
hang={1:("b"*16,"fall state=same","timeout=spinning")}
assert verdict([expect[0],"timeout=spinning"],hang)=="known-failure"
for other in ("timeout=blocked","loop pc=pc+0x0 state=same",wrong,"exit=139"):
    assert verdict([expect[0],other],hang)=="failed"

with tempfile.TemporaryDirectory() as tmp:
    table=Path(tmp)/"list.tsv"
    good="\t".join(("f51238bf","two-gear","1","b"*16,"fall state=same",wrong,"52250794665"))
    def load(*lines):
        table.write_text("\n".join(lines)+"\n")
        return isolated_run.read_listed(table,{"f51238bf"})
    assert load("# note",good)=={("f51238bf","two-gear"):{1:tuple(good.split("\t")[3:6])}}
    assert set(load(good.replace("two-gear","all")))=={("f51238bf",m) for m in oracle.MODES}
    rejects(lambda:load(good,good),"duplicate")
    rejects(lambda:load(good,good.replace("two-gear","all")),"duplicate")
    rejects(lambda:load(good.replace("f51238bf","f5c8babf")),"not scheduled")
    for a,b in (("two-gear","any"),("two-gear","two-gear,two-gear"),(wrong,"fall state=same"),("52250794665","-"),("b"*16,"b")):
        rejects(lambda:load(good.replace(a,b)),"malformed")
isolated_run.read_listed(isolated.HERE/isolated_run.LISTED)
for dczid,size in ((0x10,64),(4,64),(5,128)):  # prohibited, and two permitted sizes
    assert (isolated.expected({"word":"d50b7420"},isolated.pack({}),isolated.pack({"dczid":dczid}))==
            f"fall state=same dczid={dczid:#x} zeroed=4096+{size} dirtied=0")

item={"table":"known-state-values.tsv","count":1,"reason":"synthetic"}
state=lambda changes: "\t".join(("ba058749","all","0","c"*64,changes,"52250794665"))
two="X9=0000000000000000>0100000000000000;NZCV=0000000000000000>0000004000000000"
records=check.state_value_records(item,[state(two)])
assert len(records)==3 and [d["field"] for d in records[0]["diffs"]]==["X9","NZCV"]
rejects(lambda:check.state_value_records({**item,"count":2},[state(two)]),"incomplete")
rejects(lambda:check.state_value_records(item,[state(";".join(reversed(two.split(";"))))]),"malformed")
rejects(lambda:check.state_value_records(item,[state("X9=00>00")]),"malformed")
rejects(lambda:check.state_value_records(item,[state("X9=00>01")]),"malformed")


# The clock, on small stand-in processes. A hang needs its own CPU time.
class Short(isolated_run.Probe): HARD=6.0


def stand_in(body,kind=Short):
    probe=kind([sys.executable,"-c","import os,sys,time\nw=sys.stdout.buffer\nw.write(b'S');w.flush()\n"+body])
    try: return probe.sample(0,bytes(isolated.RECORD.size),0x400000)
    except isolated_run.Ended as end: return str(end)
    finally:
        probe.end()
        try: os.kill(probe.proc.pid,0)
        except ProcessLookupError: pass
        else: raise AssertionError("the process is still there")
result=f"w.write(b'r'*{isolated.RECORD.size});w.flush()\n"
full=b"r"*isolated.RECORD.size
began=time.monotonic()
assert stand_in("while True: pass")=="timeout=spinning" and time.monotonic()-began<30
assert stand_in("time.sleep(60)")=="timeout=blocked"
assert stand_in("time.sleep(3)\n"+result)==full  # slow, but it did answer
assert stand_in("sys.stderr.write('n'*2000000);sys.stderr.flush()\n"+result)==full
assert stand_in("os._exit(139)")=="exit=139"
assert stand_in("sys.stderr.write('Guest signal 11 (fault_addr=(nil), pc=0x400010) has no guest handler');"
                "sys.stderr.flush();os._exit(139)")=="exit=139 unhandled=11 pc=pc+0x10 addr=0x0"
rejects(lambda:stand_in("os._exit(90)"),"fixture itself failed")
rejects(lambda:stand_in("w.write(b'r');w.flush();time.sleep(60)"),"partial")
print("Exact lists, CPU-bound hang clock and process cleanup validated.")


# The real fixture. Words outside the model have a hand-written line. QEMU first
# reserves the whole image range of a static program with PROT_NONE (load_elf_image),
# so a jump into a gap between two sites is SEGV_ACCERR there, at any gap width.
# Beyond the end of the image nothing is mapped and it is SEGV_MAPERR.
fixed={"14000000":"loop pc=pc+0x0 state=same",                                   # B to itself
       "14040000":"sig=11 code=2 pc=pc+0x100000 addr=pc+0x100000 state=same",    # B into the gap
       "15c00000":"sig=11 code=1 pc=0x57420800 addr=0x57420800 state=same",      # B beyond the image
       "14000010":"sig=5 code=1 pc=pc+0x40 addr=pc+0x40 state=same",             # B to the BRK filler
       "92800005":"fall X5=0xffffffffffffffff"}                                  # MOV X5,#-1
words=[*fixed,"d63f03e0","d50b7420"]
pinned=args.qemu is not None
qemu=args.qemu if pinned else "qemu-aarch64"
if pinned:
    distances=(1,-1,2,255,-256,7,-8,0)
    count=0
    for cc in (0,1,2,3,6,7):
        for base in (0x74000000,0xf4000000,0x74008000,0x7400c000):
            for rm,rt in ((2,3),(31,3),(3,31),(4,4)):
                words.append(f"{base|cc<<21|rm<<16|(distances[count%8]&511)<<5|rt:08x}"); count+=1
        for base in (0x75000000,0xf5000000):
            for imm,rt in ((0,3),(1,3),(31,31),(63,3)):
                words.append(f"{base|cc<<21|imm<<15|(distances[count%8]&511)<<5|rt:08x}"); count+=1
seen_ends=set()
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp)
    for lo in range(0,len(words),isolated.CHUNK):
        chunk=isolated.link(folder,f"probe-{lo//isolated.CHUNK:03d}",
                            [(w,w,False) for w in words[lo:lo+isolated.CHUNK]],prefix="aarch64-linux-gnu-")
        cmd=[qemu,"-cpu","max",str(folder/chunk["elf"])]
        for entry in chunk["entries"]:
            digests,blobs=zip(*isolated.states(entry,chunk["symbols"]),strict=True)
            results,_,problems=isolated_run.measure(cmd,entry,False,(),blobs,None)
            if problems: raise ValueError(problems)
            for blob,(text,frame) in zip(blobs,results,strict=True):
                want=fixed.get(entry["word"]) or isolated.expected(entry,blob,frame)
                if text!=want: raise ValueError(f"{entry['word']} {entry['asm']}: expected [{want}] got [{text}]")
                seen_ends.add((entry["form"],text.split()[0]))
        if not lo:
            by_word={e["word"]:e for e in chunk["entries"]}
            for word,answer in (("92800005",None),("14040000","warm-up call ended in a signal")):
                entry=by_word[word]; probe=isolated_run.Probe(cmd)
                try:
                    warm=lambda: probe.warm(entry["index"],isolated.states(entry,chunk["symbols"])[0][1],16)
                    if answer: rejects(warm,answer)
                    else: warm()
                finally: probe.end()
need={("fixture","loop"),("fixture","sig=11"),("fixture","sig=5"),("fixture","fall"),("blr-xzr","sig=11"),("dc-zva","fall")}
if pinned: need |= {("cmpbr","fall"),("cmpbr","taken"),("cmpbr","loop")}
if not need<=seen_ends: raise ValueError(f"outcomes not exercised: {sorted(need-seen_ends)}")
print(f"{len(words)} isolated words agree with the model on {'the pinned' if pinned else 'the baseline'} QEMU"
      +("." if pinned else "; CMPBR was skipped, no pinned QEMU."))
