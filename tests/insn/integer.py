# SPDX-License-Identifier: Apache-2.0
"""A64 scalar data-processing forms, with operand roles derived from encoding."""
from dataclasses import dataclass
import flagchains

CATEGORIES=("add-sub","logical","shift-bitfield","multiply-divide","conditional","move-crc-reverse")


@dataclass(frozen=True)
class Form:
    name: str
    category: str
    mask: int
    value: int
    fields: tuple[int,...]
    valid: object = lambda n: True
    sp_src: bool = False
    sp_dst: bool = False

    def matches(self,n):
        return n & self.mask == self.value and self.valid(n)

    def inputs(self,n):
        # fields are genuine source operands (movk/bfm also read the destination).
        roles=[(n >> shift)&31 for shift in self.fields if shift != 0
               or self.name in ("move-wide","bitfield")]
        if self.sp_src and n>>5&31==31:
            roles=[32 if r==31 and field==5 else r for r,field in zip(roles,[f for f in self.fields if f!=0])]
        return sorted(set(r for r in roles if r!=31))


def sf(n): return bool(n>>31)
def op(n): return n>>10&63
def imm(n): return n>>10&63
def width(n): return 64 if sf(n) else 32
def logical_imm_ok(n):
    nbit=n>>22&1; imms=n>>10&63
    if nbit and not sf(n):
        return False
    length=((nbit<<6)|((~imms)&63)).bit_length()-1
    return length>=1 and (imms&((1<<length)-1)) != (1<<length)-1
def mul_ok(n):
    code=n>>21&7
    return code==0 or (sf(n) and (code in (1,5) or (code in (2,6) and n>>10&31==31 and not n>>15&1)))
def bitfield_ok(n):
    return sf(n)==bool(n>>22&1) and n>>29&3!=3 and n>>16&63<width(n) and imm(n)<width(n)
def extract_ok(n):
    return sf(n)==bool(n>>22&1) and imm(n)<width(n)

FORMS=(
    Form("add-sub-imm","add-sub",0x1f800000,0x11000000,(0,5),sp_src=True,sp_dst=True),
    Form("add-sub-shifted","add-sub",0x1f200000,0x0b000000,(0,5,16),
         lambda n:n>>22&3!=3 and imm(n)<width(n)),
    Form("add-sub-extended","add-sub",0x1fe00000,0x0b200000,(0,5,16),
         lambda n:n>>10&7<=4,sp_src=True,sp_dst=True),
    Form("carry","add-sub",0x1fe0fc00,0x1a000000,(0,5,16)),
    Form("logical-shifted","logical",0x1f000000,0x0a000000,(0,5,16),
         lambda n:imm(n)<width(n)),
    Form("logical-imm","logical",0x1f800000,0x12000000,(0,5),logical_imm_ok,sp_dst=True),
    Form("bitfield","shift-bitfield",0x1f800000,0x13000000,(0,5),bitfield_ok),
    Form("extract","shift-bitfield",0x7fa00000,0x13800000,(0,5,16),extract_ok),
    Form("shift-reg","shift-bitfield",0x7fe0f000,0x1ac02000,(0,5,16)),
    Form("div","multiply-divide",0x7fe0f800,0x1ac00800,(0,5,16)),
    Form("multiply","multiply-divide",0x7f000000,0x1b000000,(0,5,10,16),mul_ok),
    Form("conditional-select","conditional",0x3fe00800,0x1a800000,(0,5,16)),
    Form("conditional-compare-reg","conditional",0x3fe00c10,0x3a400000,(5,16)),
    Form("conditional-compare-imm","conditional",0x3fe00c10,0x3a400800,(5,)),
    Form("move-wide","move-crc-reverse",0x1f800000,0x12800000,(0,),
         lambda n:n>>29&3!=1 and (sf(n) or n>>21&3<2)),
    Form("crc","move-crc-reverse",0x7fe0e000,0x1ac04000,(0,5,16),
         lambda n:op(n) in range(16,24) and sf(n)==(op(n) in (19,23))),
    Form("reverse-count","move-crc-reverse",0x7fff0000,0x5ac00000,(0,5),
         lambda n:op(n)<=5 and (sf(n) or op(n)!=3)),
)


def form_for(n):
    return next((f for f in FORMS if f.matches(n)),None)


def valid_variants(n,f):
    """Cover field endpoints and operand aliases without cartesian explosion."""
    for lo in f.fields:
        for reg in (0,1,30,31):
            x=(n&~(31<<lo))|reg<<lo
            if f.matches(x):
                yield x
    # Pairwise register aliasing.
    for a in f.fields:
        for b in f.fields:
            x=(n&~(31<<a))|((n>>b&31)<<a)
            if f.matches(x):
                yield x


def representatives():
    """Explicit architecture fields, including opcodes absent from harvested corpus."""
    for sf_bit in (0,1<<31):
        for opbits in (0,1<<29,1<<30,3<<29):
            for shift in (0,1,2,3):
                for amount in (0,1,31,32,63):
                    for base in (0x0b000000,0x0a000000):
                        yield sf_bit|base|opbits|shift<<22|amount<<10|2<<16|1<<5
            for imm12 in (0,1,0x7ff,0xfff):
                for shift in (0,1):
                    yield sf_bit|0x11000000|opbits|shift<<22|imm12<<10|1<<5
            for extend in range(8):
                for amount in (0,1,4):
                    yield sf_bit|0x0b200000|opbits|extend<<13|amount<<10|2<<16|1<<5
            yield sf_bit|0x1a000000|opbits|2<<16|1<<5
        for kind in range(4):
            for i in (0,1,31,32,63):
                for j in (0,1,31,32,63):
                    yield sf_bit|0x12000000|kind<<29|((1 if sf_bit else 0)<<22)|i<<16|j<<10|1<<5
                    yield sf_bit|0x13000000|kind<<29|((1 if sf_bit else 0)<<22)|i<<16|j<<10|1<<5
            for shift in range(4):
                for half in (0,1,0x8000,0xffff):
                    yield sf_bit|0x12800000|kind<<29|shift<<21|half<<5
        for shift in range(64 if sf_bit else 32):
            yield sf_bit|0x13800000|((1 if sf_bit else 0)<<22)|2<<16|shift<<10|1<<5
        for i in (2,3,8,9,10,11,16,17,18,19,20,21,22,23):
            yield sf_bit|0x1ac00000|i<<10|2<<16|1<<5
        for i in range(6):
            yield sf_bit|0x5ac00000|i<<10|1<<5
        for i in (0,1,2,5,6):
            for sub in (0,1):
                for accum in (3,31):
                    yield sf_bit|0x1b000000|i<<21|2<<16|sub<<15|accum<<10|1<<5
        for cond in range(16):
            for op1 in (0,1):
                for op2 in (0,1):
                    yield sf_bit|0x1a800000|op1<<30|2<<16|cond<<12|op2<<10|1<<5
                    for immflag in (0,1):
                        for flags in range(16):
                            yield sf_bit|0x3a400000|op1<<30|2<<16|cond<<12|immflag<<11|1<<5|flags


def inventory(rows):
    selected={word:form_for(int(word,16)) for word in rows}
    selected={word:f for word,f in selected.items() if f}
    original=set(selected)
    # Derive variants per distinct form + width from an already present word.
    exemplars={}
    for word,f in selected.items():
        key=(f.name,sf(int(word,16)))
        exemplars.setdefault(key,word)
    for word in exemplars.values():
        n=int(word,16)
        f=selected[word]
        for x in valid_variants(n,f):
            selected[f"{x:08x}"]=f
    for n in representatives():
        f=form_for(n)
        if f:
            selected[f"{n:08x}"]=f
    # Chain producers are also measured in isolation and inventoried.
    for n in flagchains.producers():
        f=form_for(n)
        if f is None:
            raise ValueError(f"unrecognized flag producer {n:08x}")
        selected[f"{n:08x}"]=f
    # Preserve the entire merged batch-one test set.
    for word in original:
        n=int(word,16)
        if n&0x7fe0fc00==0x0b000000:
            rd,rn,rm=n&31,n>>5&31,n>>16&31
            for d,a,b in ((rn,rn,rm),(rm,rn,rm),(rd,rn,rn),(31,rn,rm),(rd,31,rm)):
                x=n&~0x1f03ff|d|a<<5|b<<16
                selected[f"{x:08x}"]=form_for(x)
    return selected,original
