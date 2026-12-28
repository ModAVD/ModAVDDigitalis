# SPDX-License-Identifier: Apache-2.0
"""Positive PAuth interoperability fixtures, using only two fixed labels in this ELF.

The keys are never read. Generated signatures are never returned or compared
between different processes. The returned state contains the original unsigned
label only after the guest checks the signed source was preserved bit-for-bit.
"""

def kind(n):
    if n in (0xd65f0bff,0xd65f0fff):return ("retaa" if n==0xd65f0bff else "retab",30,"sp")
    src=n>>5&31
    if src==31:return None
    for base,mn in ((0xd61f081f,"braaz"),(0xd61f0c1f,"brabz"),
                    (0xd63f081f,"blraaz"),(0xd63f0c1f,"blrabz")):
        if n&0xfffffc1f==base:return mn,src,"zero"
    for base,mn in ((0xd71f0800,"braa"),(0xd71f0c00,"brab"),
                    (0xd73f0800,"blraa"),(0xd73f0c00,"blrab")):
        if n&0xfffffc00==base:
            modifier=n&31
            if modifier!=src:return mn,src,("sp" if modifier==31 else modifier)
    return None


def samples():
    yield from (0xd65f0bff,0xd65f0fff)
    for r in range(31):
        for base in (0xd61f081f,0xd61f0c1f,0xd63f081f,0xd63f0c1f):yield base|r<<5
        for base in (0xd71f0800,0xd71f0c00,0xd73f0800,0xd73f0c00):
            for m in ((r+1)%31,31):yield base|r<<5|m


def prepare(n,ix,layout):
    spec=kind(n)
    if not spec:return []
    mn,r,mod=spec;off=layout[f"X{r}"]
    key="b" if mn.rstrip("z").endswith("b") else "a"
    # X30 here is the input-record address; ordinary entry reloads every GPR
    # after this prologue. Only assembled labels—not a caller-provided pointer—
    # reach the architected signing instruction.
    out=[f"ldr x15,[x30,#{off}]","adr x16,branch_land1","eor x14,x16,x15",
         f"cbz x14,auth_sign_{ix}","adr x16,branch_land2","eor x14,x16,x15",
         "cbnz x14,failed",f"auth_sign_{ix}:",".arch_extension pauth"]
    if mod=="zero":out.append(f"paciz{key} x16")
    else:
        at=layout["SP" if mod=="sp" else f"X{mod}"]
        out.extend([f"ldr x17,[x30,#{at}]",f"paci{key} x16,x17"])
    # Save the signed copy solely in private, non-executable scratch. X30
    # may legitimately be replaced by a link, and is then compared directly.
    outputoff=0xffff if r==30 and mn.startswith("blr") else off
    out.extend(["adrp x14,auth_scratch","add x14,x14,:lo12:auth_scratch",
                f"add x17,x30,#{off}","stp x17,x15,[x14]","str x16,[x14,#16]",
                f"mov x17,#{outputoff}","str x17,[x14,#24]",f"str x16,[x30,#{off}]"])
    return out+ack(ix)


def capture(layout):
    return ["adrp x10,auth_scratch","add x10,x10,:lo12:auth_scratch",
            "ldp x11,x12,[x10]","cbz x11,auth_done","str x12,[x11]",
            "ldr x13,[x10,#24]","mov x14,#0xffff","eor x14,x14,x13","cbz x14,auth_clear",
            "adrp x14,state","add x14,x14,:lo12:state","ldr x15,[x14,x13]",
            "ldr x16,[x10,#16]","eor x15,x15,x16","str x12,[x14,x13]",
            "cbz x15,auth_clear",f"ldr x15,[x14,#{layout['padding']}]",
            "orr x15,x15,#0x100",f"str x15,[x14,#{layout['padding']}]","auth_clear:",
            "stp xzr,xzr,[x10]","stp xzr,xzr,[x10,#16]","auth_done:"]


def storage():
    return ".bss\n.balign 16\nauth_scratch: .skip 32\nauth_seen: .skip 8\n.section .rodata\nauth_mark: .ascii \"A\"\n"


def ack(ix):
    """Report one setup witness per batch (not one syscall per warm iteration).
    Preserve the fixture's live registers, its unsigned/signed links and NZCV.
    The input record pointer is not a suitable stack; ordinary entry already
    supplies a real aligned test stack both before and after the main probe.
    """
    return ["stp x0,x1,[sp,#-16]!","stp x2,x8,[sp,#-16]!",
            "adrp x1,auth_seen","add x1,x1,:lo12:auth_seen","ldr x0,[x1]",
            f"cbnz x0,auth_ack_done_{ix}","mov x0,#1","str x0,[x1]",
            "adrp x1,auth_mark","add x1,x1,:lo12:auth_mark","mov x2,#1","mov x8,#64","svc #0",
            f"auth_ack_done_{ix}:","ldp x2,x8,[sp],#16","ldp x0,x1,[sp],#16"]
