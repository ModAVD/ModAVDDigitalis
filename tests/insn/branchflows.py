# SPDX-License-Identifier: Apache-2.0
"""Bounded, statically linked guest control-flow programs; never enter generated host code."""
# The word at each probe is also measured separately by the scalar fixture.
WORDS={"promote-loop":0xb5ffffc1,"nested":0x36000041,"interior-entry":0x14000003,
       "fan-in":0x36000062,"indirect-fanout":0xd61f0160,"alternate-return":0xd65f03c0,
       "deep-calls":0x94000004,"cross-page":0x14000002,"mutual":0x14000002}
PENDING_HEAVY_FLOWS=frozenset(("nested","fan-in","indirect-fanout"))
N=(1,2,7,31,128,255,36,64)
TARGETS=9   # 0048's per-call-site specialization stores two distinct targets.


def body(kind,ix):
    w=WORDS[kind]
    p=f"probe_{ix}"; h=f"hot_{ix}"; e=f"end_{ix}"; st=f"flow_start_{ix}"
    sym=lambda name:f"flow_{name}_{ix}"
    word=[f".global {p}",f"{p}:",f".inst 0x{w:08x}",f".global {e}",f"{e}:"]
    start=[f"{st}:",f".global {h}",f"{h}:"]
    ok="b branch_land1";bad="b branch_land0"
    if kind=="promote-loop":
        return start+["add x0,x0,#1","sub x1,x1,#1"]+word+[ok]
    if kind=="nested":
        return start+[".inst 0xaa1f03ff"]*16+word+["add x0,x0,#3","add x0,x0,#1","sub x1,x1,#1",f"cbnz x1,{h}",ok]
    if kind=="interior-entry":
        return [f".global {h}",f"{h}:"]+word+[bad,f"{sym('full')}:","add x0,x0,#7",
                f"{sym('mid')}:","add x0,x0,#3",ok,f"{st}:",f"cbnz x2,{p}",f"b {sym('full')}"]
    if kind=="fan-in":
        return start+[".inst 0xaa1f03ff"]*16+word+["add x0,x0,#3",f"b {sym('join')}","add x0,x0,#8",
                f"b {sym('join')}",f"{sym('join')}:","add x0,x0,#11",ok]
    if kind=="indirect-fanout":
        out=start+[".inst 0xaa1f03ff"]*16+word+[bad]
        for j in range(TARGETS):out += [f"{sym('dest'+str(j))}:",f"add x0,x0,#{j+1}",ok]
        return out
    if kind=="alternate-return":
        # Deliberately choose another *valid local continuation* in X30;
        # no saved stack address or authenticated pointer is overwritten.
        return [f".global {h}",f"{h}:"]+word+[bad,f"{sym('alt')}:","add x0,x0,#23",ok,
                f"{sym('callee')}:",f"adr x30,{sym('alt')}",f"b {h}",f"{st}:",f"bl {sym('callee')}",bad]
    if kind=="deep-calls":
        # <= 255 frames of 16 bytes, inside the fixed 8192-byte fixture stack.
        return start+word+[ok,"nop","nop",f"{sym('recurse')}:","stp x29,x30,[sp,#-16]!",
                "add x0,x0,x1","sub x1,x1,#1",f"cbz x1,{sym('leave')}",f"bl {sym('recurse')}",
                f"{sym('leave')}:","add x0,x0,#1","ldp x29,x30,[sp],#16","ret"]
    if kind=="cross-page":
        # Last 4 bytes of a 64 KiB page fall straight into the measured branch.
        return [".balign 65536",".space 65532"]+start+["add x0,x0,#13"]+word+[bad,"add x0,x0,#17",ok]
    if kind=="mutual":
        return start+word+[bad,"add x0,x0,#1","sub x1,x1,#1",f"cbz x1,{sym('done')}",
                f"b {sym('other')}",f"{sym('other')}:","add x0,x0,#7","sub x1,x1,#1",
                f"cbnz x1,{h}",f"{sym('done')}:",ok]
    raise ValueError(kind)


def inputs(kind,index,i,put,symbols,layout):
    n=N[i%len(N)]
    if kind=="promote-loop" and i==7:n=262144
    put("X1",n);put("X2",i%2)
    if kind=="indirect-fanout":put("X11",symbols[f"flow_dest{i%TARGETS}_{index}"])


def expected(kind,index,pc,i,get,put,symbols):
    n=get("X1"); x=get("X0"); sel=get("X2")
    if kind=="promote-loop":delta=n;put("X1",0)
    elif kind=="nested":delta=n+3*((n+1)//2);put("X1",0)
    elif kind=="interior-entry":delta=3 if sel else 10
    elif kind=="fan-in":delta=11+(3 if sel&1 else 8)
    elif kind=="indirect-fanout":delta=i%TARGETS+1
    elif kind=="alternate-return":delta=23;put("X30",symbols[f"flow_alt_{index}"])
    elif kind=="deep-calls":delta=n*(n+1)//2+n;put("X1",0);put("X30",pc+4)
    elif kind=="cross-page":delta=30
    elif kind=="mutual":delta=(n+1)//2+7*(n//2);put("X1",0)
    else:raise ValueError(kind)
    put("X0",x+delta)
