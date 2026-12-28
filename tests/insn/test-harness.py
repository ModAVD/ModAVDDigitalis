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

# The vector severity descriptor is intentionally not an oracle. These tests
# concern accurate output semantics only, and the raw mismatch remains red.
from vector import severity_lanes, severity_consumers
for inst,op,expected in (
        ("fadd v3.4s, v4.4s, v5.4s","fadd",{"V3":[(0,4),(4,4),(8,4),(12,4)]}),
        ("fmax v3.2s, v4.2s, v5.2s","fmax",{"V3":[(0,4),(4,4)]}),
        ("fcvtn2 v3.8h, v4.4s","fcvtn2",{"V3":[(8,2),(10,2),(12,2),(14,2)]}),
        ("bfcvtn v3.4h, v4.4s","bfcvtn",{"V3":[(0,2,"bf16"),(2,2,"bf16"),(4,2,"bf16"),(6,2,"bf16")]}),
        ("fmaxv h3, v4.8h","fmaxv",{"V3":[(0,2)]}),
        ("fcmeq v3.4s, v4.4s, v5.4s","fcmeq",{}),
        ("fcvtzs v3.4s, v4.4s","fcvtzs",{}),
        ("sqdmull s3, h4, h5","sqdmull",{}),
        ("fmov v3.4s, #1.0","fmov",{}),
        (".inst 0x4ea0f400","fmax",{})):
    if severity_lanes({"asm":inst,"form":op})!=expected:
        raise ValueError(f"incorrect output lane semantics {inst}")

probe={"key":"4e20f400-chain","form":"fmax","asm":"fmax v0.4s, v2.4s, v3.4s",
       "chain":["eor v1.16b,v1.16b,v0.16b","addp v2.4s,v1.4s,v0.4s"]}
seed=bytes(oracle.RECORD)
reference=bytearray(seed); result=bytearray(seed)
for record,nan in ((reference,0x7fc00001),(result,0x7fc00002)):
    # Zero original V1, so EOR copies V0 and ADDP produces pairwise integer sums.
    v=nan.to_bytes(4,"little")*4
    pair=((2*nan)&0xffffffff).to_bytes(4,"little")*4
    for name,value in (("V0",v),("V1",v),("V2",pair)):
        offset=oracle.LAYOUT[name]
        record[offset:offset+16]=value
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT)!={"V1","V2"}:
    raise ValueError("exact consumer propagation was not identified")
result[oracle.LAYOUT["V2"]]^=1
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT)!={"V1"}:
    raise ValueError("arbitrary consumer corruption incorrectly downgraded")
result[oracle.LAYOUT["V1"]]^=1
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT):
    raise ValueError("incorrect EOR result incorrectly downgraded")
print("Vector severity follows actual output lanes and exact consumer propagation.")

# CI-only checks: severity metadata never changes the raw comparison. Prove a
# real high-half error, an integer NaN-looking mask, QC loss and FZ-only grouping.
import vector, severity, guest_caps
seed=bytearray(oracle.RECORD)
reference=bytearray(seed); result=bytearray(seed)
probe={"key":"0e20f400","word":"0e20f400","form":"fmax","asm":"fmax v0.2s, v1.2s, v2.2s"}
off=oracle.LAYOUT["V0"]
reference[off:off+4]=(0x7fc00001).to_bytes(4,"little")
result[off:off+4]=(0x7fc00002).to_bytes(4,"little")
if severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)["kind"]!="nan":
    raise ValueError("NaN lane representation misclassified")
result[off+12]=1
if severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)["kind"]!="value":
    raise ValueError("non-result high-half corruption classified as NaN")
result[off+12]=0
if severity.classify(vector,{**probe,"form":"fcmeq","asm":"fcmeq v0.2s,v1.2s,v2.2s"},seed,reference,result,oracle.LAYOUT)["kind"]!="value":
    raise ValueError("NaN-looking integer mask classified as floating result")
result[:]=reference
reference[oracle.LAYOUT["FPSR"]+3]=8
seed[oracle.LAYOUT["FPCR"]+3]=1
row=severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)
if row["kind"]!="flags" or not row["qc_lost"] or severity.fpcr_group(row["fpcr"])!="FZ":
    raise ValueError("QC/FZ classification incorrect")
fixed=vector.seeds(probe,54017,0x600000,False,{},oracle.LAYOUT)
other=vector.seeds(probe,12345,0x600000,False,{},oracle.LAYOUT)
weekly=vector.seeds(probe,12345,0x600000,True,{},oracle.LAYOUT)
if (other[:len(fixed)]!=fixed or weekly[:len(fixed)]!=fixed or
        len(other)-len(fixed)!=vector.tail_inputs(12345,False) or
        len(weekly)-len(fixed)!=vector.tail_inputs(12345,True)):
    raise ValueError("reviewed fixed vector inputs change when seed/weekly changes")
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"caps.o",Path(__file__).with_name("guest-caps.S")],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"caps",path/"caps.o"],check=True)
    receipt=guest_caps.parse(subprocess.check_output(["qemu-aarch64","-cpu","max",path/"caps"]))
    if guest_caps.claim(receipt,probe)["auxv"]!="yes":
        raise ValueError("guest capability probe missed QEMU's ARM64 ASIMD")
print("Strict vector severity, fixed seed retention and guest capability wire validated.")
