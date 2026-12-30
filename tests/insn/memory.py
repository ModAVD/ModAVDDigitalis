# SPDX-License-Identifier: Apache-2.0
"""Bounded memory fixtures; only architectural state from the guest is an answer."""
from dataclasses import dataclass
import csv
from pathlib import Path
import random
import re

CATEGORIES=("mem-offset", "mem-index", "mem-pair", "mem-structure",
            "mem-exclusive", "mem-lse", "mem-order")

def tail_inputs(seed,weekly):
    # Per-word six fixed and eight distinct weekly generated inputs.
    return 8 if weekly else 0
@dataclass(frozen=True)
class Form:
    name: str
    category: str


SINGLE=re.compile(r"(?:ldr|str|ldur|stur|ldtr|sttr)(?:b|h|sb|sh|sw)?|prfm|prfum")
STRUCT=re.compile(r"(?:ld|st)[1-4]r?")
ORDER=re.compile(r"ldar[bh]?|stlr[bh]?|ldlar[bh]?|stllr[bh]?|ldapr[bh]?")
EXCL=re.compile(r"(?:ld|st)(?:a|l)?x(?:r[bh]?|p)|ld(?:a)?txr|st(?:l)?txr")
LSE=re.compile(r"(?:(?:ld|st)(?:add|clr|eor|set|smax|smin|umax|umin)|swp)(?:a|l|al)?[bh]?")
CAS=re.compile(r"cas(p?)(?:a|l|al)?(?:[bht])?")
RCW=re.compile(r"rcws?(?:cas|clr|set|swp)p?(?:a|l|al)?")
LSE128={op+s for op in ("swpp","ldclrp","ldsetp") for s in ("","a","l","al")}
LSUI_RMW=re.compile(r"ldt(?:add|clr)(?:a|l|al)?|swpt(?:a|l|al)?")
LSUI_PAIR={"ldtp","ldtnp","sttp","sttnp"}
BARRIERS={"dmb","dsb","isb","clrex"}
TAGMEM={"ldg","stg","st2g","stzg","stz2g","stgp"}
TAGPTR={"addg","subg","subp","subps","gmi","irg"}
MOPS=re.compile(r"cpyf?[pme][trwn]*|setg?[pme][tn]*")
RCPC_UNSCALED=re.compile(r"(?:ldapur|stlur)(?:b|h|sb|sh|sw)?")
PAIR={"ldp","ldpsw","ldnp","stp","stnp"}|LSUI_PAIR

def sx(n,bits):
    return (n^(1<<(bits-1)))-(1<<(bits-1))

def form(n,mn):
    if MOPS.fullmatch(mn): return Form(mn,"mem-pair")
    if RCPC_UNSCALED.fullmatch(mn): return Form(mn,"mem-offset")
    if mn in ("ldraa","ldrab"): return Form(mn,"mem-index")
    if mn=="rprfm": return Form(mn,"mem-order")
    if mn in TAGMEM|TAGPTR: return Form(mn,"mem-order")
    if mn in BARRIERS: return Form(mn,"mem-order")
    if ORDER.fullmatch(mn) or mn=="stilp": return Form(mn,"mem-order")
    if EXCL.fullmatch(mn): return Form(mn,"mem-exclusive")
    if LSE.fullmatch(mn) or CAS.fullmatch(mn) or RCW.fullmatch(mn) or mn in LSE128 or LSUI_RMW.fullmatch(mn):
        return Form(mn,"mem-lse")
    if STRUCT.fullmatch(mn): return Form(mn,"mem-structure")
    if mn in PAIR: return Form(mn,"mem-pair")
    if SINGLE.fullmatch(mn):
        if n&0x3b000000==0x18000000: return Form(mn,"mem-pair")
        if n&0x3b000000==0x39000000: return Form(mn,"mem-offset")
        if n&0x3b000000==0x38000000:
            return Form(mn,"mem-index" if (n>>21&1 or n>>10&1) else "mem-offset")


def restricted(n,f):
    # Arm ARM shared pseudocode: ConstrainUnpredictable(Unpredictable_*).
    # Never assume a particular implementation's writeback choice. Other
    # layouts of each instruction remain tested, including non-writeback aliases.
    rn,rt,rt2,rs=(n>>5&31,n&31,n>>10&31,n>>16&31)
    if RCW.fullmatch(f.name):
        # Arm DDI0602's RCWCAS description is specific to checked page-table
        # updates, not an ordinary CAS. Keep these exact words pending; a
        # separate architectural oracle is needed, not re-labelled CAS values.
        return "RCW/THE-needs-independent-checked-memory-domain-result"
    if MOPS.fullmatch(f.name):
        if f.name.startswith("setg"):
            return "SETG-requires-observed-allocation-tags-not-ordinary-BSS"
        if 31 in (rn,rt,rs) or len({rn,rt,rs})!=3: return "MOPS-R31-or-register-overlap"
    if RCPC_UNSCALED.fullmatch(f.name) and rn==31 and sx(n>>12&511,9)%access_width(n,f.name):
        return "SP-aligned-base-with-misaligned-atomic-needs-isolated-fault-oracle"
    if f.name in ("ldraa","ldrab") and n>>11&1 and rn==rt!=31: return "WBOVERLAP"
    if f.name=="stgp" and n>>23&3 in (1,3) and rn!=31 and rn in (rt,rt2): return "WBOVERLAP"
    if f.name in TAGMEM-{"stgp","ldg"} and n>>10&3 in (1,3) and rn==rt!=31: return "WBOVERLAP"
    if f.name in LSE128 and rt==rs: return "LSE128OVERLAP"
    if f.name=="stilp" and not n>>12&1 and rn!=31 and rn in (rt,rs): return "WBOVERLAP"
    if f.name in PAIR:
        wb=n>>23&3 in (1,3)
        if f.name.startswith("ld") and rt==rt2: return "LDPOVERLAP"
        if not n>>26&1 and wb and rn!=31 and rn in (rt,rt2): return "WBOVERLAP"
    if f.category=="mem-index" and not n>>21&1 and not n>>26&1 and rn==rt!=31:
        return "WBOVERLAP"
    if f.category=="mem-exclusive":
        if f.name.endswith("p") and f.name.startswith("ld") and rt==rt2: return "LDPOVERLAP"
        if f.name.startswith("st") and (rs==rt or (f.name.endswith("p") and rs==rt2) or (rs==rn and rn!=31)):
            return "DATAOVERLAP/BASEOVERLAP"
    return None


def synthetic():
    # LSE operation x element width x acquire/release. Fixed distinct rs/rn/rt.
    ops=("add","clr","eor","set","smax","smin","umax","umin","swp")
    for sz in range(4):
        for acq in range(2):
            for rel in range(2):
                suffix=("a" if acq else "")+("l" if rel else "")+("b","h","","")[sz]
                for kind,op in enumerate(ops):
                    w=(sz<<30)|0x38200000|(acq<<23)|(rel<<22)|(2<<16)|(kind<<12)|(1<<5)|3
                    yield w,("swp" if op=="swp" else "ld"+op)+suffix
                yield ((sz<<30)|0x08a07c00|(acq<<22)|(rel<<15)|(2<<16)|(1<<5)|3,
                       "cas"+suffix)
                if sz in (0,1):
                    yield ((sz<<30)|0x08207c00|(acq<<22)|(rel<<15)|(2<<16)|(1<<5)|4,
                           "casp"+("a" if acq else "")+("l" if rel else ""))
    # Scaled/unscaled register offsets, including W/UXTW and SXTW with
    # deliberately different high halves. Also RN=SP and destination/base aliases.
    for opt in (2,3,6,7):
        for sc in (0,1):
            for br in (1,31):
                for rt in (0,br):
                    yield 0xf8600800|(2<<16)|(opt<<13)|(sc<<12)|(br<<5)|rt,"ldr"
                    yield 0xf8200800|(2<<16)|(opt<<13)|(sc<<12)|(br<<5)|rt,"str"
    for w,mn in ((0xb9400020,"ldr"),(0xf8408c20,"ldr"),(0xf8420420,"ldr"),
                 (0xa9400820,"ldp"),(0x4c407020,"ld1"),(0xc85f7c20,"ldxr"),
                 (0xc8007c22,"stxr"),(0xd5033bbf,"dmb"),(0xf8e20023,"ldaddal")):
        yield w,mn
    # The corpus happens to encode the same register twice for LDSETPAL
    # (architecturally constrained). Exercise all twelve well-defined
    # quadword operations/orderings with distinct Rt and Rt2 instead.
    for opcode,mn in ((0x19208000,"swpp"),(0x19201000,"ldclrp"),(0x19203000,"ldsetp")):
        for a in range(2):
            for r in range(2):
                yield opcode|(a<<23)|(r<<22)|(2<<16)|(1<<5)|3,mn+("a" if a else "")+("l" if r else "")
    # All named shareability / access domains; reserved options are not
    # silently substituted with SY. ISB uses its architecturally named SY.
    for crm in (1,2,3,5,6,7,9,10,11,13,14,15):
        for opcode,mn in ((0xd50330bf,"dmb"),(0xd503309f,"dsb")):
            yield opcode|(crm<<8),mn
    for w,mn in ((0x9ac20020,"subp"),(0xbac20020,"subps"),(0x9ac21020,"irg"),(0x9ac21420,"gmi")):
        yield w,mn


def layout_inventory(rows):
    chosen={}
    for word,mn in rows.items():
        n=int(word,16); f=form(n,mn)
        if f and not restricted(n,f): chosen[word]=f
    for n,mn in synthetic():
        w=f"{n:08x}"
        f=form(n,rows.get(w,mn))
        if not f or restricted(n,f): raise ValueError(f"invalid generated memory operand: {w}")
        chosen[w]=f
    return chosen,set(chosen)&rows.keys()


def pending_words(path=None):
    # Exact raw words deferred after the completed three-mode matrix. Their
    # fixture layout slots remain reserved, never dispatched or counted as
    # active tests. No mnemonic-wide exception or dynamic failure filtering.
    pending={}
    path=Path(path) if path is not None else Path(__file__).with_name("memory-pending.tsv")
    with path.open(encoding="utf-8",newline="") as file:
        reader=csv.DictReader(file,delimiter="\t")
        columns=["word","name","category","reason","observed_keys","modes","scope","run","layout_variants"]
        if reader.fieldnames!=columns:
            raise ValueError("invalid memory pending columns")
        for r in reader:
            word=r["word"]
            if (not re.fullmatch(r"[a-f0-9]{8}",word) or word in pending or
                    r["category"] not in CATEGORIES or r["scope"] not in ("corpus","synthetic") or
                    not r["reason"] or not r["run"].isdigit() or int(r["layout_variants"])<1 or
                    any(k!=word and not k.startswith(word+"-") for k in r["observed_keys"].split(",")) or
                    not set(r["modes"].split(","))<={"interpret-only","lite-translate-or-interpret","two-gear"}):
                raise ValueError(f"invalid memory pending row: {r}")
            pending[word]=r
    return pending


def pending_aux(path=None):
    path=Path(path) if path is not None else Path(__file__).with_name("memory-aux-pending.tsv")
    pending={}
    with path.open(encoding="utf-8",newline="") as file:
        reader=csv.DictReader(file,delimiter="\t")
        if reader.fieldnames!=["category","case","reason","run"]:
            raise ValueError("invalid auxiliary memory pending columns")
        for r in reader:
            key=(r["category"],r["case"])
            if (key in pending or key[0] not in CATEGORIES or
                    not re.fullmatch(r"[a-z0-9-]+",key[1]) or
                    not r["reason"] or not r["run"].isdigit()):
                raise ValueError(f"invalid auxiliary memory pending row: {r}")
            pending[key]=r
    return pending


def check_pending_baseline(current,baseline,label):
    additions=set(current)-set(baseline)
    if additions:
        raise ValueError(f"{label} pending list grew: {sorted(additions)}")


def compare_pending_baselines(words=None,aux=None):
    # Initial introduction has no base file yet. Once the list is committed,
    # subsequent PR/merge-group/push baselines may only remove identifiers.
    # Updating a recorded reason is allowed, adding a new pending key is not.
    if words is not None:
        current={w for w,r in pending_words().items() if r["scope"]=="synthetic"}
        baseline={w for w,r in pending_words(words).items() if r["scope"]=="synthetic"}
        check_pending_baseline(current,baseline,"synthetic memory words")
    if aux is not None:
        check_pending_baseline(pending_aux(),pending_aux(aux),"auxiliary memory scenarios")


def inventory(rows):
    chosen,original=layout_inventory(rows)
    pending=pending_words()
    for word,r in pending.items():
        f=chosen.get(word)
        if (f is None or f.name!=r["name"] or f.category!=r["category"] or
                (word in original)!=(r["scope"]=="corpus")):
            raise ValueError(f"memory pending row no longer describes the original fixture: {word}")
    active={w:f for w,f in chosen.items() if w not in pending}
    return active,original-pending.keys()


def entries(selected,category):
    # Put a supported test first to keep wrong-answer mutation reproducible.
    anchor={"mem-offset":"b9400020","mem-index":"f8408c20","mem-pair":"a9400820",
            "mem-structure":"4c407020","mem-exclusive":"c85f7c20","mem-lse":"f8e20023",
            "mem-order":"d5033bbf"}[category]
    for word in sorted(selected,key=lambda k:(k!=anchor,k)):
        f=selected[word]; n=int(word,16)
        # A standalone exclusive store is a *failure* case, deliberately
        # clearing the monitor before each query (never inherit a warmup).
        chain={"before":["clrex"]} if f.category=="mem-exclusive" else False
        if f.name in ("ldraa","ldrab"):
            # Use only valid addresses signed by this process through the ISA.
            # When the original base is unchanged, verify it again with the
            # matching AUT instruction so process-specific PAC bits are not
            # compared across unrelated native, QEMU, and guest processes.
            rn=n>>5&31; rt=n&31; suffix="a" if f.name=="ldraa" else "b"
            r=rn if rn!=31 else next(i for i in range(8,29) if i!=rt)
            pre=[".arch armv8.3-a"]+([f"mov x{r},sp"] if rn==31 else [])
            pre+=[f"pacdz{suffix} x{r}"]
            if rn==31: pre += [f"mov sp,x{r}",f"mov x{r},xzr"]
            post=[]
            if not (n>>11&1) and (rt!=rn or rn==31):
                if rn==31: post += [f"mov x{r},sp"]
                post += [f"autdz{suffix} x{r}"]
                if rn==31: post += [f"mov sp,x{r}",f"mov x{r},xzr"]
            chain={"before":pre,"after":[".arch armv8.3-a",*post],"setup_may_sigill":True}
        if MOPS.fullmatch(f.name):
            # One architecturally required adjacent P/M/E triple, with the
            # original word (including options and registers) at its own PC.
            # Do not attribute a companion's SIGILL to the selected word.
            shift=22 if f.name.startswith("cpy") else 14
            phase=(n>>shift)&3
            if phase>2: raise ValueError("invalid MOPS phase: "+word)
            triple=[f".inst 0x{((n&~(3<<shift))|(j<<shift)):08x}" for j in range(3)]
            chain={"leading":triple[:phase],"after":triple[phase+1:],
                   "mops":True,"setup_may_sigill":True}
        if f.name=="rprfm":
            b="sp" if (n>>5&31)==31 else f"x{n>>5&31}"
            dest=next(k for k in range(24,30) if k not in (n>>5&31,n>>16&31))
            chain={"after":[f"ldr x{dest},[{b}]"]}
        yield word,word,chain
        # The dependent consuming instruction follows the probed word in the
        # same basic block (not a second process/query). Verify every changed
        # register, the arena and the canaries using the same fixed ELF.
        consumers={
            "b9400020":["eor x25,x25,x0"],                    # LDR W0
            "f8408c20":["ldr x24,[x1]","eor x25,x24,x0"],    # writeback base
            "a9400820":["add x25,x0,x2"],                     # LDP
            "4c407020":["eor v25.16b,v25.16b,v0.16b"],        # structure result
            "c85f7c20":["eor x25,x25,x0","clrex"],           # exclusive load
            "f8e20023":["ldr x24,[x1]","eor x25,x24,x3"],    # LDADDAL old + new
            "d5033bbf":["ldr x25,[x1]"],                     # after DMB ISH
        }
        if word in consumers:
            yield word+"-consumer",word,{"after":consumers[word]}
        if f.name.startswith("st") and f.category=="mem-exclusive":
            rn=n>>5&31; b="sp" if rn==31 else f"x{rn}"
            pair=f.name.endswith("p"); z=n>>30
            zr="xzr" if z==3 else "wzr"
            suff=("b","h","","")[z]
            scratch=next(i for i in range(8,29) if i not in (rn,n&31,n>>10&31,n>>16&31))
            monitor=(f"ldxp {zr},{'x' if z==3 else 'w'}{scratch},[{b}]" if pair else
                     f"ldxr{suff} {zr},[{b}]")
            # A matching monitor is allowed to be lost on preemption. This is
            # one bounded architectural LL/SC operation, not a harness retry:
            # do not rerun cases, never retry clear/other-page, and leave the
            # final result visible if 128 reservations all fail.
            used={scratch,rn,n&31,n>>10&31,n>>16&31}
            counter,tmp,tmp2=[i for i in range(8,29) if i not in used][:3]
            rs=n>>16&31; rt=n&31; rt2=n>>10&31
            code=[f"mov w{counter},#128",f"reserve_{word}:",monitor]
            label=f"out_{word}"; outside=[]
            if rs!=31:
                outside.append(f"cbz w{rs},{label}")
            else:
                # The status is discarded. The setup seeds each target byte
                # with the complement of the source; success can only be
                # observed through the resulting bytes. These comparisons
                # leave NZCV unchanged, including on the failed attempt.
                width=1<<z
                prefix="x" if width==8 else "w"
                def reg(num): return prefix+("zr" if num==31 else str(num))
                if pair:
                    outside.append(f"ldp {reg(tmp)},{reg(tmp2)},[{b}]")
                else:
                    outside.append(f"ldr{suff} {reg(tmp)},[{b}]")
                outside.append(f"eor {reg(tmp)},{reg(tmp)},{reg(rt)}")
                if width<4: outside.append(f"and w{tmp},w{tmp},#{(1<<(8*width))-1}")
                if pair:
                    outside.extend([f"eor {reg(tmp2)},{reg(tmp2)},{reg(rt2)}",
                                    f"orr {reg(tmp)},{reg(tmp)},{reg(tmp2)}"])
                outside.append(f"cbz {reg(tmp)},{label}")
            outside.extend([f"sub w{counter},w{counter},#1",f"cbnz w{counter},reserve_{word}",
                            label+":",f"mov w{counter},wzr"])
            if rs==31: outside.extend([f"mov w{tmp},wzr",f"mov w{tmp2},wzr"])
            yield word+"-matched",word,{"before":code,"outside":outside,"matched_store":True}
            yield word+"-cleared",word,{"before":[monitor,"clrex"]}
            # Separate mapped allocation well outside a 2KiB monitor granule.
            distinct=[f"adrp x{scratch},exclusive_other",
                      f"add x{scratch},x{scratch},:lo12:exclusive_other"]
            if pair:
                other=next(i for i in range(8,29) if i not in (scratch,rn,n&31,n>>10&31,n>>16&31))
                distinct+=[f"ldxp {zr},{'x' if z==3 else 'w'}{other},[x{scratch}]"]
            else: distinct+=[f"ldxr{suff} {zr},[x{scratch}]"]
            yield word+"-different",word,{"before":distinct}

def check_matched_store(entry,inputs,raw,symbols,layout):
    n=int(entry["word"],16); width=1<<(n>>30); rn=n>>5&31; rs=n>>16&31
    regs=(n&31,n>>10&31) if entry["form"].endswith("p") else (n&31,)
    for i,rec in enumerate(inputs):
        result=raw[i*layout.size:(i+1)*layout.size]
        def xreg(r):
            if r==31: return bytes(8)
            off=layout[f"X{r}"];return rec[off:off+8]
        base=layout["SP" if rn==31 else f"X{rn}"]
        addr=int.from_bytes(rec[base:base+8],"little")
        off=layout["pre_guard"]+addr-symbols["data_arena"]
        data=b"".join(xreg(r)[:width] for r in regs)
        if rs!=31 and result[layout[f"X{rs}"]:layout[f"X{rs}"]+8]!=bytes(8):
            raise ValueError(f"{entry['key']} input {i}: matched store never obtained success after 128 reservations")
        if not layout["memory"]<=off<=layout["post_guard"]-len(data):
            raise ValueError(f"{entry['key']} input {i}: matched store not inside arena")
        if result[off:off+len(data)]!=data:
            raise ValueError(f"{entry['key']} input {i}: matched store expected {data.hex()}, observed {result[off:off+len(data)].hex()}")
        before=layout["pre_guard"]; end=layout.size
        if result[before:off]!=rec[before:off] or result[off+len(data):end]!=rec[off+len(data):end]:
            raise ValueError(f"{entry['key']} input {i}: matched store changed another byte")


def mops_result(entry,inputs,raw,symbols,layout,reference):
    """Check P/M/E independently; record the implementation's A/B choice."""
    n=int(entry["word"],16); d,s,c=n&31,n>>16&31,n>>5&31
    mem=layout["memory"]; arena=symbols["data_arena"]+16
    out=bytearray(raw); options=[]
    if len(raw)!=len(inputs)*layout.size: raise ValueError("short MOPS capture")
    for j,input_record in enumerate(inputs):
        at=j*layout.size; flags_off=at+layout["NZCV"]
        flags=int.from_bytes(out[flags_off:flags_off+8],"little")
        options.append("B" if flags&(1<<29) else "A")
        # For a forced forward copy or set, C is the architecturally allowed
        # implementation selector. Keep all other bits, addresses and bytes.
        out[flags_off:flags_off+8]=(flags&~(1<<29)).to_bytes(8,"little")
        if not reference: continue
        def get(r):
            off=layout[f"X{r}"];return int.from_bytes(input_record[off:off+8],"little")
        def put(r,value):
            off=layout[f"X{r}"];expected[off:off+8]=value.to_bytes(8,"little")
        expected=bytearray(input_record); size=get(c); dest=get(d)-arena
        if not 0<size<=96 or not 0<=dest<=256-size: raise ValueError("MOPS destination outside measured arena")
        if entry["form"].startswith("cpy"):
            src=get(s)-arena
            if not dest<src<dest+size or src+size>256: raise ValueError("MOPS copy direction not constrained")
            expected[mem+dest:mem+dest+size]=input_record[mem+src:mem+src+size]
            put(s,get(s)+size)
        else:
            expected[mem+dest:mem+dest+size]=bytes([get(s)&255])*size
        put(d,get(d)+size);put(c,0)
        expected[layout["NZCV"]:layout["NZCV"]+8]=bytes(8)
        got=out[at:at+layout.size]
        if got!=expected:
            offset=next(i for i,(a,b) in enumerate(zip(got,expected)) if a!=b)
            raise ValueError(f"{entry['key']} input {j}: MOPS expected {layout.field(offset)} byte {offset}={expected[offset]:02x}, got {got[offset]:02x}")
    return bytes(out),options


def negative_offsets(entry,layout):
    # First fixed input starts at byte 32. Isolate each mutation: the full
    # state comparator must name exactly one affected field, not just fail.
    yield "leading sentinel",layout["pre_guard"]+15,0x80,"pre_guard"
    yield "arena byte",layout["memory"]+32,0x04,"memory"
    yield "trailing sentinel",layout["post_guard"],0x40,"post_guard"
    rn=(int(entry["word"],16)>>5)&31
    base="SP" if rn==31 else f"X{rn}"
    if base!="X0":
        yield "base/writeback",layout[base],0x08,base
    if entry["form"]=="ld1":
        yield "structure high lane",layout["V0"]+15,0x80,"V0"


def access_width(n,mn):
    # Scalar B/H/W/X; SIMD/FP transfer Qt encodes size==0 and opc<1>==1.
    if n>>26&1 and n>>30==0 and n>>23&1: return 16
    return 1<<(n>>30)

def seeds(entry,seed,stack,weekly,symbols,layout):
    n=int(entry["word"],16); mn=entry["form"]
    f=form(n,mn); rn=n>>5&31; rm=n>>16&31
    arena=symbols["data_arena"]+16
    if arena%65536!=65408: raise ValueError(f"unverified cross-page arena address: {arena:#x}")
    memoff=layout["memory"]; out=[]
    atomic=f.category in ("mem-exclusive","mem-lse","mem-order") and mn not in BARRIERS|TAGMEM|TAGPTR
    simd=bool(n>>26&1)
    sz=n>>30; width=1<<sz
    pair=mn in PAIR
    if mn in ("prfm","prfum"): width=8
    elif mn in LSUI_PAIR: width=16 if simd else 8
    elif mn in LSE128: width=16
    elif mn=="stilp" or LSUI_RMW.fullmatch(mn): width=4<<(n>>30&1)
    elif pair: width=(4<<sz) if simd else (4 if sz<=1 else 8)
    elif f.category=="mem-structure": width=16 if n>>30&1 else 8
    elif simd and sz==0 and n>>23&1: width=16
    if CAS.fullmatch(mn) and mn.startswith("casp"): width=4<<sz
    span=2*width if pair or mn=="stilp" or (atomic and (mn.endswith("xp") or mn.startswith("casp"))) else width
    if f.category=="mem-structure": span=64  # maximum 4 x 16; the entire area is captured
    literal=n&0x3b000000==0x18000000
    rng=random.Random(seed^n)
    for i,pos in enumerate([32,65,79,127,128,160]+([rng.randrange(16,177) for _ in range(8)] if weekly else [])):
        blob=bytearray(layout.size)
        def put(key,value):
            off,size=layout.offset[key]
            blob[off:off+size]=(value% (1<<(8*size))).to_bytes(size,"little")
        def get(r):
            if r==31: return 0
            return int.from_bytes(blob[layout[f"X{r}"]:layout[f"X{r}"]+8],"little")
        # Values at each byte and each register are distinct across fixed
        # cases (byte order, sign extension, partial writes and blind stores).
        fixed=random.Random(137+n+i)
        edges=(0,(1<<64)-1,1<<63,(1<<63)-1,0x80000000,0x7fffffff)
        for r in range(31): put(f"X{r}",edges[(r+i)%6] if i<2 else fixed.getrandbits(64))
        for r in range(32): put(f"V{r}",fixed.getrandbits(128))
        put("SP",stack);put("NZCV",(i%16)<<28);put("FPSR",((i%2)<<27)|(i%32))
        put("FPCR",(i%4)<<22)
        for k in range(288): blob[layout["pre_guard"]+k]=(k*71+17+13*i)%256
        if MOPS.fullmatch(mn):
            # dst < src and the regions overlap: Arm mandates the forward
            # direction rather than an implementation-defined choice. The
            # six lengths and destinations include the real page boundary.
            dest=(112,80,96,64,32,48)[i%6]; length=16*(i%6+1)
            put(f"X{n&31}",arena+dest);put(f"X{rn}",length)
            put(f"X{rm}",arena+dest+8 if mn.startswith("cpy") else (0,0x55,0xfc,0xc3,0x80,0xff)[i%6])
        elif mn in TAGPTR:
            # Register-only pointer arithmetic: top-byte tags are operands,
            # never memory addresses. Keep IRG's choice deterministic by
            # excluding all tags but zero; the PROT_MTE auxiliary case checks
            # explicit nonzero tags with Linux's tag mask enabled.
            if rn!=31: put(f"X{rn}",(arena+64)|((i+1)<<56))
            if mn in ("subp","subps") and rm!=31:
                # A difference of -32, 0, 4, -4 and 16 with different tags, and one
                # address with bit 55 set, which both operands extend into the tag.
                other=(arena+96,arena+64,arena+60,arena+68,arena+48,arena+64+(1<<55))[i%6]
                put(f"X{rm}",other|((i+2)<<56))
            elif mn in ("gmi","irg") and rm!=31:
                put(f"X{rm}",0xfffe if mn=="irg" else (arena+96)|((i+2)<<56))
        elif mn=="rprfm":
            if rn==rm and rn!=31: raise ValueError("range metadata aliases base; needs a separate fixture")
            put("SP" if rn==31 else f"X{rn}",arena+64)
            if rm!=31: put(f"X{rm}",8)  # one contiguous eight-byte range
        elif entry.get("key")=="d5033bbf-consumer":
            put("X1",arena+32)
        elif not literal and mn not in BARRIERS:
            basekey="SP" if rn==31 else f"X{rn}"
            if atomic:
                align=span
                pos=pos//align*align
            disp=0; shared=False
            if mn in ("ldraa","ldrab"):
                disp=sx(((n>>22&1)<<9)|(n>>12&511),10)*8
            elif mn=="stilp": disp=0 if n>>12&1 else -2*width
            elif RCPC_UNSCALED.fullmatch(mn):
                width=access_width(n,mn);span=width;pos=pos//width*width
                disp=sx(n>>12&511,9)
            elif mn in TAGMEM:
                pos=(pos//16)*16
                span=32 if mn in ("st2g","stz2g") else 16
                if mn=="stgp": disp=0 if n>>23&3==1 else sx(n>>15&127,7)*16
                else: disp=0 if n>>10&3==1 else sx(n>>12&511,9)*16
            elif pair:
                disp=sx(n>>15&127,7)*width if n>>23&3!=1 else 0
            elif f.category in ("mem-offset","mem-index"):
                if n&0x3b000000==0x39000000:
                    disp=(n>>10&4095)*width
                elif n>>21&1:
                    opt=n>>13&7;shift=(width.bit_length()-1) if n>>12&1 else 0
                    if opt not in (2,3,6,7): raise ValueError(f"invalid extend {entry['word']}")
                    if rm!=31:
                        shared=rm==rn
                        if not shared:
                            minus=(i%2!=0 and opt in (6,7)); v=-3 if minus else 3
                            # Unsigned X shift register can wrap from a negative bit pattern.
                            if opt==3 and i%2: v=-3
                            put(f"X{rm}",((0xace1babe<<32)|(v&0xffffffff)) if opt in (2,6) else v)
                            disp=v<<shift
                        else:
                            divisor=1+(1<<shift)
                            pos+=(-(arena+pos))%divisor
                elif n>>10&3!=1: disp=sx(n>>12&511,9)
            # Struct post-index uses Rm for writeback, never as the EA.
            if f.category=="mem-structure" and n>>23&1 and rm!=31 and rm!=rn:
                put(f"X{rm}",(1,16,31,64)[i%4])
            if rn==31: pos+=(-(arena+pos-disp))%16
            target=arena+pos
            base=target//divisor if shared else target-disp
            put(basekey,base)
            if not (0<=pos and pos+span<=256):
                raise ValueError(f"memory request outside measured bytes: {entry['word']} {pos}+{span}")
            if entry.get("key","").endswith("-matched") and f.category=="mem-exclusive":
                # Never confuse a failing STXR WZR with an already equal
                # memory word. Read the actual aliased source register values.
                for part,r in enumerate((n&31,n>>10&31) if mn.endswith("p") else (n&31,)):
                    mask=(1<<(8*width))-1
                    start=memoff+pos+part*width
                    blob[start:start+width]=((~get(r))&mask).to_bytes(width,"little")
            if LSE.fullmatch(mn) or LSUI_RMW.fullmatch(mn) or mn in LSE128:
                # The input pair is selected by *operand role*, not register
                # number: signed/unsigned minimum and maximum select opposite
                # winners at the sign boundary, addition wraps at all-ones,
                # and the last two pairs exercise equal and alternating bits.
                bits=8*width; mask=(1<<bits)-1; sign=1<<(bits-1)
                pat=int.from_bytes(bytes([0x55])*width,"little")
                old,value=((mask,1),(0,mask),(sign-1,sign),
                           (sign,sign-1),(sign,sign),(pat,mask^pat))[i%6]
                half=8 if mn in LSE128 else width
                parts=(rm,n&31) if mn in LSE128 else (rm,)
                # LSE128 transfers Xs: Xt as a pair, preserving source and
                # address aliasing. Never replace a live base register.
                for part,r in enumerate(parts):
                    if r not in (31,rn):
                        op=(value>>(8*half*part)) & ((1<<(8*half))-1)
                        if half<8: op|=(0xace1babe12345678&~((1<<(8*half))-1))
                        put(f"X{r}",op)
                blob[memoff+pos:memoff+pos+width]=old.to_bytes(width,"little")
            if CAS.fullmatch(mn):
                # CAS checks both write and no-write, including zero-register
                # compares and aliasing between the address and expected value.
                paircas=mn.startswith("casp")
                old=get(rm)&((1<<(8*width))-1)
                if paircas: old|=(get((rm+1)&31)&((1<<(width*8))-1))<<(width*8)
                if i%2: old^=1
                blob[memoff+pos:memoff+pos+span]=old.to_bytes(span,"little")
        out.append(bytes(blob))
    return out
