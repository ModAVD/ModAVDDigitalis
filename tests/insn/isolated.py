# SPDX-License-Identifier: Apache-2.0
"""Words whose wrong translation may be a wrong jump, a signal or a hang.

Each word has a page of its own in a sparse static ELF, and each word runs in a
process of its own (isolated_run.py). Everything else in that page is a BRK and
the nearest other segment is more than 1 MiB away, the reach of CBZ/CBNZ. A word
executed as another branch therefore stops at one exact PC instead of running
whatever code happens to be there. Loaders may reserve the gaps with PROT_NONE,
so a wrong jump can report SEGV_ACCERR where the gap is empty in the file.
"""
import hashlib
import json
from pathlib import Path
import random
import re
import struct
import subprocess
from dataclasses import dataclass

CATEGORIES=("sys-isolated",)
HERE=Path(__file__).resolve().parent
MASK=(1<<64)-1
BLR_XZR=0xd63f03e0
DC_ZVA_X0=0xd50b7420
PAGE=0x1000
PROBE=0x800                 # offset in the page; CMPBR reaches +-0x400 from here
STRIDE=0x110000             # more than the +-1 MiB of CBZ/CBNZ plus a page
LAND,SITES,TEXT,DATA=0x50000000,0x50200000,0x56000000,0x57000000
CHUNK=80                    # the last site stays 1 MiB below TEXT, every B in reach
FILLER=0xd420f860           # BRK #0x7c3
ARENA_BLOCK=4096            # offset in the C arena of the block given to DC ZVA

HEAD=("kind","sig","code","pc","addr","sp","nzcv","fpsr","fpcr","pad")
NAMES=(*HEAD,*(f"x{i}" for i in range(31)),"fpsimd","v","dczid","zero_at","zero_len","dirtied")
RECORD=struct.Struct("<10Q31QQ512s4Q")
FALL,TAKEN,SIGNAL,LOOP=1,2,3,4


@dataclass(frozen=True)
class Form:
    name: str
    category: str


def compare_branch(n):
    """FEAT_CMPBR operands: (operand bits, immediate or None, condition), else None.

    Arm DDI0487 CB<cc> (register), CBB<cc>, CBH<cc> and CB<cc> (immediate);
    LLVM AArch64InstrFormats.td BaseCmpBranchRegister/BaseCmpBranchImmediate.
    """
    base,cc,size=n>>24&127,n>>21&7,n>>14&3
    if cc in (4,5): return None
    if base==0x74 and (size==0 or (size in (2,3) and not n>>31)):
        bits=(64 if n>>31 else 32) if size==0 else 8 if size==2 else 16
        return bits,None,("gt","ge","hi","hs",None,None,"eq","ne")[cc]
    if base==0x75 and not n&(1<<14):
        return 64 if n>>31 else 32,n>>15&63,("gt","lt","hi","lo",None,None,"eq","ne")[cc]
    return None


def displacement(n):
    field=n>>5&511
    return 4*(field-512 if field&256 else field)


def inventory(rows):
    out={}
    for word in rows:
        n=int(word,16)
        name=("cmpbr" if compare_branch(n) else "blr-xzr" if n==BLR_XZR else
              "dc-zva" if n==DC_ZVA_X0 else None)
        if name: out[word]=Form(name,CATEGORIES[0])
    return out,rows.keys() & out.keys()


def entries(subset,category):
    return [(w,w,False) for w in sorted(subset)]


def signed(v,bits):
    return v-(1<<bits) if v>>(bits-1)&1 else v


def pack(values):
    return RECORD.pack(*(values.get(name,b"" if name=="v" else 0) for name in NAMES))


def unpack(blob):
    return dict(zip(NAMES,RECORD.unpack(blob),strict=True))


def base_state(n,case):
    rng=random.Random(n<<8|case)
    state={f"x{r}":rng.getrandbits(64) for r in range(31)}
    state.update(v=rng.randbytes(512),nzcv=((5*case+3)%16)<<28,fpcr=(case%4)<<22,
                 fpsr=(7*case&31)|(case&1)<<27)
    return rng,state


def states(entry,symbols):
    """The fixed inputs of one word: [(digest, record bytes)]. Every seed runs the same ones."""
    n=int(entry["word"],16); result=[]
    operands=compare_branch(n)
    for case in range(8 if operands else 2):
        rng,state=base_state(n,case)
        if operands:
            bits,imm,_=operands; mask=(1<<bits)-1; sign=1<<(bits-1)
            rm,rt=n>>16&31,n&31
            if imm is None:
                rhs=(5,5,5,5,5,0,sign,mask)[case]
            else:
                rhs=imm
            lhs=(rhs,rhs+1,rhs-1,sign,0,0,5,mask)[case]&mask
            # Cases 4 and 5 give a zero Rt in every width. The others carry
            # unrelated bits above the compared width, which must not matter.
            high=0 if case in (4,5) else rng.getrandbits(64)&~mask&MASK
            if imm is None and rm!=31: state[f"x{rm}"]=(rng.getrandbits(64)&~mask&MASK)|rhs
            if rt!=31: state[f"x{rt}"]=high|lhs
        digest=hashlib.sha256(pack(state)).hexdigest()[:16]
        # Fixture addresses are not part of the input identity.
        state["sp"]=symbols["test_stack"]+8192
        if n==DC_ZVA_X0: state["x0"]=symbols["arena"]+ARENA_BLOCK+24*case
        result.append((digest,pack(state)))
    return result


def warm_state(entry,symbols):
    """An input for the unmeasured warm-up, or None if every call ends in a signal.

    Leaving a signal handler thousands of times is a different test. So warm a
    CMPBR word with an input that also returns when it is executed as CBZ/CBNZ:
    those fall through on a nonzero and on a zero Rt respectively.
    """
    n=int(entry["word"],16)
    if n==BLR_XZR: return None
    state=unpack(states(entry,symbols)[0][1])
    if compare_branch(n):
        nonzero=not n>>24&1
        if n&31!=31: state[f"x{n&31}"]=int(nonzero)
        elif nonzero: return None
    return pack(state)


def relative(value,pc):
    if value==0: return "0x0"
    delta=value-pc
    return f"pc{delta:+#x}" if abs(delta)<=0x200000 else hex(value)


def line(end,changes=(),memory=()):
    return " ".join((end,*(changes or ("state=same",)),*memory))


def arena_text(n,frame):
    if n!=DC_ZVA_X0 and not frame["zero_len"] and not frame["dirtied"]: return ()
    size=(f"dczid={frame['dczid']:#x}",) if n==DC_ZVA_X0 else ()
    return (*size,f"zeroed={frame['zero_at']}+{frame['zero_len']}",f"dirtied={frame['dirtied']}")


def outcome(entry,given,seen):
    """One canonical line: how the word ended and every register or byte that changed."""
    n,pc=int(entry["word"],16),entry["pc"]
    before,after=unpack(given),unpack(seen)
    if after["kind"]==FALL: end="fall"
    elif after["kind"]==TAKEN: end="taken"
    elif after["kind"]==SIGNAL:
        end=(f"sig={after['sig']} code={signed(after['code'],64)} pc={relative(after['pc'],pc)} "
             f"addr={relative(after['addr'],pc)}")
    elif after["kind"]==LOOP: end=f"loop pc={relative(after['pc'],pc)}"
    else: raise ValueError(f"invalid result kind {after['kind']}")
    changes=[f"X{r}={relative(after[f'x{r}'],pc)}" for r in range(31) if before[f"x{r}"]!=after[f"x{r}"]]
    if after["sp"]!=before["sp"]: changes.append(f"SP={after['sp']-before['sp']:+d}")
    if after["nzcv"]!=before["nzcv"]: changes.append(f"NZCV={after['nzcv']>>28:#x}")
    if after["kind"] in (SIGNAL,LOOP) and not after["fpsimd"]:
        changes.append("fpsimd=missing")
    else:
        changes += [f"{name.upper()}={after[name]:#x}" for name in ("fpsr","fpcr") if after[name]!=before[name]]
        changes += [f"V{i}={after['v'][16*i:16*i+16].hex()}" for i in range(32)
                    if after["v"][16*i:16*i+16]!=before["v"][16*i:16*i+16]]
    return line(end,changes,arena_text(n,after))


UNDEFINED="sig=4 code=1 pc=pc+0x0 addr=pc+0x0"


def expected(entry,given,seen=None):
    """The architectural answer. No reference or guest result is used for it,
    except that DC ZVA is judged by the DCZID_EL0 the same process has read.
    A prohibited DC ZVA is the one deliberate difference from the architecture:
    the translator zeroes 64 bytes instead of raising SIGILL (README.md)."""
    n=int(entry["word"],16); before=unpack(given)
    if n==BLR_XZR: return line("sig=11 code=1 pc=0x0 addr=0x0",("X30=pc+0x4",))
    if n==DC_ZVA_X0:
        if seen is None: return "no DCZID_EL0 from this process"
        dczid=unpack(seen)["dczid"]
        size=64 if dczid&16 else 4<<(dczid&15)
        return line("fall",(),(f"dczid={dczid:#x}",f"zeroed={ARENA_BLOCK}+{size}","dirtied=0"))
    operands=compare_branch(n)
    if operands is None: raise ValueError(f"no model for {entry['word']}")
    bits,imm,cc=operands
    value=lambda r: (before[f"x{r}"] if r!=31 else 0)&((1<<bits)-1)
    x=value(n&31); y=value(n>>16&31) if imm is None else imm
    sx,sy=signed(x,bits),signed(y,bits)
    taken={"gt":sx>sy,"ge":sx>=sy,"lt":sx<sy,"hi":x>y,"hs":x>=y,"lo":x<y,"eq":x==y,"ne":x!=y}[cc]
    if not taken or displacement(n)==4: return line("fall")
    return line("taken" if displacement(n) else "loop pc=pc+0x0")


def assembly(items):
    at={name:8*i for i,name in enumerate((*HEAD,*(f"x{i}" for i in range(31))))}; at["v"]=336
    pair=lambda op,base: [f"{op} x{i},x{i+1},[{base},#{at[f'x{i}']}]" for i in range(0,30,2)]
    vectors=lambda op,base: [f"{op} q{i},q{i+1},[{base},#{at['v']+16*i}]" for i in range(0,32,2)]
    adr=lambda reg,name: [f"adrp {reg},{name}",f"add {reg},{reg},:lo12:{name}"]
    kept=[(19+2*i,16*i) for i in range(6)]
    out=[".text",".global _start,enter,back","_start:",*adr("x0","main_stack"),"add x0,x0,#16,lsl #12",
         "mov sp,x0","mov x29,#0","mov x30,#0","b run",
         "enter:",*adr("x9","saved"),*(f"stp x{r},x{r+1},[x9,#{o}]" for r,o in kept),
         "mov x10,sp","str x10,[x9,#96]","br x0",
         "back:",*adr("x9","saved"),*(f"ldp x{r},x{r+1},[x9,#{o}]" for r,o in kept),
         "ldr x10,[x9,#96]","mov sp,x10","ret"]
    for i in range(len(items)):
        # The entry is above every site, so its last jump goes backward and
        # the measured word stays the start of its own translated region.
        out += [".balign 16",f"start_{i}:",*adr("x30","given")]
        for name in ("nzcv","fpsr","fpcr"): out += [f"ldr x0,[x30,#{at[name]}]",f"msr {name},x0"]
        out += [f"ldr x0,[x30,#{at['sp']}]","mov sp,x0",*vectors("ldp","x30"),*pair("ldp","x30"),
                f"ldr x30,[x30,#{at['x30']}]",f"b probe_{i}"]
    # The landings are below every site for the same reason. X30 goes through
    # TPIDR_EL0; this program has no thread-local storage.
    out += ['.section .land,"ax",@progbits']
    for name,kind in (("land_fall",FALL),("land_taken",TAKEN)):
        out += [f"{name}:","msr tpidr_el0,x30",*adr("x30","seen"),f"str x0,[x30,#{at['x0']}]",
                f"mov x0,#{kind}","b land_store"]
    out += ["land_store:",f"str x0,[x30,#{at['kind']}]",f"ldr x0,[x30,#{at['x0']}]",*pair("stp","x30"),
            "mrs x0,tpidr_el0",f"str x0,[x30,#{at['x30']}]","mov x0,sp",f"str x0,[x30,#{at['sp']}]"]
    for name in ("nzcv","fpsr","fpcr"): out += [f"mrs x0,{name}",f"str x0,[x30,#{at[name]}]"]
    out += [*vectors("stp","x30"),"b back"]
    for i,(_,word,_) in enumerate(items):
        n=int(word,16)
        words={PROBE:[f".global probe_{i}",f"probe_{i}:",f".inst 0x{word}"],PROBE+4:["b land_fall"]}
        distance=displacement(n) if compare_branch(n) else 0
        if distance not in (0,4): words[PROBE+distance]=["b land_taken"]
        out += [f'.section .site{i},"ax",@progbits',".balign 4096"]
        cursor=0
        for offset,lines in sorted(words.items()):
            if offset>cursor: out.append(f".fill {(offset-cursor)//4},4,{FILLER:#x}")
            out += lines; cursor=offset+4
        out.append(f".fill {(PAGE-cursor)//4},4,{FILLER:#x}")
    out += [".section .rodata",".balign 8",".global starts","starts:",
            *(f".quad start_{i}" for i in range(len(items))),
            ".data",".balign 8",".quad 0",".bss",".balign 16","saved: .skip 112",
            '.section .note.GNU-stack,"",%progbits']
    return "\n".join(out)+"\n"


def linker(count):
    if not 0<count<=CHUNK: raise ValueError("invalid number of isolated words")
    segments=[("land",LAND,".land : { *(.land) } :land",5)]
    segments += [(f"site{i}",SITES+i*STRIDE,f".site{i} : {{ *(.site{i}) }} :site{i}",5) for i in range(count)]
    segments += [("text",TEXT,".text : { *(.text .text.*) *(.rodata .rodata.*) } :text",5),
                 ("data",DATA,".data : { *(.data .data.*) } :data\n.bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) } :data",6)]
    lines=["ENTRY(_start)","PHDRS {","hdr PT_LOAD FILEHDR PHDRS FLAGS(4);",
           *(f"{name} PT_LOAD FLAGS({flags});" for name,_,_,flags in segments),
           "stack PT_GNU_STACK FLAGS(6);","}","SECTIONS {",
           ". = 0x48000000 + SIZEOF_HEADERS;",".hdr : { BYTE(0) } :hdr"]
    for _,at,section,_ in segments: lines += [f". = {at:#x};",section]
    return "\n".join([*lines,"/DISCARD/ : { *(.note.*) *(.comment) *(.eh_frame) *(.eh_frame_hdr) }","}"])+"\n"


def link(folder,name,items,original=(),prefix=""):
    """Build one static ELF. Return its manifest chunk after checking every raw word in place."""
    elf,src,script=folder/name,folder/(name+".s"),folder/(name+".ld")
    src.write_text(assembly(items)); script.write_text(linker(len(items)))
    subprocess.run([prefix+"gcc","-std=gnu11","-O2","-Wall","-Wextra","-ffreestanding","-nostdlib","-static",
                    "-no-pie","-fno-pie","-fno-stack-protector","-fno-asynchronous-unwind-tables",
                    "-fno-tree-loop-distribute-patterns","-mgeneral-regs-only","-mbranch-protection=none",
                    "-Wl,--build-id=none","-Wl,-z,max-page-size=4096","-Wl,-T,"+str(script),
                    f"-DNENT={len(items)}",f"-DRECORD={RECORD.size}","-o",str(elf),
                    str(HERE/"isolated.c"),str(src)],check=True)
    symbols={m[2]:int(m[1],16) for m in re.finditer(r"^([0-9a-f]+) \S (probe_\d+|arena|test_stack)$",
             subprocess.check_output([prefix+"nm",elf],text=True),re.M)}
    listing={int(m[1],16):(m[2],m[3].strip()) for m in re.finditer(r"^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+([^\n]+)",
             subprocess.check_output([prefix+"objdump","-d",elf],text=True),re.M)}
    records=[]
    for i,(key,word,_) in enumerate(items):
        pc=symbols[f"probe_{i}"]
        if pc!=SITES+i*STRIDE+PROBE or listing.get(pc,("",))[0]!=word:
            raise ValueError(f"{name}: {word} is not at its own site {pc:#x}: {listing.get(pc)}")
        records.append({"key":key,"word":word,"chain":False,"index":i,"pc":pc,"hot_pc":pc,"end_pc":pc+4,
                        "asm":listing[pc][1],"form":inventory({word:""})[0].get(word,Form("fixture","")).name,
                        "original":word in original})
    src.unlink(); script.unlink()
    return {"elf":name,"stack":0,"symbols":{k:symbols[k] for k in ("arena","test_stack")},"entries":records}


def build(folder,items,manifest,original):
    manifest["chunks"]=[link(folder,f"probe-{lo//CHUNK:03d}",items[lo:lo+CHUNK],original)
                        for lo in range(0,len(items),CHUNK)]
    (folder/"manifest.json").write_text(json.dumps(manifest,indent=2))
