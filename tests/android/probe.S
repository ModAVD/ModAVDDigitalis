// SPDX-License-Identifier: Apache-2.0
// Standalone AArch64 Linux ABI probe. No interpreter or shared library.
.text
.globl _start
.type _start,%function
_start:
    ldr x5, [sp]
    cmp x5, #3
    b.ne bad
    ldp x5, x6, [sp, #16]
    ldrb w5, [x5]
    ldrb w6, [x6]
    sub w5, w5, #'0'
    sub w6, w6, #'0'
    cmp w5, #9
    b.hi bad
    cmp w6, #9
    b.hi bad
    mov w7, #3
    madd w5, w5, w7, w6
    mov w7, #0x5a
    eor w5, w5, w7
    adr x6, hex
    lsr w7, w5, #4
    and w5, w5, #15
    ldrb w7, [x6, w7, uxtw]
    ldrb w5, [x6, w5, uxtw]
    sub sp, sp, #16
    strb w7, [sp]
    strb w5, [sp, #1]
    mov w5, #10
    strb w5, [sp, #2]
    mov x0, #1
    mov x1, sp
    mov x2, #3
    mov x8, #64             // write(1, three ASCII bytes)
    svc #0
    cmp x0, #3
    b.ne bad
    mov x0, #0
    mov x1, sp
    mov x2, #1
    mov x8, #63             // hold process until the host has checked its maps
    svc #0
    cmp x0, #1
    b.ne bad
    mov x0, #0
    b quit
bad:
    mov x0, #65
quit:
    mov x8, #93
    svc #0
.section .rodata
hex:
    .ascii "0123456789abcdef"
.section .note.GNU-stack,"",%progbits
