# SPDX-License-Identifier: Apache-2.0
"""Independent CI sanity checks for FP role addressing, sticky state and real result capture."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check, fp, fp_observer, oracle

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
    assert reviewed.reviewed_fields(sample["key"])=={frozenset(["FPSR"])}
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
def detail(case,want,got,name="V0",group="default",nan=()):
    return {"case":case,"group":group,"nan_lanes":list(nan),
            "diffs":[{"field":name,"expected":want,"actual":got}]}
def fresh_errors(*rows): return [d["case"] for d in severity.new_default_errors(rows,20)]
stale=detail(3,"017e0000","017e55aa")  # FMOV H,W with the upper bytes left over
assert fresh_errors(stale,detail(20,"34120000","34120077"))==[]
assert fresh_errors(stale,detail(20,"34120000","35120077"))==[20]  # a moved byte is wrong
assert fresh_errors(detail(20,"34120000","34120077"))==[20]
assert fresh_errors(stale,detail(20,"34120000","34120077","V1"))==[20]
assert fresh_errors(dict(stale,group="FZ"),detail(20,"34120000","34120077"))==[20]
assert fresh_errors(detail(20,"34120000","34120077",group="FZ"))==[]
lost=detail(3,"017e","ff7b",nan=[["V0",0,True,False]])  # FMAXNM drops a signalling NaN
assert fresh_errors(lost,detail(20,"027e","003c",nan=[["V0",0,True,False]]))==[]
assert fresh_errors(lost,detail(20,"0040","003c",nan=[["V0",0,False,False]]))==[20]  # wrong maximum
# The same through real records, including which exchange of NaN and number is recorded.
probe={"key":"probe","word":"1ee16800","asm":"fmaxnm h0, h0, h1"}
def record(value):
    r=bytearray(oracle.RECORD); write(r,"V0",value); return r
def observe(*pairs):
    report=severity.Report(fp,probe,"two-gear","H"*len(pairs),54017,oracle.LAYOUT)
    for i,(want,got) in enumerate(pairs):
        want,got=record(want),record(got)
        report.add(i,bytes(oracle.RECORD),want,got,{"case":i,"diffs":[{"field":"V0",
            "expected":severity.field(want,oracle.LAYOUT,"V0").hex(),"actual":severity.field(got,oracle.LAYOUT,"V0").hex()}]})
    return report.details
assert severity.new_default_errors(observe((0x7e01,0x7bff),(0x7e02,0x3c00)),1)==[]
assert [d["case"] for d in severity.new_default_errors(observe((0x7e01,0x7bff),(0x4000,0x3c00)),1)]==[1]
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
