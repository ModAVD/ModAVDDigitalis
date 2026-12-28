# SPDX-License-Identifier: Apache-2.0
"""Fast independent QEMU test of the probe protocol before the expensive component build."""
import subprocess
from pathlib import Path
import tempfile
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check
import oracle

with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    entries=[("0b020020","0b020020",False),("910043ff","910043ff",False)]
    (path/"p.S").write_text(oracle.source(entries))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    symbols=subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True)
    stack=int(next(line.split()[0] for line in symbols.splitlines() if line.endswith(" safe_stack")),16)
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        for index,(word,_,_) in enumerate(entries):
            samples=oracle.seeds(word,54017,stack)[:3]
            expected=[]
            for sample in samples:
                result=bytearray(sample)
                if index==0:
                    x=oracle.LAYOUT["X1"]; y=oracle.LAYOUT["X2"]
                    val=(int.from_bytes(sample[x:x+8],"little")+int.from_bytes(sample[y:y+8],"little"))&0xffffffff
                    off=oracle.LAYOUT["X0"]
                else:
                    off=oracle.LAYOUT["SP"]
                    val=(int.from_bytes(sample[off:off+8],"little")+16)&oracle.MASK
                result[off:off+8]=val.to_bytes(8,"little")
                expected.append(bytes(result))
            if worker.ask(index,samples)!=b"".join(expected):
                raise ValueError(f"batched harness incorrect at {word}")
            if worker.ask(index,[samples[0]],16)!=b"W":
                raise ValueError(f"batched warm acknowledgement wrong at {word}")
            if worker.ask(index,samples)!=b"".join(expected):
                raise ValueError(f"worker did not restore full input state at {word}")
    finally:
        worker.stop()
    print("Batched probe, SP-independent capture, warm and repeated measurement validated.")

# Exact known failures must not become a whole-word or whole-mode waiver.
# This check uses ordinary synthetic integer bytes only.
import hashlib
blob=bytes(oracle.RECORD); expected=bytes(oracle.RECORD); actual=bytearray(expected);actual[0]=1
row={"key":"01020304","mode":oracle.MODES[0],"case":0,"input":hashlib.sha256(blob).hexdigest(),
     "diffs":[{"field":"X0","actual":"0100000000000000","expected":"0000000000000000"}]}
entry={"key":row["key"],"word":row["key"],"asm":"synthetic"}
assert oracle.LAYOUT["X0"]==0
packed={**row,"modes":list(oracle.MODES)};del packed["mode"]
records=check.expand_modes(packed);known={(r["key"],r["mode"],r["case"]):r for r in records}
for mode in oracle.MODES:
    assert check.mismatch(expected,bytes(actual),[blob],entry,mode,0,known)==([],{(row["key"],mode,0)})
    changed=bytearray(actual);changed[0]=2
    assert check.mismatch(expected,bytes(changed),[blob],entry,mode,0,known)[0]
    assert check.mismatch(expected,bytes(actual),[b"\x01"+blob[1:]],entry,mode,0,known)[0]
    assert check.mismatch(expected,expected,[blob],entry,mode,0,known)==([],set())  # XPASS gate consumes unseen keys
for bad in ([],["all"],[oracle.MODES[0],oracle.MODES[0]]):
    try: check.expand_modes({**packed,"modes":bad})
    except ValueError: pass
    else: raise AssertionError("a wildcard or ambiguous known mode was accepted")


# A recorded signal-class/si_code divergence accepts only the entire exact
# observed frame. A restored native outcome is XPASS, not silent success.
e=check.fixed_frame(4,1);a=check.fixed_frame(4,-6);rec={"expected_frame":e,"actual_frame":a}
assert check.judge_frame(a,e,rec)=="known-failure"
assert check.judge_frame(e,e,rec)=="unexpected-pass"
assert check.judge_frame(a.replace("pc=1","pc=0"),e,rec)=="failed"
assert check.judge_frame(a,check.fixed_frame(5,1),rec)=="failed"
assert check.judge_frame(a,e,None)=="failed"

# feature advertisement diagnosis is independent of whether the rest of the
# signal ABI is correct. Neither a wrong site nor SIGTRAP means unsupported.
import traps
for signo,offset,hw,expected in ((4,0,1,True),(4,4,1,False),(5,0,1,False),(4,0,0,False)):
    probe={"form":"sme-ref-sme2","status":"failed","last_signal":{"signo":signo,"pc_offset":offset,"si_code":-6}}
    traps.observed_optional(probe,f"hwcap={hw} cpuinfo=-1 runs=0 illegal=1 code=-6")
    assert bool(probe.get("advertised_missing"))==expected and probe["status"]=="failed"


# A failed or malformed mapping must not erase the next mapping's receipt.
# Synthetic line transport only; the true publication check stays in the ELF.
import json
import supplement
fake_cache = """
import sys
case=int(sys.argv[1])
if case==0:
    print('invalid HOT receipt',flush=True)
else:
    print(f'HOT {case} 1000 1000 {2 if case==1 else 1} 1',flush=True)
    if sys.stdin.buffer.read(1)!=b'g': sys.exit(3)
    want='44222703' if case==1 else '00002703'
    got='33441122' if case==1 else want
    print(f'RESULT {case} {want} {got} 00007365',flush=True)
"""
rc, detail=supplement.cache_run([sys.executable,"-c",fake_cache],"native")
samples=json.loads(detail)
assert rc==1 and samples["0"]["ok"] is False and "bad cache warm event" in samples["0"]["error"]
assert samples["1"]["ok"] is False and samples["1"]["actual"]!=samples["1"]["expected"]
assert samples["2"]["ok"] is True and samples["2"]["neighbor"]=="00007365"

# Two valid adjacent blocks cover a returning SVC chain; a hole, stale
# covering record or uninstalled second translation cannot satisfy it.
w=check.Worker.__new__(check.Worker)
spans={16:[("lite","first",20,True)],20:[("lite_range","second",32,True)]}
w.regions=lambda pc:spans.get(pc,[])
assert w.require_span(16,32,("lite","lite_range"),timeout=0)=="first | second"
for end in ([],[("lite","uninstalled",32,False)],[("lite","complete-before",32,True),("lite","short-now",24,True)]):
    spans[20]=end
    try: w.require_span(16,32,("lite","lite_range"),timeout=0)
    except check.ProbeError:pass
    else: raise AssertionError("an unsupported tier span was accepted")

# The host tracer and ISA checks belong to the same cheap CI protocol gate.
subprocess.run([sys.executable, "-I", "-B", str(oracle.HERE/"test-fp-protocol.py")], check=True)
