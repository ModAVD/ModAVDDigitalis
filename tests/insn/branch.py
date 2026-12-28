# SPDX-License-Identifier: Apache-2.0
"""Control-flow fixtures. All executable destinations are owned by this static test ELF."""
from collections import defaultdict
from dataclasses import dataclass
import random
import flagchains
import branchflows
import branch_auth
import branch_zero

CATEGORIES=("branch-address", "branch-register", "branch-direct", "branch-cond", "branch-test", "branch-compare", "branch-auth", "branch-auth-pc", "branch-zero")
MASK=(1<<64)-1
PAGE=0x10000
CENTER=0x54000000


@dataclass(frozen=True)
class Form:
    name: str
    category: str


def decode(n):
    if n & 0xffc0001f == 0x5500001f and (n>>5&65535)>=12:
        return Form("retabsppc" if (n>>21)&1 else "retaasppc","branch-auth-pc")
    if n==0xd63f03e0:return Form("blr","branch-zero")  # BLR XZR must fault at unmapped address zero
    auth=branch_auth.kind(n)
    if auth:return Form(auth[0],"branch-auth")
    if n & 0x1f000000 == 0x10000000:
        return Form("adrp" if n>>31 else "adr","branch-address")
    for op, name in ((0xd61f0000,"br"),(0xd63f0000,"blr"),(0xd65f0000,"ret")):
        if n & 0xfffffc1f == op and (n>>5)&31 != 31:
            return Form(name,"branch-register")
    if n & 0x7c000000 == 0x14000000:
        return Form("bl" if n>>31 else "b","branch-direct")
    if n & 0xff000000 == 0x54000000:
        return Form("bc.cond" if n&16 else "b.cond","branch-cond")
    if n & 0x7e000000 == 0x34000000:
        return Form("cbnz" if n&(1<<24) else "cbz","branch-test")
    if n & 0x7e000000 == 0x36000000:
        return Form("tbnz" if n&(1<<24) else "tbz","branch-test")
    # FEAT_CMPBR: LLVM AArch64InstrFormats.td, BaseCmpBranch{Register,Immediate}.
    base=n>>24&127; cc=n>>21&7; sz=(n>>14)&3
    if cc in (0,1,2,3,6,7):
        if base==0x74 and (sz==0 or (not n>>31 and sz in (2,3))):
            return Form(("cb","reserved","cbb","cbh")[sz]+"-reg","branch-compare")
        if base==0x75 and not n&(1<<14):
            return Form("cb-imm","branch-compare")
    return None


def imm(n,form):
    if form.category=="branch-compare": return 5,9
    if form.category=="branch-direct": return 0,26
    if form.category=="branch-cond" or form.name in ("cbz","cbnz"): return 5,19
    if form.name in ("tbz","tbnz"): return 5,14
    return None


def distance(n,form):
    pos,width=imm(n,form)
    field=n>>pos & ((1<<width)-1)
    return 4*(field-(1<<width) if field & (1<<(width-1)) else field)


def inventory(rows):
    selected={}
    def add(n):
        form=decode(n)
        if form:
            zero=imm(n,form) and distance(n,form)==0
            selected[f"{n:08x}"]=Form(form.name,"branch-zero") if zero else form
    for word in rows: add(int(word,16))
    for op in (0x10000000,0x90000000):
        for d in (0,1,-1,-(1<<20),(1<<20)-1):
            unsigned=d&0x1fffff
            for rd in (0,30,31):
                add(op|((unsigned&3)<<29)|((unsigned>>2)<<5)|rd)
    for op in (0xd61f0000,0xd63f0000,0xd65f0000):
        for rn in range(31): add(op|(rn<<5))
    choices=[0x14000000,0x94000000]
    choices += [0x54000000|o|c for o in (0,16) for c in range(16)]
    choices += [0x34000003|sf|op for sf in (0,1<<31) for op in (0,1<<24)]
    choices += [0x36000003|((bit>>5)<<31)|((bit&31)<<19)|op for bit in range(64) for op in (0,1<<24)]
    for cc in (0,1,2,3,6,7):
        for size,sf in ((0,0),(0,1<<31),(2,0),(3,0)):
            for rm,rt in ((1,2),(2,2),(31,2),(2,31)):
                choices.append(sf|0x74000000|cc<<21|rm<<16|size<<14|rt)
        for sf in (0,1<<31):
            for value in (0,1,31,32,63):
                choices.append(sf|0x75000002|cc<<21|value<<15)
    # Zero in each opcode family, including every condition. Other signed
    # displacements and all field/operand combinations are tested below.
    for op in choices:
        f=decode(op)
        if f.name not in ("tbz","tbnz") or ((op>>19)&31) in (0,31):add(op)
    add(0x5520019f) # matched short RETABSPPC as well as both corpus RETAASPPC words
    for n in branch_auth.samples():add(n)
    for n in branchflows.WORDS.values():add(n)
    for op in choices:
        pos,width=imm(op,decode(op))
        for d in (-1,1,-8,8,-(1<<(width-1)),(1<<(width-1))-1):
            add(op|((d&((1<<width)-1))<<pos))
    return selected,rows.keys() & selected.keys()


def entries(subset,category):
    for w in sorted(subset): yield w,w,False
    for name,n in branchflows.WORDS.items():
        w=f"{n:08x}"
        if w in subset:yield f"{w}-topology-{name}",w,{"flow":name}
    if category=="branch-cond":
        for prod in flagchains.producers():
            for cc in range(16):
                # Eight instructions forward: two different real endpoints,
                # and the producer at PC-4 cannot alias either endpoint.
                w=f"{0x54000100|cc:08x}"
                if w not in subset: raise ValueError(f"{w}: no primary conditional word")
                yield f"{w}-producer-{prod:08x}",w,{"producer":prod}


def seeds(entry,seed,stack,weekly,symbols,layout):
    n=int(entry["word"],16); form=decode(n); ret=[]
    # Enumerate every NZCV bit pattern, and both outcomes of bit/zero tests.
    # Indirect targets alternate between two distinct mapped sentinels.
    for i in range(16+(32 if weekly else 2)):
        rng=random.Random((0xb83 if i<16 else seed)+i)
        buf=bytearray(rng.getrandbits(8) for _ in range(layout.size))
        def put(name,v):
            at,size=layout.offset[name]; buf[at:at+size]=v.to_bytes(size,"little")
        put("SP",stack);put("NZCV",(i%16)<<28);put("FPCR",(i%4)<<22);put("FPSR",i&31);put("padding",0)
        if form.category=="branch-auth":
            _,reg,_=branch_auth.kind(n);put(f"X{reg}",symbols["branch_land"+str(1+i%2)])
        if form.category=="branch-register":
            put(f"X{n>>5&31}",symbols["branch_land"+str(1+i%2)])
        if form.category=="branch-test" and (n&31)!=31:
            if form.name in ("cbz","cbnz"):
                lo=(0,1,0x80000000,0xffffffff)[i%4]
                hi=(0,0xffffffff,0x8abc1234,0x1)[(i//4)%4]
                put(f"X{n&31}",lo+(hi<<32))
            else:
                bit=((n>>31)<<5)|(n>>19&31)
                v=rng.getrandbits(64); put(f"X{n&31}",(v&~(1<<bit))|((i%2)<<bit))
        if form.category=="branch-compare":
            rm=n>>16&31; rt=n&31; bits=(64 if n>>31 else 32) if form.name.startswith("cb-") else (8 if form.name.startswith("cbb") else 16)
            mask=(1<<bits)-1; sign=1<<(bits-1)
            if form.name=="cb-imm":
                rhs=n>>15&63
            else:
                rhs=(0,1,sign,sign-1,mask,2,17,63)[(i//2)%8]
                if rm!=31: put(f"X{rm}",(rng.getrandbits(64)&~mask)|rhs)
                else: rhs=0
            lhs=(rhs,rhs+1,rhs-1,0,sign,sign-1,mask,1)[i%8]&mask
            if rt!=31: put(f"X{rt}",(rng.getrandbits(64)&~mask)|lhs)
        if isinstance(entry.get("chain"),dict) and "producer" in entry["chain"]:
            edges=(0,1,MASK,1<<63,(1<<63)-1,1<<31,(1<<31)-1,0xaaaaaaaaaaaaaaaa)
            put("X1",edges[i%8]);put("X2",edges[(i//2)%8])
        if isinstance(entry.get("chain"),dict) and "flow" in entry["chain"]:
            branchflows.inputs(entry["chain"]["flow"],entry["index"],i,put,symbols,layout)
        ret.append(bytes(buf))
    return ret


class Fixture:
    """Place exact corpus words and sentinels at fixed VMAs, without 128 MiB blobs.

    Group disjoint RX sites into actual host-page-sized segments. PT_LOADs and
    file offsets stay small even for the minimum/maximum imm26 displacements.
    Never map writable executable memory; no guest mapping is changed at runtime.
    """
    def __init__(self,items,heavy_only):
        self.items=items; self.pages=defaultdict(dict); self.used=set(); self.sites=[]
        self.auth=any(decode(int(w,16)).category.startswith('branch-auth') for _,w,_ in items)
        def zero(w):
            n=int(w,16);f=decode(n)
            return n==0xd63f03e0 or bool(imm(n,f) and distance(n,f)==0)
        self.zero=all(zero(w) for _,w,_ in items)
        if self.zero:return
        for ix,(key,word,chain) in enumerate(items):
            if (isinstance(chain,dict) and "flow" in chain) or decode(int(word,16)).category=="branch-auth-pc":
                self.sites.append(None);continue
            n=int(word,16); f=decode(n)
            d=distance(n,f) if imm(n,f) else None
            # Deliberately vary both sub-page bits for ADR/ADRP. Moving the
            # probe among slots cannot alter its raw immediate or return PC.
            pc=CENTER+ix*0x2000+(ix*28%0xc00)+0x200
            while True:
                addresses={pc-4,pc,pc+4}
                if d is not None: addresses.add(pc+d)
                if d==-4 and word in heavy_only:addresses.update((pc-12,pc-8))
                reserved=(0x4f000000,0x59000000)
                if (not addresses & self.used and
                        not any((at//PAGE*PAGE in reserved or 0x55000000<=at<0x55200000)
                                for at in addresses)): break
                pc+=0x80
            self.used.update(addresses); self.sites.append(pc)
            def place(at,lines):
                page=at//PAGE*PAGE
                if at in self.pages[page]: raise ValueError(f"colliding fixture word {at:x}")
                self.pages[page][at]=lines
            hot=word in heavy_only
            producer=chain.get("producer") if isinstance(chain,dict) else None
            if producer is not None:
                place(pc-4,[f".global hot_{ix}",f"hot_{ix}:",f".inst 0x{producer:08x}"])
            elif hot and d==-4:
                # Forward entry skips the real backwards landing stub. Require
                # the installed optimization to reach the original word, as
                # usual; if it cannot, report only this case instead of
                # aborting generation for the entire reference shard.
                place(pc-12,[f".global hot_{ix}",f"hot_{ix}:",".inst 0xaa1f03ff"])
                place(pc-8,[f"b probe_{ix}"])
            elif hot: place(pc-4,[f".global hot_{ix}",f"hot_{ix}:",".inst 0xaa1f03ff"])
            place(pc,[f".global probe_{ix}",f"probe_{ix}:",f".inst 0x{word}"])
            # end_N is inclusive-start/exclusive-end of the one measured word,
            # even on a taken branch; do not require a discontinuous region.
            def stub(at,mark):
                # One four-byte B at each landing PC preserves *all* GPRs/NZCV.
                # Multiple fixed-address bridges keep every B in imm26 range.
                bridge="lo" if at<CENTER else "hi"
                return f"b branch_{bridge}{mark}"
            mark=1 if d==4 else 0
            place(pc+4,[f".global end_{ix}",f"end_{ix}:",stub(pc+4,mark)])
            if d not in (None,4):
                place(pc+d,[stub(pc+d,1)])
    def start(self,ix,word,heavy_only):
        chain=self.items[ix][2]
        if decode(int(word,16)).category=="branch-auth-pc":return f"flow_authcall_{ix}"
        if isinstance(chain,dict) and "flow" in chain:return f"flow_start_{ix}"
        return f"hot_{ix}" if word in heavy_only or (isinstance(chain,dict) and "producer" in chain) else f"probe_{ix}"
    def prepare(self,ix,word,layout):return branch_auth.prepare(int(word,16),ix,layout) if self.auth else []
    def capture(self,layout):return branch_auth.capture(layout) if self.auth else []
    def assembly(self,layout):
        out=[".text"]
        # Keep true landing choice separate from architectural state. Preserve
        # X0/X30 (including BLR X30), every other register, and all flags.
        for marker in range(3):
            out += [f".global branch_land{marker}",f"branch_land{marker}:",
                    "msr tpidr_el0,x30","adrp x30,state","add x30,x30,:lo12:state",
                    f"str x0,[x30,#{layout['X0']}]",f"mov x0,#{marker}",
                    f"str x0,[x30,#{layout['padding']}]",f"ldr x0,[x30,#{layout['X0']}]",
                    "mrs x30,tpidr_el0","b capture"]
        for ix,(_,w,chain) in enumerate(self.items):
            if decode(int(w,16)).category=="branch-auth-pc":
                out += branch_auth.function(int(w,16),ix)
            if isinstance(chain,dict) and "flow" in chain:
                out += [".balign 16",*branchflows.body(chain["flow"],ix)]
        for side in ("lo","hi"):
            out += [f'.section .br{side},"ax",@progbits']
            for marker in range(3):
                out += [f"branch_{side}{marker}:",f"b branch_land{marker}"]
        for page,records in sorted(self.pages.items()):
            # Start at the lowest used address modulo page, not 64K of NOPs.
            first=min(records)
            out.append(f'.section .br{page:x},"ax",@progbits')
            for at,lines in sorted(records.items()):
                out += [f".org {at-first}",*lines]
        return "\n".join(out)+"\n"+(branch_auth.storage() if self.auth else "")
    def linker(self):
        # The two bridge VMAs are close enough for a single branch both from
        # the outermost landing and to the shared capture routine in .text.
        groups=[(".brlo",CENTER-0x05000000),(".brhi",CENTER+0x05000000)]
        groups += [(f".br{p:x}",min(r)) for p,r in sorted(self.pages.items())]
        segs=[("text",0x55000000,".text : { *(.text) *(.rodata) } :text",5),
              ("data",0x55100000,".data : { *(.data) } :data\n.bss (NOLOAD) : { *(.bss) } :data",6)]
        segs += [(f"br{i}",at,f"{name} : {{ *({name}) }} :br{i}",5)
                 for i,(name,at) in enumerate(groups)]
        segs.sort(key=lambda seg:seg[1])
        lines=["ENTRY(_start)","PHDRS {","hdr PT_LOAD FILEHDR PHDRS FLAGS(4);"]
        lines += [f"{name} PT_LOAD FLAGS({flags});" for name,_,_,flags in segs]
        lines += ["stack PT_GNU_STACK FLAGS(6);","}","SECTIONS {",
                  ". = 0x48000000 + SIZEOF_HEADERS;",".hdr : { BYTE(0) } :hdr"]
        for name,at,section,flags in segs:
            lines += [f". = 0x{at:x};",section]
        return "\n".join([*lines,"/DISCARD/ : { *(.note.GNU-stack) *(.comment) }","}"])+"\n"

def check_reference(entry,blobs,raw,layout,symbols):
    """Prove the fixture observed the intended edges, not just matching no-ops."""
    n=int(entry["word"],16); form=decode(n); pc=entry["pc"]
    def signed(v,width):
        return v-(1<<width) if v&(1<<(width-1)) else v
    for i,blob in enumerate(blobs):
        out=bytearray(blob)
        def get(name):
            off,size=layout.offset[name];return int.from_bytes(blob[off:off+size],"little")
        def put(name,value):
            off,size=layout.offset[name];out[off:off+size]=(value&MASK).to_bytes(size,"little")
        actual=raw[i*layout.size:(i+1)*layout.size]
        flow=entry["chain"].get("flow") if isinstance(entry.get("chain"),dict) else None
        if flow:
            branchflows.expected(flow,entry["index"],pc,i,get,put,symbols);mark=1
        elif n==0xd63f03e0:
            mark=2  # actual synchronous null-target fault, not fall-through or timer
        elif form.category=="branch-auth-pc":
            put("X30",symbols[f"flow_authret_{entry['index']}"]);mark=1
        elif form.category=="branch-address":
            imm21=((n>>5&0x7ffff)<<2)|(n>>29&3); disp=signed(imm21,21)
            address=pc+disp if form.name=="adr" else (pc&~4095)+4096*disp
            if (n&31)!=31: put(f"X{n&31}",address)
            mark=0
        elif form.category in ("branch-auth","branch-register"):
            reg=branch_auth.kind(n)[1] if form.category=="branch-auth" else (n>>5&31)
            target=get(f"X{reg}")
            destinations={symbols["branch_land"+str(j)]:j for j in (1,2)}
            mark=destinations[target]
        elif form.category=="branch-direct":
            mark=1
        elif form.category=="branch-cond":
            if isinstance(entry.get("chain"),dict) and "producer" in entry["chain"]:
                # Producer X0/NZCV semantics are independently covered by the
                # integer shards. Here their *actual* native/QEMU values must
                # select the right edge, and the complete unmasked record is
                # still compared across all three engines.
                for field in ("X0","NZCV"):
                    o,s=layout.offset[field];out[o:o+s]=actual[o:o+s]
                o,s=layout.offset["NZCV"];nzcv=int.from_bytes(out[o:o+s],"little")>>28
            else: nzcv=get("NZCV")>>28
            N,Z,C,V=(bool(nzcv&(1<<k)) for k in (3,2,1,0))
            cc=n&15; taken=(Z,C,N,V,C and not Z,N==V,N==V and not Z,True)[cc//2]
            if cc&1 and cc!=15: taken=not taken
            mark=int(taken or distance(n,form)==4)
        elif form.category=="branch-compare":
            bits=(64 if n>>31 else 32) if form.name.startswith("cb-") else (8 if form.name.startswith("cbb") else 16)
            value=lambda r: (get(f"X{r}") if r!=31 else 0)&((1<<bits)-1)
            x=value(n&31); immediate=form.name=="cb-imm"
            y=(n>>15&63) if immediate else value(n>>16&31)
            sx,sy=signed(x,bits),signed(y,bits)
            cond=(sx>sy,(sx<sy if immediate else sx>=sy),x>y,(x<y if immediate else x>=y),
                  False,False,x==y,x!=y)[n>>21&7]
            mark=int(cond or distance(n,form)==4)
        else:
            val=get(f"X{n&31}") if (n&31)!=31 else 0
            if form.name in ("cbz","cbnz"):
                val=val if n>>31 else val&0xffffffff
                taken=(val==0) if form.name=="cbz" else (val!=0)
            else:
                bit=((n>>31)<<5)|(n>>19&31)
                taken=bool(val&(1<<bit))==(form.name=="tbnz")
            mark=int(taken or distance(n,form)==4)
        if not flow and (form.name=="bl" or form.name.startswith("blr")): put("X30",pc+4)
        put("padding",mark)
        actual=raw[i*layout.size:(i+1)*layout.size]
        if bytes(out)!=actual:
            field=next((k for k,(off,sz) in layout.offset.items()
                        if out[off:off+sz]!=actual[off:off+sz]),"record")
            raise ValueError(f"{entry['key']} input {i}: reference {field} disagrees with landing/state invariant")
