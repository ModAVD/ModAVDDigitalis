# SPDX-License-Identifier: Apache-2.0
"""Build a batched ELF containing independent instruction entries and a byte protocol."""
import argparse
import hashlib
import json
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))

from descriptors import CATEGORIES, inventory, entries as plan_entries, OWNERS, category_form, IRG_WORD, IRG_FRAME_KEY
from integer import form_for
import a9_memory
import word_lists

HERE=Path(__file__).resolve().parent
MODES=("interpret-only","lite-translate-or-interpret","two-gear")
MASK=(1<<64)-1
EDGE=(0,1,MASK,0x8000000000000000,0x7fffffffffffffff,0x80000000,
      0x7fffffff,0xffffffff,0x100000000,0xaaaaaaaaaaaaaaaa,
      0x5555555555555555,0x4000000000000000,0x7ffffffffffffffe)
MAX_CASES=256
# The entry now jumps backward to its own region; it cannot absorb the
# measured site's counter by following an already visited forward target.
# Drive the same fixed 12,288 calls at every site (not a per-case retry).
WARM_COUNT=12288


class Layout:
    def __init__(self):
        self.offset={}
        self.size=0
    def add(self,name,size,align):
        self.size=(self.size+align-1)//align*align
        self.offset[name]=(self.size,size)
        self.size+=size
    def __getitem__(self,name):
        return self.offset[name][0]
    def field(self,byte):
        return next((name for name,(offset,size) in self.offset.items() if offset<=byte<offset+size),"padding")

LAYOUT=Layout()
for i in range(31): LAYOUT.add(f"X{i}",8,8)
for name in ("SP","NZCV","FPSR","FPCR"): LAYOUT.add(name,8,8)
LAYOUT.add("padding",8,8)
for i in range(32): LAYOUT.add(f"V{i}",16,16)
LAYOUT.add("pre_guard",16,16)
LAYOUT.add("memory",256,16)
LAYOUT.add("post_guard",16,16)
RECORD=LAYOUT.size


def read_corpus(path,allow_empty=False):
    rows={}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"): continue
        key,value=line.split()
        if not re.fullmatch("[0-9a-f]{8}",key) or key in rows:
            raise ValueError(f"invalid or duplicate corpus key {key}")
        rows[key]=value
    if not rows and not allow_empty: raise ValueError("empty corpus")
    return rows


def read_unlisted(path):
    rows={}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):continue
        word,name,kind=line.split("\t")
        if not re.fullmatch("[0-9a-f]{8}",word) or word in rows:
            raise ValueError(f"invalid or duplicate unlisted wrong result {word}")
        rows[word]=(name,kind)
    return rows


def compare_unlisted(base,current,formal):
    removed=set(base)-set(current)
    unsupported=removed-formal
    if unsupported:
        raise ValueError("unlisted wrong-result rows removed without formal tests: "+", ".join(sorted(unsupported)))
    return removed


def inventory_check(rows,base,base_memory_pending=None,base_aux_pending=None,base_unlisted=None,base_lists=None):
    selected,original=inventory(rows)
    pending=read_corpus(HERE/"not-yet-tested.txt",allow_empty=True)
    missing={k:v for k,v in rows.items() if k not in original}
    listed=word_lists.not_tested()
    excluded=word_lists.scope(listed,"corpus"); synthetic=word_lists.scope(listed,"synthetic")
    covered={word:name for word,(name,_,_) in word_lists.elsewhere().items()}
    word_lists.check_partition(missing,pending,excluded,covered)
    if synthetic.keys()&(rows.keys()|selected.keys()|word_lists.deferred().keys()):
        raise ValueError("a generated word listed as not tested is in the corpus, scheduled or deferred")
    if base is not None:
        def before(name,read):
            path=base_lists/name if base_lists else None
            return read(path) if path and path.is_file() else {}
        old=before("not-tested.tsv",word_lists.not_tested)
        word_lists.check_transition(pending,read_corpus(base,allow_empty=True),excluded,word_lists.scope(old,"corpus"),
            covered,{word:row[0] for word,row in before("covered-elsewhere.tsv",word_lists.elsewhere).items()})
        word_lists.check_synthetic_transition(synthetic,word_lists.scope(old,"synthetic"),
                                              before("deferred-encodings.txt",word_lists.deferred))
        scenarios=word_lists.scope(listed,"scenario").keys()-word_lists.scope(old,"scenario").keys()
        open_scenarios={"/".join(key) for key in OWNERS["mem-order"].pending_aux(base_aux_pending)} if base_aux_pending else set()
        if scenarios-open_scenarios:
            raise ValueError(f"tested before, now not run here: {sorted(scenarios-open_scenarios)}")
    if base_memory_pending is not None or base_aux_pending is not None:
        mem=OWNERS.get("mem-offset")
        if mem is None:
            raise ValueError("memory descriptor missing despite baseline pending inventories")
        mem.compare_pending_baselines(base_memory_pending,base_aux_pending)
    if base_unlisted is not None:
        previous=read_unlisted(base_unlisted)
        current=read_unlisted(HERE/"known-wrong-unlisted.tsv")
        # A generated variant or a reserved layout slot cannot retire a raw
        # corpus error. Require the exact primary word in a formal plan.
        removed=set(previous)-set(current)
        categories={selected[word].category for word in removed if word in selected}
        formal={key for category in categories for key,word,_ in plan_entries(selected,category)
                if key==word and word in original and word in removed}
        compare_unlisted(previous,current,formal)
    return selected,original,pending


def seeds(word,seed,stack,weekly=False):
    n=int(word,16); f=form_for(n); roles=f.inputs(n)
    # 13 is prime: (a, b, a+b, a+2*b) forms a pairwise covering array
    # for any subset of up to four distinct source operands.
    combos=[(a,b) for a in range(len(EDGE)) for b in range(len(EDGE))]
    if len(roles)<2: combos=[(i,0) for i in range(len(EDGE))]+[(i%13,1) for i in range(16)]
    # Fixed targeted cases remain before seeded random cases, so weekly runs
    # never change the indices or inputs of a known fixed-value error.
    explicit=[]
    rn=n>>5&31; rm=n>>16&31
    if f.name=="carry" and rn!=rm and rn!=31 and rm!=31:
        bits=64 if n>>31 else 32
        sub=bool(n>>30&1)
        value=1<<(bits-1) if sub else (1<<(bits-1))-1
        explicit.append({f"X{rn}":value,f"X{rm}":0,"NZCV":0 if sub else 1<<29})
    if f.name=="shift-reg" and rm!=31:
        # Both 32-bit halves differ and both sign bits are set in the first
        # value, clear in the second: a wrong shift amount changes the result.
        values=(0x8edcba9892345671,0x7123456735792468) if rn not in (rm,31) else (None,)
        for value in values:
            for shift in (0,1,31,32,33,63,64,127):
                explicit.append({f"X{rm}":shift} if value is None else {f"X{rn}":value,f"X{rm}":shift})
    rng=random.Random(seed)
    blobs=[]
    fixed_count=len(combos)+len(explicit)
    for i,(a,b) in enumerate(combos+[(0,0)]*len(explicit)+[(0,0)]*(32 if weekly else 1)):
        fixed=i<fixed_count
        block=bytearray(RECORD)
        independent=random.Random(91052) if fixed else rng
        def put(name,value):
            off,size=LAYOUT.offset[name]
            block[off:off+size]=value.to_bytes(size,"little")
        for r in range(31): put(f"X{r}",independent.getrandbits(64))
        put("SP",stack)
        for role,coeff in zip(roles,((1,0),(0,1),(1,1),(1,2))):
            value=EDGE[(coeff[0]*a+coeff[1]*b)%13] if fixed else rng.getrandbits(64)
            put("SP" if role==32 else f"X{role}",value)
        put("NZCV",(i%16)<<28)
        put("FPSR",((i&1)<<27)|(i&0x1f))
        put("FPCR",(i%16)<<22)
        if len(combos)<=i<fixed_count:
            for name,value in explicit[i-len(combos)].items():
                put(name,value)
        for r in range(32): put(f"V{r}",independent.getrandbits(128))
        put("pre_guard",0x1199aaee2244bbff1234567890abcde0)
        put("post_guard",0x089abcdfe74562300119357394681357)
        # Shared fixed memory pattern compresses references but detects any writes.
        off,size=LAYOUT.offset["memory"]
        block[off:off+size]=bytes((k*71+17)%256 for k in range(size))
        blobs.append(bytes(block))
    return blobs


def entry_seeds(entry,meta,chunk):
    owner=OWNERS[meta["category"]]
    if owner.__name__=="integer":
        return seeds(entry["word"],meta["seed"],chunk["stack"],meta["weekly"])
    result=owner.seeds(entry,meta["seed"],chunk["stack"],meta["weekly"],chunk["symbols"],LAYOUT)
    if not 0<len(result)<=getattr(owner,"MAX_INPUTS",MAX_CASES) or any(len(b)!=RECORD for b in result):
        raise ValueError(f"{entry['key']}: invalid input record count or size")
    return result


def adr(reg,label):
    return [f"adrp {reg},{label}",f"add {reg},{reg},:lo12:{label}"]


def source(entries,heavy_only=frozenset(),literal_pattern=None,signal_receipt=False,memory_layout=False,fixture=None):
    # All control metadata lives in ordinary fixed objects. No tested stack
    # address is dereferenced. TPIDR_EL0 is used solely as an X30 scratch slot
    # after leaving the instruction region, then restored before service I/O.
    if getattr(fixture,"zero",False):
        import branch_zero
        return branch_zero.assembly(entries,heavy_only,LAYOUT)
    out=[".global _start",".global safe_stack",".text","_start:",*adr("x0","safe_stack"),"mov sp,x0",
         "mrs x0,tpidr_el0",*adr("x1","original_tls"),"str x0,[x1]",
         "service:","mov x0,#0",*adr("x1","header"),"mov x2,#24","bl read_exact",
         *adr("x9","header"),"ldr x0,[x9]","ldr x1,[x9,#8]","ldr x2,[x9,#16]",
         f"mov x3,#{len(entries)}","cmp x0,x3","b.hs failed",f"cmp x1,#{MAX_CASES}",
         "b.hi failed","cbz x1,failed",*adr("x3","entry_table"),"ldr x3,[x3,x0,lsl #3]",
         *adr("x4","meta"),"str x3,[x4]","str x1,[x4,#8]","str x2,[x4,#16]",
         *adr("x3","seed_buf"),"str x3,[x4,#24]",
         f"mov x2,#{RECORD}","mul x2,x1,x2","mov x0,#0","mov x1,x3","bl read_exact",
         "dispatch:",*adr("x30","meta"),"ldr x30,[x30]","br x30"]
    if getattr(fixture,"auth",False):
        pos=out.index("service:")+1
        out[pos:pos]=[*adr("x8","auth_seen"),"str xzr,[x8]"]
    sites_at=len(out)
    for ix,(key,word,chain) in enumerate(entries):
        out += [".balign 16"]
        start_label=f"probe_{ix}"
        if fixture is not None:
            start_label=fixture.start(ix,word,heavy_only)
        else:
            leading=chain.get("leading",[]) if isinstance(chain,dict) else []
            a9_index = memory_layout and key == word and word in a9_memory.INDEX
            if a9_index and chain:
                raise ValueError("A9 index target unexpectedly has additional measured instructions")
            if word in heavy_only or leading or a9_index:
                start_label=f"hot_{ix}"
                # ORR XZR,XZR,XZR changes no recorded architectural state and has
                # a lite translation, letting a hot region grow over a heavy-only
                # target such as CLS. The tested PC remains a separate symbol.
                out += [f".global {start_label}",f"{start_label}:"]
                if a9_index:
                    # Use the old alignment padding for two state-neutral translated
                    # instructions before the exact probe. The slot stays 16 bytes;
                    # unrelated absolute PCs and data addresses stay unchanged.
                    out.extend([".inst 0xaa1f03ff"] * 2)
                elif word in heavy_only:
                    out.append(".inst 0xaa1f03ff")
                out.extend(leading)
            out += [f".global probe_{ix}",f"probe_{ix}:",f".inst 0x{word}"]
            if isinstance(chain,dict):
                out.extend(chain.get("after",[]))
            elif isinstance(chain,(list,tuple)):
                out.extend(chain)
            elif chain:
                rd=int(word,16)&31
                if rd!=31:
                    out.append(f"eor x25,x25,x{rd}")
                out.append("adc x26,x26,x27")
            out += [f".global end_{ix}",f"end_{ix}:"]
            # Test-only bookkeeping after the measured block (e.g. the bounded
            # retry branch of a legal LL/SC operation), before capturing state.
            if isinstance(chain,dict): out.extend(chain.get("outside",[]))
            out += ["b capture"]
        out += [".balign 16","entry_"+str(ix)+":",*adr("x30","meta"),"ldr x30,[x30,#24]"]
        if fixture is not None and hasattr(fixture,"prepare"):out.extend(fixture.prepare(ix,word,LAYOUT))
        # Initialize scratch memory and its two canaries before loading guest V registers.
        out += adr("x29","data_arena")
        start=LAYOUT["pre_guard"]
        out.append(f"add x28,x30,#{start}")
        for off in range(0,LAYOUT.size-start,32):
            out += [f"ldp q0,q1,[x28,#{off}]",f"stp q0,q1,[x29,#{off}]"]
        for owner in set(OWNERS.values()):
            if hasattr(owner, "setup"): out.extend(owner.setup(word))
        for name in ("NZCV","FPSR","FPCR"):
            out += [f"ldr x0,[x30,#{LAYOUT[name]}]",f"msr {name.lower()},x0"]
        out += [f"ldr x0,[x30,#{LAYOUT['SP']}]","mov sp,x0"]
        for i in range(0,32,2): out.append(f"ldp q{i},q{i+1},[x30,#{LAYOUT[f'V{i}']}]")
        for i in range(0,30,2): out.append(f"ldp x{i},x{i+1},[x30,#{LAYOUT[f'X{i}']}]")
        # Entry follows its measured site. The jump is always backward, so
        # forward-region fusion cannot consume the test point's hot counter.
        out.append(f"ldr x30,[x30,#{LAYOUT['X30']}]")
        if isinstance(chain,dict): out.extend(chain.get("before",[]))
        for owner in set(OWNERS.values()):
            if hasattr(owner,"before_target"): out.extend(owner.before_target(word))
        out.append(f"b {start_label}")
    sites=out[sites_at:]
    del out[sites_at:]
    # Put capture below every target so no last forward branch can merge
    # into the TPIDR/syscall capture helper and force a lite fallback.
    out += ["capture:","msr tpidr_el0,x30",*adr("x30","state")]
    for i in range(0,30,2): out.append(f"stp x{i},x{i+1},[x30,#{LAYOUT[f'X{i}']}]")
    out += ["mrs x0,tpidr_el0",f"str x0,[x30,#{LAYOUT['X30']}]","mov x0,sp",
            f"str x0,[x30,#{LAYOUT['SP']}]"]
    for name in ("NZCV","FPSR","FPCR"):
        out += [f"mrs x0,{name.lower()}",f"str x0,[x30,#{LAYOUT[name]}]"]
    for i in range(0,32,2): out.append(f"stp q{i},q{i+1},[x30,#{LAYOUT[f'V{i}']}]")
    out+=adr("x29","data_arena")
    start=LAYOUT["pre_guard"]
    out.append(f"add x28,x30,#{start}")
    for off in range(0,LAYOUT.size-start,32):
        out += [f"ldp q0,q1,[x29,#{off}]",f"stp q0,q1,[x28,#{off}]"]
    if fixture is not None and hasattr(fixture,"capture"):out.extend(fixture.capture(LAYOUT))
    out += [*adr("x0","original_tls"),"ldr x0,[x0]","msr tpidr_el0,x0",
            *adr("x0","safe_stack"),"mov sp,x0",*adr("x9","meta"),"ldr x0,[x9,#16]",
            "cbz x0,report","sub x0,x0,#1","str x0,[x9,#16]","cbnz x0,dispatch",
            "mov x0,#1",*adr("x1","warm_byte"),"mov x2,#1","bl write_exact","b service",
            "report:","mov x0,#1",*adr("x1","state"),f"mov x2,#{RECORD}","bl write_exact",
            *adr("x9","meta"),"ldr x0,[x9,#8]","sub x0,x0,#1","str x0,[x9,#8]","cbz x0,service",
            "ldr x0,[x9,#24]",f"add x0,x0,#{RECORD}","str x0,[x9,#24]","b dispatch",
            "read_exact:","mov x12,x1","mov x13,x2","read_loop:","mov x0,#0","mov x1,x12",
            "mov x2,x13","mov x8,#63","svc #0","cmp x0,#0","b.eq eof","b.lt failed","add x12,x12,x0",
            "subs x13,x13,x0","b.ne read_loop","ret",
            "write_exact:","mov x12,x1","mov x13,x2","write_loop:","mov x0,#1","mov x1,x12",
            "mov x2,x13","mov x8,#64","svc #0","cmp x0,#0","b.le failed","add x12,x12,x0",
            "subs x13,x13,x0","b.ne write_loop","ret","failed:","mov x0,#1","b exit","eof:","mov x0,#0",
            "exit:","mov x8,#93","svc #0"]
    # Relocations of literal instructions are part of the issued encoding. Keep
    # the entire signed imm19:00 range inside our read-only executable segment,
    # even for the first/last probe. No candidate word is rewritten.
    literal=memory_layout and any(int(w,16)&0x3b000000==0x18000000 for _,w,_ in entries)
    if literal:
        if literal_pattern is None: raise ValueError("missing address-specific literal payload")
        lit=json.dumps(str(literal_pattern.resolve()))
        out += [".balign 16",f".incbin {lit},0,1048576"]
    out += sites
    if literal: out += [".balign 16",f".incbin {lit},1048576,1048592"]
    out += [".section .rodata",".balign 8","entry_table:"]
    out += [f".quad entry_{ix}" for ix in range(len(entries))]
    out += ['warm_byte: .ascii "W"',".data",".byte 0",".bss",".balign 16","header: .skip 24","meta: .skip 32",
            "original_tls: .skip 8",".balign 16",f"state: .skip {RECORD}",
            ]
    if memory_layout:
        # Only the memory batches use this larger/aligned mapping. Do not
        # relocate the already reviewed integer and FP fixtures.
        out += [".balign 65536",".skip 65392",f"data_arena: .skip {LAYOUT.size-start}",
                ".balign 4096",".skip 4096","exclusive_other: .skip 32"]
    else:
        out.append(f"data_arena: .skip {LAYOUT.size-start}")
    out += [f"seed_buf: .skip {RECORD*MAX_CASES}",
            ".balign 4096",".skip 8192","safe_stack:",'.section .note.GNU-stack,"",%progbits']
    if signal_receipt or fixture is not None:
        import sigill_protocol
        sigill_protocol.install(out,alternate_stack=memory_layout)
    return "\n".join(out)+"\n"+(fixture.assembly(LAYOUT) if fixture is not None else "")


def mops_prerequisites(entry,asm):
    chain=entry["chain"]
    if not isinstance(chain,dict) or not chain.get("mops"):
        return []
    leading=chain.get("leading",[])
    words={int(m[1],16):m[2] for m in re.finditer(r"^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+",asm,re.M)}
    sites=[]
    for i,op in enumerate(leading):
        match=re.fullmatch(r"\.inst 0x([0-9a-f]{8})",op)
        pc=entry["pc"]-4*(len(leading)-i)
        if not match or words.get(pc)!=match[1]:
            raise ValueError(f"{entry['key']}: prerequisite raw word/PC absent from actual ELF")
        sites.append({"pc":pc,"word":match[1]})
    return sites


def build(args):
    rows=read_corpus(args.corpus)
    selected,original,pending=inventory_check(rows,args.base_list,args.base_memory_pending,args.base_aux_pending,args.base_unlisted,args.base_lists)
    args.output.mkdir(parents=True,exist_ok=True)
    active_entries=plan_entries(selected,args.category)
    active_keys={k for k,_,_ in active_entries}
    memory_layout=args.category.startswith("mem-")
    # Keep the exact old ELF entry-table and address layout when a memory word
    # returns to the pending list. Only active_keys appear in the executable
    # test manifest; reserved slots are metadata and are never requested.
    layout_selected=OWNERS[args.category].layout_inventory(rows)[0] if memory_layout else selected
    entries=plan_entries(layout_selected,args.category) if memory_layout else active_entries
    tiers={}
    for line in (args.inventory/"tiers.txt").read_text().splitlines():
        word,lite,heavy=line.split()
        if word in tiers:
            raise ValueError(f"duplicate tier: {word}")
        tiers[word]=(lite=="1",heavy=="1")
    if (set(selected)|set(layout_selected))-tiers.keys():
        raise ValueError("missing tier receipts before generation")
    heavy_only={word for word,(lite,heavy) in tiers.items() if not lite and heavy}
    manifest={"category":args.category,"seed":args.seed,"weekly":args.weekly,
              "corpus":len(rows),"pending":len(pending),"corpus_tested":len(original),
              "corpus_sha256":hashlib.sha256(args.corpus.read_bytes()).hexdigest(),"chunks":[]}
    # Independent static guest capability probe. It is built in the existing
    # ARM reference job, never on a developer workstation.
    caps=args.output/"guest-caps"
    cap_obj=args.output/"guest-caps.o"
    subprocess.run(["as","-o",cap_obj,HERE/"guest-caps.S"],check=True)
    subprocess.run(["ld","-static","-o",caps,cap_obj],check=True)
    cap_obj.unlink()
    manifest["caps_elf"]=caps.name
    if args.category=="sys-traps":
        import traps
        manifest["trap_forms"]={w:category_form(selected,args.category,w).name for _,w,_ in entries}
        manifest["trap_original"]=sorted(original & {w for _,w,_ in entries})
        return traps.build(args,entries,manifest)
    if args.category=="sys-isolated":
        import isolated
        return isolated.build(args.output,entries,manifest,original)
    literal_pattern=None
    if memory_layout and any(int(w,16)&0x3b000000==0x18000000 for _,w,_ in entries):
        literal_pattern=args.output/"literal-payload.bin"
        # Unique nonzero-ish dwords at every offset, so a nearby or wrongly
        # sign-extended literal address does not silently load the same zeros.
        literal_pattern.write_bytes(b"".join(struct.pack("<I",(i*65537+0x9e3779b9)&0xffffffff)
                                             for i in range((2*1048576+16)//4)))
    for lo in range(0,len(entries),128):
        chunk=entries[lo:lo+128]; elf=args.output/f"probe-{lo//128:03d}"
        src=elf.with_suffix(".S"); obj=elf.with_suffix(".o")
        owner=OWNERS[args.category]
        fixture=owner.Fixture(chunk,heavy_only) if hasattr(owner,"Fixture") else None
        src.write_text(source(chunk,heavy_only,literal_pattern=literal_pattern,signal_receipt=memory_layout or getattr(owner,"observe_tiers",False) or owner.__name__=="system" or getattr(owner,"signal_receipt",False),memory_layout=memory_layout,fixture=fixture))
        linker=elf.with_suffix(".ld")
        link_args=[]
        if fixture is not None and not getattr(fixture,"zero",False):
            linker.write_text(fixture.linker())
            link_args=["-z","max-page-size=65536","-T",str(linker)]
        subprocess.run(["as","-o",obj,src],check=True)
        if getattr(fixture,"zero",False):
            import branch_zero
            subprocess.run(branch_zero.link("gcc",obj,elf,chunk,LAYOUT,HERE/"branch-zero.c"),check=True)
        else:subprocess.run(["ld","-static",*link_args,"-o",elf,obj],check=True)
        syms=subprocess.check_output(["nm","-n",elf],text=True)
        addresses={m[2]:int(m[1],16) for m in re.finditer(r"^([0-9a-f]+)\s+\S\s+(flow_\w+|branch_land[0-2]|data_arena|safe_stack|probe_\d+|hot_\d+|end_\d+)$",syms,re.M)}
        if fixture is not None:
            asm=subprocess.check_output(["objdump","-d",elf],text=True)
            decoded={int(m[1],16):(m[2].lower(),m[3].strip()) for m in re.finditer(
                r"^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+([^\n]+)",asm,re.M)}
            dis={}
            for ix,(_,word,_) in enumerate(chunk):
                pc=addresses[f"probe_{ix}"]; emitted=decoded.get(pc)
                if not emitted or emitted[0]!=word:
                    raise ValueError(f"{elf}: probe {ix} at {pc:x} does not contain {word}: {emitted}")
                dis[ix]=emitted[1]
        else:
            pcs=[addr for name,addr in addresses.items() if name.startswith("probe_")]
            asm=subprocess.check_output(["objdump","-d","--start-address="+str(min(pcs)-16),
                                         "--stop-address="+str(max(pcs)+8),elf],text=True)
            decoded={int(m[1]):(m[2],m[3].strip()) for m in re.finditer(
                  r"^\s*[0-9a-f]+ <probe_(\d+)>:\n\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+([^\n]+)",asm,re.M)}
            if len(decoded)!=len(chunk) or any(decoded[ix][0]!=w for ix,(_,w,_) in enumerate(chunk)):
                raise ValueError(f"probe site missing or raw word changed: {elf}")
            dis={ix:value[1] for ix,value in decoded.items()}
        entry_records=[
            {"key":k,"word":w,"chain":c,"pc":addresses[f"probe_{ix}"],"hot_pc":addresses.get(f"hot_{ix}",addresses[f"probe_{ix}"]),"end_pc":addresses[f"end_{ix}"],"asm":dis[ix],
             "index":ix,"form":layout_selected[w].name,"original":w in original}
            for ix,(k,w,c) in enumerate(chunk)]
        for entry in entry_records:
            if isinstance(entry["chain"],dict) and entry["chain"].get("mops"):
                entry["mops_prerequisites"]=mops_prerequisites(entry,asm)
        chunk_record={"elf":elf.name,"stack":addresses["safe_stack"],
            "symbols":{k:v for k,v in addresses.items() if k in ("data_arena","safe_stack") or k.startswith(("flow_","branch_land"))},
            "entries":[e for e in entry_records if e["key"] in active_keys]}
        if memory_layout:
            chunk_record["pending_layout_slots"]=[e for e in entry_records if e["key"] not in active_keys]
        manifest["chunks"].append(chunk_record)
        src.unlink();obj.unlink();linker.unlink(missing_ok=True)
    if literal_pattern is not None: literal_pattern.unlink()
    if not active_entries: raise ValueError("empty active category")
    (args.output/"manifest.json").write_text(json.dumps(manifest,indent=2))


if __name__=="__main__":
    p=argparse.ArgumentParser()
    p.add_argument("--corpus",type=Path,required=True)
    p.add_argument("--inventory",type=Path,required=True)
    p.add_argument("--base-list",type=Path,required=True)
    p.add_argument("--base-memory-pending",type=Path)
    p.add_argument("--base-aux-pending",type=Path)
    p.add_argument("--base-unlisted",type=Path)
    p.add_argument("--base-lists",type=Path,help="Directory with the baseline's other word lists")
    p.add_argument("--seed",type=int,default=54017)
    p.add_argument("--weekly",action="store_true")
    p.add_argument("--category",choices=CATEGORIES,required=True)
    p.add_argument("--output",type=Path,required=True)
    a=p.parse_args()
    build(a)
