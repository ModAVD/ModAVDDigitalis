/* SPDX-License-Identifier: Apache-2.0 */
/* Pass the case selector and optional warmup request from the Linux initial stack. */
    .text
    .global _start
    .type _start, %function
_start:
    ldr x2, [sp]
    cmp x2, #2
    b.lo 1f
    cmp x2, #3
    b.hi 1f
    ldr x0, [sp, #16]
    cset x1, eq
    b program_main
1:
    mov x0, #116
    mov x8, #94
    svc #0
    brk #0
    .size _start, .-_start

/* C call(nr, a, b, c, d, e, f): one measured SVC site for hot and measured calls. */
    .balign 16
    .global call
    .type call, %function
call:
    mov x8, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    .global svc_site
svc_site:
    svc #0
    ret
    .size call, .-call
    .section .note.GNU-stack,"",%progbits
