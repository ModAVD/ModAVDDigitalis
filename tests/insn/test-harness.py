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

# The host tracer and ISA checks belong to the same cheap CI protocol gate.
subprocess.run([sys.executable, "-I", "-B", str(oracle.HERE/"test-fp-protocol.py")], check=True)

# Exercise sparse section layout, real destinations and unchanged state before
# the costly build. Same bytes, same guest PCs, same invariants as the matrix.
import branch
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    words=("10000001","9000001e","14000001","16000000","95ffffff","54000040",
           "b5ffffe3","b707ffe3","17ffffff","d61f0000","d63f03c0","d65f0020","d63f093f","d73f092a","d65f0bff","d63f0fdf")
    entries=[(w,w,False) for w in words]
    entries += [(f"{w:08x}-{name}",f"{w:08x}",{"flow":name}) for name,w in branch.branchflows.WORDS.items() if name not in branch.branchflows.PENDING_FLOWS]
    entries.append(("54000100-flags","54000100",{"producer":0xab020020}))
    heavy_only={"17ffffff"}
    fixture=branch.Fixture(entries,heavy_only)
    (path/"b.S").write_text(oracle.source(entries,heavy_only,fixture=fixture))
    (path/"b.ld").write_text(fixture.linker())
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"b.o",path/"b.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-z","max-page-size=65536","-T",path/"b.ld",
                    "-o",path/"branch",path/"b.o"],check=True)
    symbols={}
    for line in subprocess.check_output(["aarch64-linux-gnu-nm",path/"branch"],text=True).splitlines():
        bits=line.split()
        if len(bits)==3: symbols[bits[2]]=int(bits[0],16)
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"branch")])
    worker.auth_indices={i for i,(_,w,_) in enumerate(entries) if branch.branch_auth.kind(int(w,16))}
    try:
        for i,(key,w,chain) in enumerate(entries):
            e={"key":key,"word":w,"chain":chain,"index":i,"pc":symbols[f"probe_{i}"]}
            inputs=branch.seeds(e,54017,symbols["safe_stack"],False,symbols,oracle.LAYOUT)
            values=worker.ask(i,inputs)
            branch.check_reference(e,inputs,values,oracle.LAYOUT,symbols)
            # A corrupted sentinel must fail even when the remaining bytes,
            # including the architectural result, exactly match.
            changed=bytearray(values);changed[oracle.LAYOUT["padding"]]^=1
            try: branch.check_reference(e,inputs,changed,oracle.LAYOUT,symbols)
            except ValueError as exc:
                if "padding" not in str(exc):raise
            else: raise ValueError(f"{w}: corrupt landing marker was accepted")
    finally: worker.stop()
    print("Sparse branch layout, maximum displacements, BLR X30 and sentinel negative control validated.")

# The only way a taken raw zero displacement reaches a result is the fixture's
# POSIX timer observing that exact PC. A fall-through has another marker.
import branch_zero
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    words=("14000000","94000000","54000000","34000000","35000000","37000010")
    entries=[(w,w,False) for w in words]
    fixture=branch.Fixture(entries,set())
    (path/"z.S").write_text(oracle.source(entries,fixture=fixture))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"z.o",path/"z.S"],check=True)
    subprocess.run(branch_zero.link("aarch64-linux-gnu-gcc",path/"z.o",path/"zero",entries,
                                    oracle.LAYOUT,oracle.HERE/"branch-zero.c"),check=True)
    syms={f[2]:int(f[0],16) for line in subprocess.check_output(
        ["aarch64-linux-gnu-nm",path/"zero"],text=True).splitlines()
        if len(f:=line.split())==3}
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"zero")])
    try:
        for index,w in enumerate(words):
            e={"key":w,"word":w,"chain":False,"index":index,"pc":syms[f"probe_{index}"]}
            inputs=branch.seeds(e,54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
            values=worker.ask(index,inputs)
            branch.check_reference(e,inputs,values,oracle.LAYOUT,syms)
            if worker.ask(index,[inputs[0]],16)!=b"W":raise ValueError("self-loop warm failed")
    finally: worker.stop()
    print("Bounded exact-PC self-loops and independent fall-through capture validated.")
