# SPDX-License-Identifier: Apache-2.0
"""Independent CI sanity checks for FP role addressing, sticky state and real result capture."""
import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check, fp, fp_observer, oracle

argparse.ArgumentParser(description=__doc__).parse_args()

def val(blob, name, size=None, lane=0):
    off, width = oracle.LAYOUT.offset[name]
    size = size or width
    off += lane * size
    return int.from_bytes(blob[off:off+size], "little")

word = "1e224820"  # fmax s0,s1,s2
entry = {"key":word, "word":word, "index":0, "pc":0x401000, "hot_pc":0x401000}
def sample(word):
    return fp.seeds({"word":word}, 54017, 0x600000, False, {}, oracle.LAYOUT)

generated, corpus = fp.inventory({})
assert not corpus and {f.category for f in generated.values()} == set(fp.CATEGORIES)
assert "5ea0e820" in generated  # scalar FCMLT #0.0: opcode bit 16 must remain clear
blobs = sample(word)
assert {val(b,"FPCR") for b in blobs} == {
    (r << 22) | (z << 24) | (d << 25) | (h << 19)
    for r in range(4) for z in range(2) for d in range(2) for h in range(2)}
assert {1 << s for s in (0,1,2,3,4,7,27)} <= {val(b,"FPSR") for b in blobs}
assert set((a,c) for a in fp.fp_edges(32) for c in fp.fp_edges(32)) <= {
    (val(b,"V1",4), val(b,"V2",4)) for b in blobs}
assert {val(b,"V1",8,1) for b in sample("9eae0020")} >= set(fp.fp_edges(64))
assert {val(b,"V2",2,7) for b in sample("5f325820")} >= set(fp.fp_edges(16))
# FMADD: the third actual source Ra is varied independently of Rn.
assert {(a,c) for a in fp.fp_edges(32) for c in fp.fp_edges(32)} <= {
    (val(b,"V1",4), val(b,"V3",4)) for b in sample("1f020c20")}

# Disabled instrumentation / a generated-but-not-entered map must fail.
class NoObservedEntry:
    def ask(self, index, inputs):
        return inputs[0]
box = fp_observer.Mailbox({"entries":[entry]})
try:
    try:
        box.measure(NoObservedEntry(), entry, blobs[:1], "two-gear", True, True, True)
    except OSError as exc:
        assert "missing FP path" in str(exc)
    else:
        raise AssertionError("an unobserved FP input was counted as an execution")
finally:
    box.close()

# Capture actual register/flag results independently on QEMU before the slow build.
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    (path/"p.S").write_text(oracle.source([(word,word,False),("cmp","1e222020",False)]))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"], check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"], check=True)
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        b=bytearray(blobs[0])
        b[oracle.LAYOUT["V1"]:oracle.LAYOUT["V1"]+4]=struct.pack("<I",0x3f800000)
        b[oracle.LAYOUT["V2"]:oracle.LAYOUT["V2"]+4]=struct.pack("<I",0x40000000)
        answer=worker.ask(0,[b])
        assert val(answer,"V0") == 0x40000000
        assert val(worker.ask(1,[b]),"NZCV") == 0x80000000
        b[oracle.LAYOUT["V1"]:oracle.LAYOUT["V1"]+4]=struct.pack("<I",0x7f800123)
        answer=worker.ask(0,[b])
        assert val(answer,"V0") == 0x7fc00123 and val(answer,"FPSR") & 1
    finally:
        worker.stop()
print("Scalar FP capture, all FPCR modes, boundary pairs, indexed lanes, sticky IOC and absent-path negative control passed.")

# A checked-in baseline is a literal set of observations, not an instruction
# allowlist or a saved exit status. Check precision and XPASS without Digitalis.
from observed_failures import Registry
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp)
    base=Registry("fp-arithmetic","two-gear",folder)
    sample={"key":"1e224820","mode":"two-gear","case":1,"input":"ef"*32,
            "diffs":[{"field":"FPSR","expected":"8000000000000000","actual":"0000000000000000"}]}
    assert base.observe(sample["key"],[sample],"Hh")=="failed"
    base.write(folder/base.basename)
    reviewed=Registry("fp-arithmetic","two-gear",folder)
    assert reviewed.observe(sample["key"],[sample],"Hh")=="known-failure"
    assert reviewed.observe(sample["key"],[sample],"HH")=="failed"  # not the reviewed tier
    assert reviewed.observe(sample["key"],[dict(sample,input="aa"*32)],"Hh")=="failed"
    assert reviewed.observe(sample["key"],[dict(sample,diffs=[dict(sample["diffs"][0],actual="01")])],"Hh")=="failed"
    assert reviewed.observe(sample["key"],[],"Hh")=="unexpected-pass"
    assert reviewed.reviewed_fields(sample["key"])=={"FPSR"}
    assert reviewed.reviewed_fields("1e222820")==set()
    fresh=dict(sample,case=0)
    assert reviewed.first_new(sample["key"],[sample],"Hh") is None
    assert reviewed.first_new(sample["key"],[sample,fresh],"Hh") is fresh  # not the reviewed neighbor

# Only the seed-dependent tail may differ between a PR run and a weekly run.
sweep={"key":"1e224820","word":"1e224820","chain":False}
fixed=fp.seeds(sweep,54017,0x500000,False,{},oracle.LAYOUT)
for weekly,seed in ((False,54017),(False,7),(True,7)):
    one=fp.seeds(sweep,seed,0x500000,weekly,{},oracle.LAYOUT)
    assert len(one)-fp.tail_inputs(seed,weekly)==len(fixed) and one[:len(fixed)]==fixed


# Both cold value reads and warm-byte reads must recognize the guest's own SIGILL
# (not a parent timeout or a host log). Validate exact fault PC independently on QEMU.
import sigill_protocol
listed={("1ee60020","interpret-only"):"native+qemu"}
judge=lambda key,mode,source: sigill_protocol.verdict(listed,key,mode,source)
assert judge("1ee60020","interpret-only","native+qemu")=="undefined-confirmed"
assert judge("1ee60020","two-gear","native+qemu")=="failed"  # another mode is another result
assert judge("1ee60020","interpret-only","qemu")=="failed"  # not the reviewed reference
assert judge("1e222820","two-gear","native+qemu")=="failed"  # a supported FADD must not turn into SIGILL
assert judge("00000000","two-gear","native+qemu-undefined")=="undefined-confirmed"  # all three agree
assert len(sigill_protocol.read_known(oracle.HERE/"known-sigill.txt"))>0
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    (path/"ill.S").write_text(oracle.source([("ill","00000000",False)],signal_receipt=True))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"ill.o",path/"ill.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"ill",path/"ill.o"],check=True)
    symbols=subprocess.check_output(["aarch64-linux-gnu-nm",path/"ill"],text=True)
    pc=int(next(l.split()[0] for l in symbols.splitlines() if l.endswith(" probe_0")),16)
    stack=int(next(l.split()[0] for l in symbols.splitlines() if l.endswith(" safe_stack")),16)
    for warm in (0,16):
        w=check.Worker(["qemu-aarch64","-cpu","max",str(path/"ill")])
        try:
            w.ask(0,[fp.seeds(entry,54017,stack,False,{},oracle.LAYOUT)[0]],warm)
        except sigill_protocol.GuestFault as exc:
            assert exc.number==4 and exc.address==pc
        else:
            raise AssertionError("an invalid probe did not report its own guest signal")
        finally:
            assert w.stop()==sigill_protocol.EXIT


# Exercise output type, lane provenance and independent guest HWCAP parsing.
import severity, guest_caps
w=bytes.fromhex
assert severity.lane_kind(w("017e"),w("027e"),[(0,2)])=="nan"
assert severity.lane_kind(w("017e"),w("027e"),[])=="value"
assert severity.lane_kind(w("017e0000"),w("027e0080"),[(0,2)])=="value"
assert severity.lane_kind(w("c17f"),w("c27f"),[(0,2,"bf16")])=="nan"
def scalar(asm): return fp.severity_lanes({"asm":asm})
assert scalar("fmov h0, w1")==scalar("fcmeq s3, s0, s2")==scalar("fcvtzs s0, s1")=={}
assert scalar("fcmp s1, s2")==scalar("fcmpe d1, d2")==scalar("fccmp h1, h2, #0, eq")=={}
assert scalar("fmaxnm h0, h1, h2")=={"V0":[(0,2)]}
assert scalar("bfcvt h0, s1")=={"V0":[(0,2,"bf16")]}
chain={"key":"probe-consumer","asm":"fmax s0,s1,s2","chain":["eor v24.16b,v0.16b,v25.16b"]}
def write(block,name,x):
    off,n=oracle.LAYOUT.offset[name]
    block[off:off+n]=x.to_bytes(n,"little")
b=bytearray(oracle.RECORD); e=b.copy(); a=b.copy()
for r,raw in ((e,0x7fc00001),(a,0x7fc00002)):
    write(r,"V0",raw); write(r,"V24",raw)
cl=lambda:severity.classify(fp,chain,b,e,a,oracle.LAYOUT)
assert cl()["kind"]=="nan" and cl()["derived"]==["V24"]
assert severity.bucket(cl())=="nan"
write(e,"FPSR",1)
assert cl()["kind"]=="nan" and severity.bucket(cl())=="nan_flags"
write(e,"FPSR",0)
write(a,"V24",7)
assert cl()["kind"]=="value"
caps=guest_caps.parse(guest_caps.HEAD.pack(b"INSNCAP1",3,1|(1<<9),0,0,0)+b"flags: sse2\n")
assert caps["features"] is None
claim=guest_caps.claim(caps,{"word":"9ef5002d","asm":".inst 0x9ef5002d"})
assert claim["auxv"]=="no" and claim["cpuinfo"]=="unknown"
for enc,vname,vbits,x in (("1e624020","V1",64,0x47f0000000000000),
                          ("1e27c020","V1",32,0xbfc00000)):
    data=fp.seeds({"word":enc},54017,0x600000,False,{},oracle.LAYOUT)
    modes={val(b,"FPCR") for b in data if val(b,vname,vbits//8)==x}
    if enc=="1e624020": assert 0 in modes
    else: assert {r<<22 for r in range(4)}<=modes

# A mixed sign/quiet-bit NaN discrepancy is not advertised as payload-only.
for buf,nan in ((e,0x7f800001),(a,0xffc00001)):
    write(buf,"V0",nan); write(buf,"V24",nan)
assert cl()["kind"]=="nan" and cl()["nan_quiet"] and cl()["nan_sign"]
# A registered kind of default-FPCR error stays known on random inputs; any other does not.
def record(name,value):
    r=bytearray(oracle.RECORD); write(r,name,value); return r
def observe(owner,probe,*pairs):
    """pairs: expected and actual value of register D, optionally the FPCR."""
    report=severity.Report(owner,probe,"two-gear","H"*len(pairs),54017,oracle.LAYOUT)
    name="V"+str(int(probe["word"],16)&31)
    for i,(want,got,*fpcr) in enumerate(pairs):
        blob=record("FPCR",fpcr[0] if fpcr else 0); want,got=record(name,want),record(name,got)
        report.add(i,bytes(blob),want,got,{"case":i,"diffs":[{"field":name,
            "expected":severity.field(want,oracle.LAYOUT,name).hex(),"actual":severity.field(got,oracle.LAYOUT,name).hex()}]})
    return report
def verdict(owner,probe,*pairs):
    """Every pair but the last is a fixed input: is the last red, and is it counted?"""
    red,counted=observe(owner,probe,*pairs).new_default_errors(len(pairs)-1)
    return len(red),len(counted)
fmov={"key":"probe","word":"1ee70020","asm":"fmov h0, w1"}  # upper bytes left over
assert verdict(fp,fmov,(0x7e01,0xaa557e01),(0x1234,0x77001234))==(0,0)
assert verdict(fp,fmov,(0x7e01,0xaa557e01),(0x1234,0x77001235))==(1,0)  # a moved byte is wrong
assert verdict(fp,fmov,(0x1234,0x77001234))==(1,0)
assert verdict(fp,fmov,(0x7e01,0xaa557e01,1<<24),(0x1234,0x77001234))==(1,0)  # only known with FZ
assert verdict(fp,fmov,(0x1234,0x77001234,1<<24))==(0,0)
fmaxnm={"key":"probe","word":"1ee16800","asm":"fmaxnm h0, h0, h1"}  # drops a signalling NaN
assert verdict(fp,fmaxnm,(0x7e01,0x7bff),(0x7e02,0x3c00))==(0,0)
assert verdict(fp,fmaxnm,(0x7e01,0x7bff),(0x4000,0x3c00))==(1,0)  # wrong maximum
fadd={"key":"probe","word":"1e222820","asm":"fadd s0, s1, s2"}
assert verdict(fp,fadd,(0x3f800000,0x3f800001),(0x40000000,0x40000003))==(0,0)
assert verdict(fp,fadd,(0x3f800000,0x3f800001),(0x40000000,0xc0000000))==(1,0)  # wrong sign
# Vector: the same error in another lane is known, another kind or register byte is not.
import vector
frecpe={"key":"probe","word":"0ef9d839","asm":"frecpe v25.4h, v1.4h","form":"frecpe"}
lane=lambda i,v:v<<(16*i)
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00)),(lane(3,0x37fc),lane(3,0x3800)))==(0,0)
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00)),(lane(3,0x7e00),lane(3,0x3800)))==(1,0)
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00)),(lane(1,0x37fc),lane(1,0xb7fc)))==(1,0)
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00)),(0,1<<64))==(1,0)  # cleared half
# Another NaN payload beside a known error is not a new numerical error.
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00)),
               (lane(1,0x7e00)|lane(2,0x37fc),lane(1,0x7e01)|lane(2,0x3800)))==(0,0)
# Scalar and vector share the strict default-only gate: an error at another FPCR does not excuse a new default error.
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00),1<<22),(lane(3,0x37fc),lane(3,0x3800)))==(1,0)
assert verdict(vector,frecpe,(lane(0,0x3bfc),lane(0,0x3c00),1<<22),(lane(3,0x7e00),lane(3,0x3800)))==(1,0)
# FP16 storage conversion does not imply support for FP16 arithmetic.
assert guest_caps.required({"word":"1e23c020","asm":"fcvt h0, s1"})==["fp"]
# The old hash is independently reconstructed from unchanged historical case IDs.
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp)
    base={"key":"fp","mode":"two-gear","case":0,"input":"00"*32,
          "diffs":[{"field":"FPSR","expected":"01","actual":"00"}]}
    fresh=dict(base,case=1,input="11"*32)
    reg=Registry("fp-arithmetic","two-gear",folder)
    reg.observe("fp",[base],"H")
    prev=reg.rows["fp"][0]
    reg.observe("fp",[base,fresh],"Hh")
    curr=reg.rows["fp"][0]
    reg.transition["fp"]=({1},prev,curr)
    reg.confirm_transition("fp",[base,fresh],1)
    reg.transition["fp"]=({1},"f"*64,curr)
    try: reg.confirm_transition("fp",[base,fresh],1)
    except ValueError as exc: assert "fingerprint" in str(exc)
    else: raise AssertionError("archived pre-existing inputs changed undetected")

# The additional FCVT narrowing inputs appear after the #41 fixed prefix
# and before any random tail; both signs are present under each rounding.
for enc,bits,magnitude in (("1e624020",64,0x3ff0000000000001),
                           ("1e63c020",64,0x3ff0000020000000),
                           ("1e23c020",32,0x3f800001)):
    probe={"key":enc,"word":enc}
    fixed=fp.seeds(probe,54017,0x600000,False,{},oracle.LAYOUT)
    boundary=probe["narrow_fixed_start"]
    assert probe["added_fixed_start"]<=boundary==len(fixed)-8
    new=fixed[boundary:]
    assert {(val(b,"FPCR"),val(b,"V1",bits//8)) for b in new}=={
        (r<<22,magnitude|sign) for r in range(4) for sign in (0,1<<(bits-1))}
    operands=fp.source_operands(probe,new[-1],oracle.LAYOUT)
    assert operands==[{"register":"V1","lane":0,"bits":bits,
                       "value":f"0x{magnitude|(1<<(bits-1)):0{bits//4}x}"}]
    replay=fp.seeds(probe,7,0x600000,True,{},oracle.LAYOUT)
    assert replay[:-fp.tail_inputs(7,True)]==fixed and probe["narrow_fixed_start"]==boundary

# The exact input's EOR operand turns both captured V24 lanes into non-NaNs.
# Classification and its sign/quiet-bit features must use pre-consumer V24.
overwritten={"key":"probe-consumer","word":"1e224838","asm":"fmax s24,s1,s2",
             "chain":["eor v24.16b,v24.16b,v25.16b"]}
xor_input=0x7f800000
blob=record("V25",xor_input)
expect=record("V25",xor_input); actual=record("V25",xor_input)
write(expect,"V24",0x7f800001^xor_input)
write(actual,"V24",0xffc00001^xor_input)
recovered=severity.classify(fp,overwritten,blob,expect,actual,oracle.LAYOUT)
assert recovered["kind"]=="nan" and recovered["derived_overwrite"]
assert recovered["nan_sign"] and recovered["nan_quiet"]
write(actual,"V25",xor_input^1)
assert severity.classify(fp,overwritten,blob,expect,actual,oracle.LAYOUT)["kind"]=="value"
# The vector path shares the exact same typed NaN-lane flag extraction.
vp={"key":"probe","word":"0e22f438","form":"fmax","asm":"fmax v24.2s,v1.2s,v2.2s"}
classification=severity.classify(vector,vp,record("FPCR",0),
    record("V24",0x7f800001),record("V24",0xffc00001),oracle.LAYOUT)
assert classification["kind"]=="nan" and classification["nan_sign"] and classification["nan_quiet"]

# Go through the same full value gate as real translated output, including
# mismatch(), exact fingerprint/bytes/tier registry, and random-tail features.
# Both fixed cases start with genuine but previously reviewed wrong numbers.
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp); mode="interpret-only"
    probe={"key":"1ee22820","word":"1ee22820","asm":"fadd h0,h1,h2"}
    blobs=[record("V1",i+0x3c00) for i in range(3)]
    expected=b"".join(record("V0",0xbc00) for _ in blobs)
    def judge(values,registry):
        actual=b"".join(record("V0",v) for v in values)
        row={"executed_paths":"III","status":"failed"}
        check.fp_value_result(expected,actual,blobs,probe,mode,54017,{},None,1,
                              row,fp,registry,"native+qemu")
        return row
    fresh=lambda:Registry("fp-arithmetic",mode,folder)
    builder=fresh()
    assert judge((0xbbff,0xbbff,0xbc00),builder)["status"]=="failed"
    builder.write(folder/builder.basename)
    accepted=judge((0xbbff,0xbbff,0xbc00),fresh())
    assert accepted["status"]=="known-failure"
    assert accepted["fp_registry_reference"]=={"cases":"0-1","source":"native+qemu","exact":True}
    changed=judge((0xbbfe,0xbbff,0xbc00),fresh())
    assert changed["status"]=="failed" and changed["first_unregistered_mismatch"]["case"]==0
    assert changed["baseline_changes_start"]==2
    partial=judge((0xbc00,0xbbff,0xbc00),fresh())
    assert partial["status"]=="failed" and partial["missing_reviewed_cases"]==[0]
    wrong_sign=judge((0xbbff,0xbbff,0x3c00),fresh())
    assert wrong_sign["status"]=="failed" and wrong_sign["first_unregistered_mismatch"]["case"]==2
    same_kind=judge((0xbbff,0xbbff,0xbbfe),fresh())
    assert same_kind["status"]=="known-failure" and same_kind["random_wrong_inputs"]==1
    assert same_kind["severity"]["details"][-1]["fpcr"]==0
    assert same_kind["severity"]["details"][-1]["operands"][0]["value"]=="0x3c02"
print("FCVT narrowing cases, recovered NaN features and production FP gate negative controls passed.")

# The historical #41, #61 narrowing and later rounding appends can share
# one key. Audit each stage against its own prefix while retaining the
# combined exact value/tier registry. A corrupt older audit must fail even
# when the new stage's full fingerprint is correct.
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp); mode="two-gear"; key="1e23c020"
    fixture={"key":key,"mode":mode,"case":0,"input":"00"*32,
             "diffs":[{"field":"FPSR","expected":"10","actual":"00"}]}
    samples=[dict(fixture,case=i,input=f"{i:02x}"*32) for i in range(5)]
    registry=Registry("fp-convert",mode,folder)
    hashes=[]
    for count in (1,2,3,4,5):
        registry.observe(key,samples[:count],"H"*count)
        hashes.append(registry.rows[key][0])
    registry.write(folder/registry.basename)
    for name,i in (("transition-41.tsv",1),("transition-fp-narrowing.tsv",2),
                   ("transition-fp-rounding.tsv",3),("transition-fp-double-rounding.tsv",4)):
        (folder/name).write_text(f"fp-convert\t{mode}\t{key}\t{i}\t1\t{hashes[i-1]}\t{hashes[i]}\n")
    checked=Registry("fp-convert",mode,folder)
    assert checked.transition[key]==({1},hashes[0],hashes[1])
    assert checked.narrow_transition[key]==({2},hashes[1],hashes[2])
    assert checked.rounding_transition[key]==({3},hashes[2],hashes[3])
    assert checked.double_transition[key]==({4},hashes[3],hashes[4])
    assert checked.observe(key,samples,"HHHHH")=="known-failure"
    for stage,table in ((1,checked.transition),(2,checked.narrow_transition),
                        (3,checked.rounding_transition),(4,checked.double_transition)):
        checked.confirm_transition(key,samples,stage,table,end=stage+1)
        broken={key:({stage},"f"*64,hashes[stage])}
        try: checked.confirm_transition(key,samples,stage,broken,end=stage+1)
        except ValueError as exc: assert "fingerprint" in str(exc)
        else: raise AssertionError(f"incorrect pre-stage-{stage} fingerprint was accepted")
print("Historical, narrowing, rounding and double-rounding fixed-input transition audits are independent.")


# Exact source bit boundaries for scalar FP conversions. The old fixed prefix
# (including previous unary/default constraints) and replay/weekly tail remain
# unchanged. This test is performed by CI, not a local guest process.
for word,asm,width,centers in (
        ("1e264020","frinta s0, s1",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("1e244020","frintn s0, s1",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("1e240020","fcvtas w0, s1",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("1e23c020","fcvt h0, s1",32,(0x3f801000,0x3f803000)),
        ("1e624020","fcvt s0, d1",64,(0x3ff0000010000000,0x3ff0000030000000)),
        ("1e63c020","fcvt h0, d1",64,(0x3ff0020000000000,0x3ff0060000000000)),
        ("1e634020","bfcvt h0, s1",32,(0x3f808000,0x3f818000))):
    entry={"word":word,"key":word,"asm":asm}
    expected={s | (c+d) for c in centers for s in (0,1<<(width-1)) for d in (-1,0,1)}
    fixed=fp.prior_seeds(entry,54017,0x600000,False,{},oracle.LAYOUT)
    for seed,weekly in ((54017,False),(19,False),(19,True)):
        raw=fp.prior_seeds(entry,seed,0x600000,weekly,{},oracle.LAYOUT)
        got=fp.before_double_rounding(entry,seed,0x600000,weekly,{},oracle.LAYOUT)
        end=len(got)-fp.tail_inputs(seed,weekly)
        added=got[len(fixed):end]
        assert entry["rounding_fixed_start"]==len(fixed) and got[:len(fixed)]==fixed
        if "narrow_fixed_start" in entry:
            assert entry["added_fixed_start"]<=entry["narrow_fixed_start"]==len(fixed)-8
        assert len(added)==len(expected) and len(got)<=fp.MAX_INPUTS
        assert all(val(b,"FPCR")==0 and val(b,"FPSR")==0 for b in added)
        assert {val(b,"V1",width//8) for b in added}==expected
        assert got[end:]==raw[len(fixed):]
print("Scalar finite FPCR=0 rounding boundaries and unchanged historical inputs validated.")

# A8: exact finite fractional input generation; independent constants and
# comparisons here validate witness construction, never the translated result.
from fractions import Fraction
import rounding_twice as twice

for width,raw in ((16,0x3c00),(32,0x3f800000),(64,0x3ff0000000000000)):
    assert twice.exact(Fraction(1),twice.FORMATS[width])==raw
assert twice.exact(Fraction(1,1<<24),twice.FORMATS[16])==1
assert twice.square_root_bits(Fraction(1),twice.FORMATS[16])==0x3c00
signed={p.values[0] for p in twice.integer_palette(32,32,True,0)}
for m in ((1<<24)+1,(1<<24)+3):
    assert {(sign*(m+delta))&0xffffffff for sign in (-1,1) for delta in (-1,0,1)}<=signed
unsigned=twice.integer_palette(64,32,False,0)
assert any(p.values[0]>=1<<63 for p in unsigned)
assert any(p.alternative=="via-FP64" for p in unsigned)
assert any(p.alternative=="via-FP32" for p in twice.integer_palette(32,16,True,16))
scaled={p.values[0] for p in twice.integer_palette(64,16,True,32)}
for m in ((1<<18)+128,(1<<18)+384):
    assert {(sign*(m+delta))&((1<<64)-1) for sign in (-1,1) for delta in (-1,0,1)}<=scaled

# Broad normal-range conversion witnesses and a concrete half FMA whose tiny
# addend moves a midpoint to the other side. FMA cancellation detects a
# separately rounded product even when a wider-precision candidate does not.
assert any(p.alternative=="via-FP32" for p in twice.narrow_palette("fcvt",64,16))
assert any(p.alternative=="via-FP16" for p in twice.narrow_palette("bfcvtn",32,16))
assert any(p.alternative=="via-p40-hypothetical" for p in twice.narrow_palette("fcvtn",64,32))
assert any(p.alternative=="via-p16-hypothetical" for p in twice.narrow_palette("fcvtn",32,16))
fma=twice.fused_palette("fmla",16)
assert any(p.values==(0x8001,0x3e00,0x3c01) and p.direct==0x3e01 and
           p.alternate==0x3e02 and p.alternative=="via-FP32" for p in fma)
assert any(p.values==(0xbf800000,0x3f800001,0x3f7ffffe) and
           p.direct==0xa8800000 and p.alternate==0 and p.alternative=="rounded-product"
           for p in twice.fused_palette("fmla",32))
assert any(p.alternative=="rounded-product" for p in twice.fused_palette("frecps",32))
assert any(p.alternative=="rounded-product" for p in twice.fused_palette("frsqrts",32))
for op in ("fadd","fsub","fmul","fmulx","fdiv","fsqrt"):
    palette=twice.half_palette(op)
    assert palette and all(0<=v<=0xffff for p in palette for v in p.values)

# Preserve the *entire* #67 prefix and the exact nonweekly replay suffix;
# only the scalar weekly FPCR controls change, independently of operands.
for enc,asm in (("9e220020","scvtf s0, x1"),
                ("9ec28020","scvtf h0, x1, #32"),
                ("1e63c020","fcvt h0, d1"),
                ("1f020c20","fmadd s0, s1, s2, s3")):
    e={"word":enc,"key":enc,"asm":asm}
    fixed=fp.before_double_rounding(e,54017,0x600000,False,{},oracle.LAYOUT)
    for seed,weekly in ((54017,False),(19,False),(19,True)):
        prior=fp.before_double_rounding(e,seed,0x600000,weekly,{},oracle.LAYOUT)
        observed=fp.seeds(e,seed,0x600000,weekly,{},oracle.LAYOUT)
        end=len(observed)-fp.tail_inputs(seed,weekly)
        assert observed[:len(fixed)]==fixed and e["double_fixed_start"]==len(fixed)
        assert end>len(fixed) and len(observed)<=fp.MAX_INPUTS
        assert all(val(b,"FPCR")==0 for b in observed[len(fixed):end])
        suffix=prior[len(fixed):];off,size=oracle.LAYOUT.offset["FPCR"]
        if weekly:
            suffix=[b[:off]+bytes(size)+b[off+size:] if i%2==0 else b for i,b in enumerate(suffix)]
            assert sum(val(b,"FPCR")==0 for b in suffix)>=5
        assert observed[end:]==suffix

# Independent physical vector lanes all receive every integer midpoint and
# adjacent value; the existing A7 fixed prefix and replay/weekly tail stay.
for name,enc,asm,source,dest,signed_flag,fbits in (
        ("scvtf","4e21d820","scvtf v0.4s, v1.4s",32,32,True,0),
        ("ucvtf","6e61d820","ucvtf v0.2d, v1.2d",64,64,False,0),
        ("scvtf","0f3fe420","scvtf v0.2s, v1.2s, #1",32,32,True,1)):
    e={"word":enc,"key":enc,"form":name,"asm":asm}
    fixed=vector.before_double_rounding(e,54017,0x600000,False,{},oracle.LAYOUT)
    prior=vector.before_double_rounding(e,19,0x600000,True,{},oracle.LAYOUT)
    observed=vector.seeds(e,19,0x600000,True,{},oracle.LAYOUT)
    end=len(observed)-vector.tail_inputs(19,True)
    assert observed[:len(fixed)]==fixed and e["double_fixed_start"]==len(fixed)
    assert observed[end:]==prior[len(fixed):] and len(observed)<=vector.MAX_INPUTS
    palette={p.values[0] for p in twice.integer_palette(source,dest,signed_flag,fbits)}
    for lane in range(128//source):
        assert {val(b,"V1",source//8,lane) for b in observed[len(fixed):end]}==palette

# Precise diagnostic matching is conditional on both actual references
# agreeing with the direct candidate. Never label an unproven alternative.
e={"word":"6e82c420","key":"6e82c420","form":"fcmla","asm":"fcmla v0.4s, v1.4s, v2.4s, #0"}
observed=vector.seeds(e,54017,0x600000,False,{},oracle.LAYOUT)
assert e["double_rounding_witnesses"]
case,reg,lane,width,kind,alt,direct,staged=e["double_rounding_witnesses"][0]
expected=bytearray(len(observed)*oracle.LAYOUT.size);actual=bytearray(expected)
off=case*oracle.LAYOUT.size+oracle.LAYOUT[reg]+lane*(width//8)
expected[off:off+width//8]=direct.to_bytes(width//8,"little")
actual[off:off+width//8]=staged.to_bytes(width//8,"little")
assert twice.diagnose(e,expected,actual,oracle.LAYOUT,"native+qemu")[0]["result"]=="alternative-match"
assert not twice.diagnose(e,expected,actual,oracle.LAYOUT,"qemu")
expected[off:off+width//8]=(direct^1).to_bytes(width//8,"little")
assert twice.diagnose(e,expected,actual,oracle.LAYOUT,"native+qemu")[0]["result"]=="reference-other"
print("Exact integer ties, finite FP16 neighbours, distinct staged/fused hypotheses, per-lane preservation and scalar weekly FPCR controls validated.")


# Second-round A8: exact finite candidates, not an expectation generator.
# These independent literal examples distinguish a rounded FP32 *fused
# result* from a rounded half product. Test all target parity/side/sign
# groups, not merely one successful formula.
for op,b,direct,staged in (("frecps",0x0fd9,0x3fff,0x4000),
                           ("frsqrts",0x13d9,0x3dff,0x3e00)):
    palette=twice.step_refinement(op,16)
    supplied=next(p for p in palette if p.values==(0x3c14,b))
    assert ("via-FP32",direct,staged) in twice.hypotheses(supplied)
    via={p.kind for p in palette if any(h[0]=="via-FP32" for h in twice.hypotheses(p))}
    assert {"step-same-odd-side--1","step-same-even-side-+1",
            "step-opposite-even-side-+1","step-opposite-odd-side--1"}<=via
    for relation in ("same","opposite"):
        for parity in ("even","odd"):
            for side in (-1,1):
                kind=f"step-{relation}-{parity}-side-{side:+d}"
                examples=[p for p in palette if p.kind==kind]
                assert examples, (op,kind)
                for example in examples:
                    assert any(q.values==tuple(v^0x8000 for v in example.values) for q in examples)
    assert any(h[0]=="rounded-product" for p in twice.fused_palette(op,16)+palette
               for h in twice.hypotheses(p))
    assert any(h[0]=="via-FP64" for p in twice.step_refinement(op,32)
               for h in twice.hypotheses(p))

# Around both overflow and subnormal midpoints: exact source range and
# fixed-point scaling determine when a physical integer neighbour exists.
mask=(1<<32)-1
overflow={p.values[0] for p in twice.integer_half_refinement(32,True,0)}
assert {(sign*n)&mask for n in (65519,65520,65521) for sign in (-1,1)}<=overflow
assert {p.values[0] for p in twice.integer_half_refinement(16,False,0)}=={65519,65520,65521}
assert not twice.integer_half_refinement(16,True,0)
for n,want in ((65519,0x7bff),(65520,0x7c00),(65521,0x7c00)):
    assert twice.encode(Fraction(n),twice.FORMATS[16])==want
    assert twice.encode(Fraction(-n),twice.FORMATS[16])==(want|0x8000)
subnormals={p.values[0] for p in twice.integer_half_refinement(32,True,32)}
for lower in (0,1,1022,1023):
    center=(2*lower+1)*128
    assert {(sign*(center+delta))&mask for delta in (-1,0,1) for sign in (-1,1)}<=subnormals
    assert twice.encode(Fraction(center,1<<32),twice.FORMATS[16])==lower+(lower&1)
assert not twice.integer_half_refinement(16,False,16)  # neither requested boundary is expressible

# Every sign/parity combination has an ordinary distinguishable fused
# candidate at H=>FP32 and S=>FP64. The old cancellation / rounded-product
# candidates remain separate; the complex operation resolves signs per lane.
for width in (16,32):
    name=f"via-FP{2*width}"
    for op in ("fmla","fmls","fmadd","fmsub","fnmadd","fnmsub","fcmla"):
        palette=twice.fused_refinement(op,width)
        assert len(palette)==8
        for parity in (0,1):
            # increment 1 yields odd-lower, increment 3 even-lower.
            span=palette[4*(1-parity):4*(1-parity)+4]
            for sign in (1,-1):
                rows=span[0:2] if sign==1 else span[2:4]
                if op=="fcmla":
                    rows=[twice.fused_refined_hypothesis(p.values,width,1,1) for p in rows]
                assert any(h[0]==name and bool(h[1]>>(width-1))==(sign<0)
                           for p in rows for h in twice.hypotheses(p)), (op,width,parity,sign)
        old=twice.fused_palette(op,width)
        if op!="fcmla":
            assert any(h[0]=="rounded-product" for p in old+palette for h in twice.hypotheses(p))

# Actual scalar and vector step forms from the measured corpus, including
# destination aliases. Every active source/destination lane sees the given
# pair. The existing 701/528-record fixed prefixes and old diagnostic tuples
# are unchanged, including the two seeded tail forms. Additional equal-source
# neighbours are allowed only as genuine physical operand tuples.
for owner,word,asm,form,old_count,src1,src2,lanes,b in (
        (fp,"5e423c20","frecps h0, h1, h2","simd-half-binary",701,"V1","V2",1,0x0fd9),
        (fp,"5ec23c20","frsqrts h0, h1, h2","simd-half-binary",701,"V1","V2",1,0x13d9),
        (vector,"0e443c60","frecps v0.4h, v3.4h, v4.4h","frecps",528,"V3","V4",4,0x0fd9),
        (vector,"4e453c65","frecps v5.8h, v3.8h, v5.8h","frecps",528,"V3","V5",8,0x0fd9),
        (vector,"0ec23c21","frsqrts v1.4h, v1.4h, v2.4h","frsqrts",528,"V1","V2",4,0x13d9),
        (vector,"4ec43c63","frsqrts v3.8h, v3.8h, v4.8h","frsqrts",528,"V3","V4",8,0x13d9)):
    for seed,weekly in ((54017,False),(19,False),(19,True)):
        e={"word":word,"key":word,"asm":asm,"form":form}
        prior=owner.before_refinement(e,seed,0x600000,weekly,{},oracle.LAYOUT)
        tail=owner.tail_inputs(seed,weekly)
        boundary=len(prior)-tail
        old_witnesses=list(e.get("double_rounding_witnesses",()))
        old_start=e["double_fixed_start"]
        assert boundary==old_count,(word,boundary,old_count)
        observed=owner.seeds(e,seed,0x600000,weekly,{},oracle.LAYOUT)
        end=len(observed)-tail
        assert observed[:boundary]==prior[:boundary] and observed[end:]==prior[boundary:]
        assert e["double_fixed_start"]==old_start and e["double_refinement_fixed_start"]==boundary
        assert len(observed)<=owner.MAX_INPUTS
        assert e["double_rounding_witnesses"][:len(old_witnesses)]==old_witnesses
        case=next(i for i in range(boundary,end) if all(
            val(observed[i],src1,2,lane)==0x3c14 and val(observed[i],src2,2,lane)==b
            for lane in range(lanes)))
        assert all(val(observed[i],"FPCR")==0 for i in range(boundary,end))
        want,via=(0x3fff,0x4000) if b==0x0fd9 else (0x3dff,0x3e00)
        assert {w[2] for w in e["double_rounding_witnesses"] if
                w[0]==case and w[3]==16 and w[5:]==("via-FP32",want,via)}==set(range(lanes))

# Use the actual registered fixed-point integer form and vector half form
# to verify both new per-lane coverage and the exact older prefix.
for owner,word,asm,form,source,width,signed,fbits in (
        (fp,"1ec28020","scvtf h0, w1, #32","fixed-from-int","X1",32,True,32),
        (vector,"6e79d842","ucvtf v2.8h, v2.8h","ucvtf","V2",16,False,0)):
    e={"word":word,"key":word,"asm":asm,"form":form}
    prior=owner.before_refinement(e,54017,0x600000,False,{},oracle.LAYOUT)
    observed=owner.seeds(e,54017,0x600000,False,{},oracle.LAYOUT)
    boundary=e["double_refinement_fixed_start"]
    assert boundary==len(prior) and observed[:boundary]==prior and len(observed)<=owner.MAX_INPUTS
    palette={p.values[0] for p in twice.integer_half_refinement(width,signed,fbits)}
    for lane in range(8 if owner==vector else 1):
        assert palette<={val(blob,source,width//8,lane) for blob in observed[boundary:]}

# Exercise the exact result gate across an existing A8 prefix and one
# unregistered appended case. Audit old and combined transitions without
# treating the extra case as an accepted failure or moving old errors.
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp); mode="interpret-only"; key="1ee22820"
    blobs=[record("V1",0x3c00+i) for i in range(3)]
    def judge_refined(values,registry,refine=None):
        probe={"key":key,"word":key,"asm":"fadd h0,h1,h2","double_fixed_start":1}
        if refine is not None: probe["double_refinement_fixed_start"]=refine
        actual=b"".join(record("V0",value) for value in values)
        expected=b"".join(record("V0",0x3c00) for _ in values)
        row={"executed_paths":"I"*len(values),"status":"failed"}
        check.fp_value_result(expected,actual,blobs[:len(values)],probe,mode,54017,{},None,0,
                              row,fp,registry,"native+qemu")
        return row
    fresh=lambda:Registry("fp-arithmetic",mode,folder)
    builder=fresh()
    assert judge_refined((0x3bff,),builder)["status"]=="failed"
    h0=builder.rows[key][0]
    # New main has no fourth transition or reviewed A8 values yet. Both
    # appended subsegments are new, and any unregistered value is still red.
    builder.write(folder/builder.basename)
    main_only=fresh()
    assert not main_only.double_transition_present
    whole=judge_refined((0x3bff,0x3bff,0x3bff),main_only,2)
    assert whole["status"]=="failed" and whole["baseline_changes"]=={"new-input errors":"1-2"}
    assert whole["baseline_changes_start"]==1
    old_error=judge_refined((0x3bfe,0x3bff,0x3bff),fresh(),2)
    assert old_error["status"]=="failed" and old_error["baseline_changes"]["changed tier or bytes"]=="0"
    builder=fresh()
    assert judge_refined((0x3bff,0x3bff),builder)["status"]=="failed"
    h1=builder.rows[key][0]
    builder.write(folder/builder.basename)
    table=folder/"transition-fp-double-rounding.tsv"
    table.write_text(f"fp-arithmetic\t{mode}\t{key}\t1\t1\t{h0}\t{h1}\n")
    fresh_result=judge_refined((0x3bff,0x3bff,0x3bff),fresh(),2)
    assert fresh_result["status"]=="failed" and fresh_result["baseline_changes"]=={"new-input errors":"2"}
    assert fresh_result["baseline_changes_start"]==2
    changed=judge_refined((0x3bfe,0x3bff,0x3bff),fresh(),2)
    assert changed["status"]=="failed" and changed["baseline_changes"]["changed tier or bytes"]=="0"
    builder=fresh()
    judge_refined((0x3bff,0x3bff,0x3bff),builder,2)
    h2=builder.rows[key][0]
    builder.write(folder/builder.basename)
    table.write_text(f"fp-arithmetic\t{mode}\t{key}\t1-2\t2\t{h0}\t{h2}\n")
    final=judge_refined((0x3bff,0x3bff,0x3bff),fresh(),2)
    assert final["status"]=="known-failure" and not final.get("baseline_changes")
    # A product fix may remove the current reviewed row while its historical
    # transition remains documentary evidence. The archived table alone
    # cannot authorize a wrong current result, even if its digest matches.
    (folder/builder.basename).unlink()
    repaired=judge_refined((0x3c00,0x3c00,0x3c00),fresh(),2)
    assert repaired["status"]=="passed"
    reappeared=judge_refined((0x3bff,0x3bff,0x3bff),fresh(),2)
    assert reappeared["status"]=="failed" and reappeared["first_unregistered_mismatch"]["case"]==0
print("A8 second-round exact step hypotheses, integer overflow/subnormal, fused signs/parity, per-lane prior prefix and strict combined registry validated.")
