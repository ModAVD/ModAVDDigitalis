# SPDX-License-Identifier: Apache-2.0
"""EL0 SIMD crypto, writable system state and hint descriptors."""
from dataclasses import dataclass
from pathlib import Path
import random

CATEGORIES = ("crypto-aes-poly", "crypto-sha-sm", "sys-state-hints", "sys-traps")
AES = set("aese aesd aesmc aesimc pmull pmull2".split())
HASH = set("""sha1c sha1m sha1p sha1h sha1su0 sha1su1
    sha256h sha256h2 sha256su0 sha256su1 sha512h sha512h2 sha512su0 sha512su1
    eor3 bcax rax1 xar sm3ss1 sm3tt1a sm3tt1b sm3tt2a sm3tt2b sm3partw1 sm3partw2
    sm4e sm4ekey""".split())
# CHKFEAT and PACM are hints too: without their extension they do nothing. Linux lets EL0 run
# WFI and skips it.
HINTS = {"nop", "yield", "bti", "sev", "sevl", "wfe", "wfi", "chkfeat", "pacm"}
# Match only the architectural HINT encodings, not PAuth branches or key registers.
# The same process signs and authenticates a valid pointer. Signatures from
# different processes are not portable known answers; no fabricated signatures.
PAC_PAIRS = {0xd503211f:0xd503219f, 0xd503215f:0xd50321df,
             0xd503231f:0xd503239f, 0xd503233f:0xd50323bf,
             0xd503235f:0xd50323df, 0xd503237f:0xd50323ff}
MTE = {0x9ac20020:"subp",0xbac20020:"subps",0x9ac21020:"irg",0x9ac21420:"gmi"}
AUT_PAIRS = {auth:sign for sign,auth in PAC_PAIRS.items()}
# Fixed, valid architectural sign/authenticate register pairs (no key access).
# No malformed tags: compare a complete valid round trip to its input.
REG_PAIR={0xdac10128:0xdac11128,0xdac10528:0xdac11528,
          0xdac10928:0xdac11928,0xdac10d28:0xdac11d28,
          0xdac123e8:0xdac133e8,0xdac127e8:0xdac137e8,
          0xdac12be8:0xdac13be8,0xdac12fe8:0xdac13fe8}
REG_AUTH={auth:sign for sign,auth in REG_PAIR.items()}
STRIP_LR = 0xd50320ff
SYS = {0xd51b4200:"nzcv", 0xd51b4400:"fpcr", 0xd51b4420:"fpsr", 0xd51bd040:"tpidr_el0"}
SYS.update({w | (1 << 21): name for w, name in list(SYS.items())})
READ_MODEL={0xd5380000:"MIDR_EL1",
            0xd5380400:"ID_AA64PFR0_EL1",
            0xd5380420:"ID_AA64PFR1_EL1",
            0xd5380480:"ID_AA64ZFR0_EL1",
            0xd5380600:"ID_AA64ISAR0_EL1",
            0xd5380620:"ID_AA64ISAR1_EL1",
            0xd53b0020:"CTR_EL0",
            0xd53b00e0:"DCZID_EL0",
            0xd53be000:"CNTFRQ_EL0",
            0xd53be040:"CNTVCT_EL0",0xd53be020:"CNTPCT_EL0",
            0xd53bd0a0:"TPIDR2_EL0",0xd53b42a0:"DIT",0xd53b42e0:"TCO"}
EDGE = (0, (1 << 128)-1, 1, 1 << 127, 0x80000000000000000000000000000001,
        int.from_bytes(bytes(range(16)), "little"), 0xaaaaaaaa55555555aaaaaaaa55555555)
CAT_AES, CAT_HASH, CAT_SYS, CAT_TRAP = CATEGORIES
KAT_WORD = "4e284820"  # AESE V0.16B,V1.16B.
# FIPS 197, example sequential keys, plaintext 001122..eeff.
KEYS = {128: """
000102030405060708090a0b0c0d0e0f d6aa74fdd2af72fadaa678f1d6ab76fe
b692cf0b643dbdf1be9bc5006830b3fe b6ff744ed2c2c9bf6c590cbf0469bf41
47f7f7bc95353e03f96c32bcfd058dfd 3caaa3e8a99f9deb50f3af57adf622aa
5e390f7df7a69296a7553dc10aa31f6b 14f9701ae35fe28c440adf4d4ea9c026
47438735a41c65b9e016baf4aebf7ad2 549932d1f08557681093ed9cbe2c974e
13111d7fe3944a17f307a78b4d2b30c5""",
256: """
000102030405060708090a0b0c0d0e0f 101112131415161718191a1b1c1d1e1f
a573c29fa176c498a97fce93a572c09c 1651a8cd0244beda1a5da4c10640bade
ae87dff00ff11b68a68ed5fb03fc1567 6de1f1486fa54f9275f8eb5373b8518d
c656827fc9a799176f294cec6cd5598b 3de23a75524775e727bf9eb45407cf39
0bdc905fc27b0948ad5245a4c1871c2f 45f5a66017b2d387300d4d33640a820a
7ccff71cbeb4fe5413e6bbf0d261a7df f01afafee7a82979d7a5644ab3afe640
2541fe719bf500258813bbd55a721c0a 4e5a6699a9f24fe07e572baacdf8cdea
24fc79ccbf0979e9371ac23c6d68de36"""}
EXPECTED = {128:"69c4e0d86a7b0430d8cdb78070b4c55a",256:"8ea2b7ca516745bfeafc49904b496089"}

@dataclass(frozen=True)
class Form:
    name: str
    category: str

def inventory(rows):
    out = {}
    for word, mnemonic in rows.items():
        n = int(word, 16)
        # Only the Advanced SIMD encodings. SVE has different operands/state.
        if mnemonic in AES and n >> 24 in (0x0e, 0x4e):
            out[word] = Form(mnemonic, CAT_AES)
        elif mnemonic in HASH and n >> 24 in (0x5e, 0xce):
            out[word] = Form(mnemonic, CAT_HASH)
        elif (mnemonic=="udf" and n<65536) or (mnemonic=="brk" and n & ~0x1fffe0==0xd4200000) or (
            mnemonic=="hlt" and n & ~0x1fffe0==0xd4400000 and ((n>>5)&0xffff)!=0xf000):
            out[word] = Form(mnemonic, CAT_TRAP)
        elif mnemonic=="mrs" and (n&~31) in (0xd53b2400,0xd53b2420) and n&31!=31:
            out[word]=Form("rnd-status",CAT_SYS)
        elif mnemonic=="mrs" and (n&~31) in READ_MODEL and n&31!=31:
            out[word]=Form("model-mrs",CAT_SYS)
        elif n in REG_PAIR or n in REG_AUTH:
            out[word]=Form("pac-valid-pair",CAT_SYS)
        elif n in PAC_PAIRS or n in AUT_PAIRS or n==STRIP_LR:
            out[word] = Form("pac-hint",CAT_SYS)
        elif mnemonic in HINTS or (mnemonic in ("mrs", "msr") and n & ~31 in SYS):
            out[word] = Form(mnemonic, CAT_SYS)
    for line in Path(__file__).with_name("sme-undefined.tsv").read_text().splitlines():
        if not line or line.startswith("#"): continue
        w,m,cap=line.split()
        if rows.get(w)!=m: raise ValueError(f"unreviewed SME word {w} {m}")
        out[w]=Form("sme-ref-"+cap,CAT_TRAP)
    for line in Path(__file__).with_name("sme-memory.tsv").read_text().splitlines():
        if not line or line.startswith("#"): continue
        w,m,cap,rn,rm=line.split(); n=int(w,16)
        # Each effective address is bounded within this process's private arena,
        # including SP bases and register offset aliases (see trap-frame.c).
        if rows.get(w)!=m or int(rn)!=((n>>5)&31) or int(rm)>=31:
            raise ValueError(f"unreviewed SME memory word {w} {m}")
        out[w]=Form("sme-ref-"+cap,CAT_TRAP)
    for line in Path(__file__).with_name("lsfe.tsv").read_text().splitlines():
        if not line or line.startswith("#"): continue
        w,m=line.split(); n=int(w,16)
        # LLVM BaseAtomicFPLoad, explicit subset from the accepted corpus.
        if rows.get(w)!=m or n&0x3f208c00!=0x3c200000 or (n>>12)&7 not in (0,4,5,6,7):
            raise ValueError(f"unreviewed scalar atomic word: {w} {m}")
        out[w]=Form("lsfe-"+m,CAT_TRAP)
    fixed={"d50b7b24":("dc","cache-preserve"),
           "d50b7b2a":("dc","cache-preserve"),
           "d50b7e29":("dc","cache-preserve"),
           "d50b7520":("ic","cache-preserve"),
           "d50b7522":("ic","cache-preserve"),
           "d50b7529":("ic","cache-preserve"),
           "d50b752b":("ic","cache-preserve"),
           "d50330ff":("sb","sb"),
           "d4000001":("svc","getpid-pair"),
           "dac147e8":("xpacd","pac-strip-valid"),
           "dac143e8":("xpaci","pac-strip-valid"),
           "ba058749":("rmif","rmif"),
           "11c49525":("umax","umax-imm"),
           "11ce0923":("umin","umin-imm")}
    for word,(mn,form) in fixed.items():
        if word in rows:
            if rows[word]!=mn: raise ValueError(f"{word}: expected {mn}, got {rows[word]}")
            out[word]=Form(form,CAT_SYS)
    for w,m in (("d503447f","smstop"),("d503467f","smstop"),("d503477f","smstart")):
        if rows.get(w)==m:out[w]=Form("svcr-"+m,CAT_TRAP)
    original = set(out)
    # Pinned QEMU 11.1.4 target/arm/tcg/a64.decode:
    # sf:10:11010110:00000:opcode:00001:00000. Only 6/7/8 of
    # these outstanding DP1 opcodes have CSSC operations (CTZ/CNT/ABS).
    # Run 9..63 as individual architecture traps, not decoder-only receipts.
    for width in (0,1):
        for op in range(6,64):
            w=f"{0x5ac00020 | width<<31 | op<<10:08x}"
            out[w]=Form(("cssc-ctz","cssc-cnt","cssc-abs")[op-6] if op<9 else "dp1-unallocated",CAT_TRAP)
    out["9ac23020"]=Form("pacga-property",CAT_SYS)
    out["d53bd060"]=Form("mrs",CAT_SYS)  # TPIDRRO_EL0: Linux keeps zero there for 64-bit programs
    for n,op in MTE.items(): out[f"{n:08x}"]=Form("mte-"+op,CAT_TRAP)
    for n in SYS:
        for rt in (0, 30, 31):
            word = f"{n | rt:08x}"
            out[word] = Form("mrs" if n & (1 << 21) else "msr", CAT_SYS)
    for n in PAC_PAIRS.keys() | AUT_PAIRS.keys() | {STRIP_LR}:
        out.setdefault(f"{n:08x}",Form("pac-hint",CAT_SYS))
    out.setdefault(KAT_WORD, Form("aese", CAT_AES))
    # Do not silently drop an encoding because one reference is unavailable.
    # An explicit pending row must be ours, unique, and state what remains.
    for line in Path(__file__).with_name("a7-pending.tsv").read_text().splitlines():
        if not line or line.startswith("#"): continue
        word,reason=line.split("\t",1)
        if word not in out or not reason.strip():
            raise ValueError(f"unowned/duplicate or unexplained batch-7 pending encoding: {word}")
        del out[word]
    return out, set(out) & rows.keys()

def kat_chain(bits):
    # First AESE emitted by harness; use raw opcodes regardless of assembler defaults.
    rounds = len(KEYS[bits].split()) - 1
    lines = []
    for r in range(1, rounds):
        lines += [".inst 0x4e286800", f".inst 0x{0x4e284800 | ((r+1) << 5):08x}"]
    return lines + [f"eor v0.16b,v0.16b,v{rounds+1}.16b"]

def entries(subset, cat):
    for word in sorted(subset, key=lambda x:(x not in ("d503201f", KAT_WORD, "5e024020"),x)):
        f = subset[word]
        n=int(word,16)
        chain=[f".inst 0x{PAC_PAIRS[n]:08x}"] if n in PAC_PAIRS else False
        if f.name=="getpid-pair":
            # Use only getpid for the current unprivileged process. Two raw
            # PIDs may vary by target; retain equality and positivity only.
            chain=["mov x25,x0","svc #0","eor x0,x0,x25","mrs x26,nzcv","cmp x25,#0",
                   "cset x25,gt","msr nzcv,x26","mov x26,#0"]
        if f.name=="pacga-property":
            # Never log a private authentication code. Retain only the zero
            # architectural bits and an equality check within the same process.
            chain=["mov x25,x0",f".inst 0x{n:08x}","eor x0,x0,x25","and x25,x25,#0xffffffff"]
        if n in REG_PAIR: chain=[f".inst 0x{REG_PAIR[n]:08x}"]
        if f.name=="model-mrs":
            rd=n&31; r,s=[q for q in (25,26,27) if q!=rd][:2]
            # Raw model IDs, counters and cache sizes are intentionally not
            # compared between different hosts: compare two actual reads on
            # the same CPU. Preserve target flags and normalize scratch state.
            second=f".inst 0x{(n&~31)|r:08x}"
            if READ_MODEL[n&~31] in ("CNTVCT_EL0","CNTPCT_EL0"):
                chain=[f"mrs x{s},nzcv","isb",second,f"cmp x{r},x{rd}",f"cset x{rd},hs",
                       f"msr nzcv,x{s}",f"mov x{s},#0",f"mov x{r},#0"]
            elif READ_MODEL[n&~31] in ("DIT","TCO"):
                mask=1<<(24 if READ_MODEL[n&~31]=="DIT" else 25)
                chain=[f"bic x{s},x{rd},#{mask}",second,f"eor x{rd},x{rd},x{r}",
                       f"orr x{rd},x{rd},x{s}",f"mov x{r},#0",f"mov x{s},#0"]
            else:
                chain=[second,f"eor x{rd},x{rd},x{r}",f"mov x{r},#0"]
        if f.name=="rnd-status":
            # Ordinary retrieval-status conformance only. Do not retain, log,
            # compare, statistically inspect or otherwise use the generated bits.
            rd=n&31; s,t,u=[q for q in (25,26,27,28) if q!=rd][:3]
            chain=[f"mrs x{s},nzcv",f"cmp x{s},#0",f"cset x{t},eq",f"cmp x{rd},#0",
                   f"cset x{rd},eq",f"mov x{u},#0x40000000",f"cmp x{s},x{u}",f"cset x{s},eq",
                   f"and x{rd},x{rd},x{s}",f"orr x{rd},x{rd},x{t}","msr nzcv,xzr",
                   f"mov x{s},#0",f"mov x{t},#0",f"mov x{u},#0"]
        yield word, word, chain
        n = int(word, 16)
        if f.name == "msr":
            reg = SYS[n & ~31]
            if reg == "fpcr":
                yield word+"-round-now",word,["frinti d30,d31", "mrs x26,fpcr"]
            else:
                yield word+"-readback",word,[f"mrs x26,{reg}"]
    if cat == CAT_AES:
        for bits in KEYS:
            yield f"{KAT_WORD}-kat-{bits}", KAT_WORD, kat_chain(bits)

def before_target(word):
    n=int(word,16)
    # Sign a valid synthetic pointer in X8 before stripping it. No signature
    # or secret is exported: the measured result is the original plain value.
    if n==0xdac143e8: return [".inst 0xdac10128"]  # PACIA X8,X9
    if n==0xdac147e8: return [".inst 0xdac10928"]  # PACDA X8,X9
    if n in REG_AUTH: return [f".inst 0x{REG_AUTH[n]:08x}"]
    if n in AUT_PAIRS: return [f".inst 0x{AUT_PAIRS[n]:08x}"]
    if n==STRIP_LR: return [".inst 0xd503233f"]  # sign valid LR before stripping
    return []

def setup(word):
    # Seed process-specific TLS before the harness reloads the full input state.
    n=int(word,16)
    if n==0xd503205f: return ["sevl"]  # one local event, never wait on an idle VM
    return ["mov x0,#0x519", "msr tpidr_el0,x0"] if SYS.get(n & ~31)=="tpidr_el0" else []

def operand_regs(n,name):
    if name in AES:
        shifts = (0,5) if name.startswith("aes") else (5,16)
    elif name in ("eor3","bcax","sm3ss1"):
        shifts = (5,16,10)
    elif name in ("sha1h","sha1su1","sha256su0","sha512su0","sm4e"):
        shifts = (0,5)
    else:
        shifts = (0,5,16)
    return tuple(dict.fromkeys((n >> s)&31 for s in shifts))

def tail_inputs(seed,weekly):
    # These are additional samples after the PR's frozen 54017 pair, not
    # a replacement for it. KATs and single-value properties have no tail.
    return 16 if weekly else 2 if seed!=54017 else 0

def seeds(entry, seed, stack, weekly, symbols, layout):
    n=int(entry["word"],16)
    name=entry["form"]
    tag=entry["key"]
    def put(buf,name,value):
        off,size=layout.offset[name]
        buf[off:off+size]=value.to_bytes(size,"little")
    kat="-kat-" in tag
    vectors = name in AES | HASH
    fixed_count=len(EDGE)**2 if vectors else 16
    # Always replay the two original PR-seed samples before supplementing a
    # weekly/custom seed. Fixed XFAILs must not disappear as an artificial
    # XPASS merely because the weekly job asked for additional random values.
    extra=tail_inputs(seed,weekly)
    rounds=fixed_count+2+extra
    if kat or name=="rnd-status": rounds=1
    result=[]
    for i in range(rounds):
        fixed = i < fixed_count
        sample_seed=0xb10c if fixed else 54017 if i<fixed_count+2 else seed
        rng=random.Random(sample_seed ^ n ^ (i << 35))
        buf=bytearray(rng.randbytes(layout.size))
        put(buf,"padding",0)
        put(buf,"SP",stack)
        put(buf,"NZCV",(i%16)<<28)
        put(buf,"FPCR",(i%4)<<22)
        put(buf,"FPSR",(i & 31) | ((i & 1)<<27))
        if fixed and vectors:
            a,b=divmod(i,len(EDGE))
            for ix,r in enumerate(operand_regs(n,name)):
                idx=(a,b,a+b,a+2*b)[ix] % len(EDGE)
                put(buf,f"V{r}",EDGE[idx])
        if name=="getpid-pair": put(buf,"X8",172)
        if name=="cache-preserve":
            addr=entry["pc"] if n&~31==0xd50b7520 else symbols["data_arena"]+80
            put(buf,f"X{n&31}",addr)
        if name in ("umax-imm","umin-imm"):
            imm=(n>>10)&255
            vals=(0,imm-1 if imm else 0,imm,imm+1,0xffffffff,(1<<63)|imm)
            put(buf,f"X{(n>>5)&31}",vals[i%len(vals)] if fixed else rng.getrandbits(64))
        if name in ("pac-valid-pair","pac-strip-valid"):
            put(buf,f"X{n & 31}",0x0000000000410000 + (rng.getrandbits(15)<<2))
        if name=="pac-hint":
            for reg in (17,30):
                put(buf,f"X{reg}",(0x0000000000410000 + (rng.getrandbits(15)<<2)))
        if name=="msr" and n & 31 != 31:
            reg=SYS[n & ~31]
            masks={"nzcv":0xf0000000,"fpcr":0x03c00000,"fpsr":0x0800009f,"tpidr_el0":(1<<64)-1}
            src = ((15-i%16)<<28 if reg=="nzcv" else ((i+1)%16)<<22 if reg=="fpcr" else rng.getrandbits(64))
            put(buf,f"X{n&31}",src & masks[reg])
        if "-round-now" in tag:
            put(buf,"V31", 0x3ff8000000000000 if (i//4)%2==0 else 0xbff8000000000000)
        if kat:
            bits=int(tag.rsplit("-",1)[1])
            put(buf,"V0",int.from_bytes(bytes.fromhex("00112233445566778899aabbccddeeff"),"little"))
            for j,key in enumerate(KEYS[bits].split(),1):
                put(buf,f"V{j}",int.from_bytes(bytes.fromhex(key),"little"))
        result.append(bytes(buf))
    return result

def known_answer(entry, raw, layout):
    if entry["form"]=="rnd-status":
        off=layout[f"X{int(entry['word'],16)&31}"]
        if any(int.from_bytes(raw[i+off:i+off+8],"little")!=1 for i in range(0,len(raw),layout.size)):
            return "invalid architectural random-read status/zero-on-failure"
        return None
    if entry["form"]=="getpid-pair":
        for reg,expect in (("X0",0),("X25",1)):
            off,size=layout.offset[reg]
            if any(int.from_bytes(raw[i+off:i+off+size],"little")!=expect for i in range(0,len(raw),layout.size)):
                return "getpid pair did not return the same strictly positive process ID"
        return None
    if entry["form"]=="pacga-property":
        for reg in ("X0","X25"):
            off=layout.offset[reg][0]
            if any(raw[i+off:i+off+8]!=bytes(8) for i in range(0,len(raw),layout.size)):
                return "PACGA same-process repeat or architecturally zero low bits disagreed"
        return None
    if entry["form"]=="model-mrs":
        n=int(entry["word"],16)
        # Verify the invariant separately on every reference and guest rather
        # than accepting an identical wrong boolean from two implementations.
        expected=int(READ_MODEL[n&~31] in ("CNTVCT_EL0","CNTPCT_EL0"))
        off=layout.offset[f"X{n&31}"][0]
        if any(int.from_bytes(raw[i+off:i+off+8],"little")!=expected for i in range(0,len(raw),layout.size)):
            return f"{READ_MODEL[n&~31]} same-host read invariant failed"
        return None
    if "-kat-" not in entry["key"]:
        return None
    bits=int(entry["key"].rsplit("-",1)[1])
    pos,size=layout.offset["V0"]
    actual=raw[pos:pos+size].hex()
    if actual != EXPECTED[bits]:
        return f"AES-{bits} FIPS 197: expected {EXPECTED[bits]}, got {actual}"
    return None


def input_answer(entry,raw,blobs,layout):
    n=int(entry["word"],16)
    form=entry["form"]
    if form in ("cache-preserve","sb","rmif","umax-imm","umin-imm"):
        for i,b in enumerate(blobs):
            expected=bytearray(b)
            if form=="rmif":
                s=(n>>5)&31;rot=(n>>15)&63
                mask=n&15; off,size=layout.offset["NZCV"]
                flags=int.from_bytes(b[off:off+size],"little")>>28
                src=int.from_bytes(b[layout[f"X{s}"]:layout[f"X{s}"]+8],"little")
                val=((src>>rot)|(src<<((64-rot)&63)))&15
                expected[off:off+size]=(((flags&~mask)|(val&mask))<<28).to_bytes(size,"little")
            elif form in ("umax-imm","umin-imm"):
                src=(n>>5)&31;imm=(n>>10)&255
                value=int.from_bytes(b[layout[f"X{src}"]:layout[f"X{src}"]+4],"little")
                dest=layout[f"X{n&31}"]
                expected[dest:dest+8]=(max(value,imm) if form=="umax-imm" else min(value,imm)).to_bytes(8,"little")
            if raw[i*layout.size:(i+1)*layout.size]!=expected: return f"{form}: wrong architectural state at {i}"
        return None
    if form in ("pac-valid-pair","pac-strip-valid"):
        reg=n&31
    elif entry["form"]=="pac-hint":
        reg=17 if n in (0xd503211f,0xd503219f,0xd503215f,0xd50321df) else 30
    else:
        return None
    off,size=layout.offset[f"X{reg}"]
    for ix,b in enumerate(blobs):
        if raw[ix*layout.size+off:ix*layout.size+off+size]!=b[off:off+size]:
            return f"valid pointer failed its architectural round trip at sample {ix}"
    return None

def negative_field(entry):
    if entry["form"]=="pacga-property": return "X0"
    if entry["form"] in ("pac-valid-pair","model-mrs"): return f"X{int(entry['word'],16)&31}"
    if entry["form"] in AES | HASH:
        return f"V{int(entry['word'],16)&31}"
    return "NZCV"
