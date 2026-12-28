# SPDX-License-Identifier: Apache-2.0
"""Report the guest's own SIGILL and fault address; never infer SIGILL from a killed timeout."""
import signal
import struct
MAGIC=b"INSNILL!"
WIRE=struct.Struct("<8sQQ")
EXIT=128+signal.SIGILL


class GuestFault(OSError):
    def __init__(self, number, address):
        self.number,self.address=number,address
        self.sample=0  # which formal input raised it; earlier ones returned values
        super().__init__(f"guest signal={number}, fault PC=0x{address:x}")


def decode_tail(data,record):
    if len(data)<WIRE.size or (len(data)-WIRE.size)%record:
        return None
    magic,number,address=WIRE.unpack_from(data,len(data)-WIRE.size)
    return GuestFault(number,address) if magic==MAGIC and number==signal.SIGILL else None


def read_known(path):
    """Reviewed (key, mode) -> reference source of SIGILLs that are missing support."""
    known={}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"): continue
        key,mode,source=line.split()
        if (key,mode) in known: raise ValueError(f"duplicate known SIGILL {key} {mode}")
        known[key,mode]=source
    return known


def needs_review(source):
    """A SIGILL matches the references only when both of them raised it too."""
    return source!="native+qemu-undefined"


def verdict(known,key,mode,source):
    if not needs_review(source): return "undefined-confirmed"
    return "undefined-confirmed" if known.get((key,mode))==source else "failed"


def install(assembly,alternate_stack=False):
    where=assembly.index("service:")
    if alternate_stack:
        # The memory tests deliberately use SP as an address operand.
        # Deliver the signal on a distinct, owned stack rather than changing
        # the measured SP or corrupting the test arena.
        assembly[where:where]=[
            "adrp x0,ill_stack_desc","add x0,x0,:lo12:ill_stack_desc",
            "mov x1,#0","mov x8,#132","svc #0","cbnz x0,failed",
        ]
        where=assembly.index("service:")
    assembly[where:where]=[
        "mov x0,#4", "adrp x1,ill_action", "add x1,x1,:lo12:ill_action", "mov x2,#0",
        "mov x3,#8", "mov x8,#134", "svc #0", "cbnz x0,failed",
    ]
    assembly+=[".text",".balign 4","ill_report:",
        # SA_SIGINFO passes (signal, siginfo*, ucontext*); si_addr is byte 16 on AArch64 LP64.
        "ldr x4,[x1,#16]", "adrp x1,ill_record", "add x1,x1,:lo12:ill_record",
        "str x0,[x1,#8]","str x4,[x1,#16]","mov x0,#1","mov x2,#24","mov x8,#64","svc #0",
        "mov x0,#132","mov x8,#93","svc #0",
        ".data",".balign 8",f"ill_action: .quad ill_report,{0x08000004 if alternate_stack else 4},0,0",
        '.balign 8','ill_record: .ascii "INSNILL!"','.quad 0,0']
    if alternate_stack:
        assembly += [".balign 8","ill_stack_desc: .quad ill_stack,0,65536",
                     ".bss",".balign 16","ill_stack: .skip 65536"]
