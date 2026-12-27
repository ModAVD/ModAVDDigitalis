/* SPDX-License-Identifier: Apache-2.0 */
/* Pass the single syscall number argument from the Linux initial stack. */
    .text
    .global _start
    .type _start, %function
_start:
    ldr x0, [sp]
    cmp x0, #2
    b.ne 1f
    ldr x0, [sp, #16]
    b program_main
1:
    mov x0, #116
    mov x8, #94
    svc #0
    brk #0
    .size _start, .-_start
    .section .note.GNU-stack,"",%progbits
