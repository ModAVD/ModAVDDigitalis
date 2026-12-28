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

/* B3: one true clone thread, separate from the original lifecycle fixture. */
    .balign 16
    .global spawn_b3_worker
    .type spawn_b3_worker, %function
spawn_b3_worker:
    mov x8, #220
    svc #0
    cbnz x0, 3f
    bl b3_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
3:
    ret
    .size spawn_b3_worker, .-spawn_b3_worker

/* Give the actual handler discriminating saved registers and FP state.
 * x0/x1 are the independently checked own PID/TID, x2 is SIGUSR1. */
    .balign 16
    .global b3_trigger_context
    .type b3_trigger_context, %function
b3_trigger_context:
    stp x19, x20, [sp, #-32]!
    stp x21, x22, [sp, #16]
    mov x20, x3
    mrs x21, fpcr
    mrs x22, fpsr
    movz x10, #0x1357
    movz x11, #0x2468
    movz x12, #0x40, lsl #16
    msr fpcr, x12
    movz x12, #0x10
    msr fpsr, x12
    movz x12, #0x1111
    fmov d0, x12
    movz x12, #0x2222
    ins v0.d[1], x12
    cmp xzr, xzr
    mov x8, #131
    svc #0
    .global b3_context_after
b3_context_after:
    stp x10, x11, [x20]
    mrs x12, nzcv
    str x12, [x20, #16]
    mrs x12, fpsr
    str x12, [x20, #24]
    mrs x12, fpcr
    str x12, [x20, #32]
    umov x12, v0.d[0]
    str x12, [x20, #40]
    umov x12, v0.d[1]
    str x12, [x20, #48]
    msr fpcr, x21
    msr fpsr, x22
    ldp x21, x22, [sp, #16]
    ldp x19, x20, [sp], #32
    ret
    .size b3_trigger_context, .-b3_trigger_context

/* One architecturally undefined instruction in our own probe. */
    .balign 16
    .global b3_trigger_ill
    .type b3_trigger_ill, %function
b3_trigger_ill:
    movz x10, #0x6789
    .global b3_ill_site
b3_ill_site:
    .inst 0x00000000
    .global b3_ill_after
b3_ill_after:
    mov x0, x10
    ret
    .size b3_trigger_ill, .-b3_trigger_ill
    .section .note.GNU-stack,"",%progbits
