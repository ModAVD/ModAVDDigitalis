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
/* AArch64 raw clone(flags, stack, ptid, tls, ctid).
 * The child has a separate stack and the translator may clear its link register;
 * branch to the worker before calling any C code. The child uses SYS_exit, not
 * exit_group, so its parent's final TID checks can actually execute. */
    .balign 16
    .global spawn_thread
    .type spawn_thread, %function
spawn_thread:
    mov x8, #220
    svc #0
    cbnz x0, 2f
    bl b2_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
2:
    ret
    .size spawn_thread, .-spawn_thread
    .section .note.GNU-stack,"",%progbits
