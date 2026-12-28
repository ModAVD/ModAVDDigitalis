# SPDX-License-Identifier: Apache-2.0
"""A raw branch to its own address has no finite landing when taken.
A POSIX timer samples the fixture's own architectural state; a taken case must
be interrupted at the exact measured guest PC. No instruction or saved signal
context is modified. An ordinary fall-through reaches a different sentinel.
"""
def assembly(entries,heavy_only,layout):
    out=[".text",".global zero_dispatch","zero_dispatch:",
         "adrp x9,zero_table","add x9,x9,:lo12:zero_table","ldr x9,[x9,x0,lsl #3]","br x9"]
    for ix,(_,word,_) in enumerate(entries):
        hot=word in heavy_only
        out+=[".balign 16",f".global hot_{ix}",f"hot_{ix}:"]
        if hot:out+=[".inst 0xaa1f03ff"]
        out += [f".global probe_{ix}",f"probe_{ix}:",f".inst 0x{word}",
                f".global end_{ix}",f"end_{ix}:","b zero_fall"]
    for ix in range(len(entries)):
        out += [f"entry_{ix}:","adrp x30,zero_input","add x30,x30,:lo12:zero_input"]
        for field in ("NZCV","FPSR","FPCR"):
            out += [f"ldr x0,[x30,#{layout[field]}]",f"msr {field.lower()},x0"]
        out += [f"ldr x0,[x30,#{layout['SP']}]","mov sp,x0"]
        out += [f"ldp q{i},q{i+1},[x30,#{layout['V'+str(i)]}]" for i in range(0,32,2)]
        out += [f"ldp x{i},x{i+1},[x30,#{layout['X'+str(i)]}]" for i in range(0,30,2)]
        out += [f"ldr x30,[x30,#{layout['X30']}]",f"b hot_{ix}"]
    out+=["zero_fall:","stp x0,x30,[sp,#-16]!","adrp x30,zero_out","add x30,x30,:lo12:zero_out"]
    for i in range(0,30,2):out.append(f"stp x{i},x{i+1},[x30,#{layout['X'+str(i)]}]")
    out+=["ldr x0,[sp,#8]",f"str x0,[x30,#{layout['X30']}]","add x0,sp,#16",f"str x0,[x30,#{layout['SP']}]"]
    for field in ("NZCV","FPSR","FPCR"):
        out += [f"mrs x0,{field.lower()}",f"str x0,[x30,#{layout[field]}]"]
    for i in range(0,32,2):out.append(f"stp q{i},q{i+1},[x30,#{layout['V'+str(i)]}]")
    out+=["b zero_fell",".section .rodata",".balign 8","zero_table:"]
    out += [f".quad entry_{i}" for i in range(len(entries))]
    out+=[".global zero_pcs","zero_pcs:"]+[f".quad probe_{i}" for i in range(len(entries))]
    out+=[".global zero_words","zero_words:"]+[f".word 0x{w}" for _,w,_ in entries]
    out+=[".bss",".balign 4096",".skip 8192",".global safe_stack","safe_stack:",
          '.section .note.GNU-stack,"",%progbits']
    return "\n".join(out)+"\n"


def link(cc,obj,elf,entries,layout,source):
    # The exact same static executable supplies all reference and translated runs.
    fields=("X0","X30","SP","NZCV","FPCR","FPSR","padding","V0","pre_guard","memory","post_guard")
    return [cc,"-static","-no-pie","-O2","-mgeneral-regs-only","-fno-tree-vectorize",
            "-Wl,--build-id=none",f"-DNENT={len(entries)}",f"-DRECORD={layout.size}",
            *(f"-DO_{f}={layout[f]}" for f in fields),"-o",elf,obj,source]
