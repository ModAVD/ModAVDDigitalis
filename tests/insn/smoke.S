/* SPDX-License-Identifier: Apache-2.0 */
/* Tiny static, libc-independent Linux AArch64 workload. */
.global _start
.text
_start:
    mov x0, #40
    add x0, x0, #2
    sub sp, sp, #16
    str x0, [sp]
    mov x1, sp
    mov x0, #1
    mov x2, #8
    mov x8, #64
    svc #0
    cmp x0, #8
    cset w0, ne
    mov x8, #93
    svc #0
.section .note.GNU-stack,"",%progbits
