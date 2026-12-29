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
    mov x2, sp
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


/* B8: ordinary same-process signal-sender thread. */
    .balign 16
    .global spawn_b8_signal_sender
    .type spawn_b8_signal_sender, %function
spawn_b8_signal_sender:
    mov x8, #220
    svc #0
    cbnz x0, 1f
    bl b8_signal_sender
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
1:
    ret
    .size spawn_b8_signal_sender, .-spawn_b8_signal_sender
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



/* Two independent clone child entry points, each with a private stack. */
    .balign 16
    .global spawn_b4_worker0
    .type spawn_b4_worker0, %function
spawn_b4_worker0:
    mov x8, #220
    svc #0
    cbnz x0, 7f
    mov x0, #0
    bl b4_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
7:
    ret
    .size spawn_b4_worker0, .-spawn_b4_worker0

    .balign 16
    .global spawn_b4_worker1
    .type spawn_b4_worker1, %function
spawn_b4_worker1:
    mov x8, #220
    svc #0
    cbnz x0, 8f
    mov x0, #1
    bl b4_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
8:
    ret
    .size spawn_b4_worker1, .-spawn_b4_worker1

/* Save caller state, set unique ordinary register data and deliver our own
 * thread SIGUSR1; then capture actual architectural restoration. */
    .balign 16
    .global b4_register_probe
    .type b4_register_probe, %function
b4_register_probe:
    sub sp, sp, #272
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp q8, q9, [sp, #96]
    stp q10, q11, [sp, #128]
    stp q12, q13, [sp, #160]
    stp q14, q15, [sp, #192]
    str x18, [sp, #256]
    mrs x12, fpcr
    str x12, [sp, #224]
    mrs x12, fpsr
    str x12, [sp, #232]
    movz x12, #0x40, lsl #16
    msr fpcr, x12
    mov x12, #0x10
    msr fpsr, x12
    movz x12, #4096
    fmov d0, x12
    movz x12, #8192
    ins v0.d[1], x12
    movz x12, #4097
    fmov d1, x12
    movz x12, #8193
    ins v1.d[1], x12
    movz x12, #4098
    fmov d2, x12
    movz x12, #8194
    ins v2.d[1], x12
    movz x12, #4099
    fmov d3, x12
    movz x12, #8195
    ins v3.d[1], x12
    movz x12, #4100
    fmov d4, x12
    movz x12, #8196
    ins v4.d[1], x12
    movz x12, #4101
    fmov d5, x12
    movz x12, #8197
    ins v5.d[1], x12
    movz x12, #4102
    fmov d6, x12
    movz x12, #8198
    ins v6.d[1], x12
    movz x12, #4103
    fmov d7, x12
    movz x12, #8199
    ins v7.d[1], x12
    movz x12, #4104
    fmov d8, x12
    movz x12, #8200
    ins v8.d[1], x12
    movz x12, #4105
    fmov d9, x12
    movz x12, #8201
    ins v9.d[1], x12
    movz x12, #4106
    fmov d10, x12
    movz x12, #8202
    ins v10.d[1], x12
    movz x12, #4107
    fmov d11, x12
    movz x12, #8203
    ins v11.d[1], x12
    movz x12, #4108
    fmov d12, x12
    movz x12, #8204
    ins v12.d[1], x12
    movz x12, #4109
    fmov d13, x12
    movz x12, #8205
    ins v13.d[1], x12
    movz x12, #4110
    fmov d14, x12
    movz x12, #8206
    ins v14.d[1], x12
    movz x12, #4111
    fmov d15, x12
    movz x12, #8207
    ins v15.d[1], x12
    movz x12, #4112
    fmov d16, x12
    movz x12, #8208
    ins v16.d[1], x12
    movz x12, #4113
    fmov d17, x12
    movz x12, #8209
    ins v17.d[1], x12
    movz x12, #4114
    fmov d18, x12
    movz x12, #8210
    ins v18.d[1], x12
    movz x12, #4115
    fmov d19, x12
    movz x12, #8211
    ins v19.d[1], x12
    movz x12, #4116
    fmov d20, x12
    movz x12, #8212
    ins v20.d[1], x12
    movz x12, #4117
    fmov d21, x12
    movz x12, #8213
    ins v21.d[1], x12
    movz x12, #4118
    fmov d22, x12
    movz x12, #8214
    ins v22.d[1], x12
    movz x12, #4119
    fmov d23, x12
    movz x12, #8215
    ins v23.d[1], x12
    movz x12, #4120
    fmov d24, x12
    movz x12, #8216
    ins v24.d[1], x12
    movz x12, #4121
    fmov d25, x12
    movz x12, #8217
    ins v25.d[1], x12
    movz x12, #4122
    fmov d26, x12
    movz x12, #8218
    ins v26.d[1], x12
    movz x12, #4123
    fmov d27, x12
    movz x12, #8219
    ins v27.d[1], x12
    movz x12, #4124
    fmov d28, x12
    movz x12, #8220
    ins v28.d[1], x12
    movz x12, #4125
    fmov d29, x12
    movz x12, #8221
    ins v29.d[1], x12
    movz x12, #4126
    fmov d30, x12
    movz x12, #8222
    ins v30.d[1], x12
    movz x12, #4127
    fmov d31, x12
    movz x12, #8223
    ins v31.d[1], x12
    movz x3, #12291
    movz x4, #12292
    movz x5, #12293
    movz x6, #12294
    movz x7, #12295
    movz x9, #12297
    movz x10, #12298
    movz x11, #12299
    movz x12, #12300
    movz x13, #12301
    movz x14, #12302
    movz x15, #12303
    movz x16, #12304
    movz x17, #12305
    movz x18, #12306
    movz x19, #12307
    movz x20, #12308
    movz x21, #12309
    movz x22, #12310
    movz x23, #12311
    movz x24, #12312
    movz x25, #12313
    movz x26, #12314
    movz x27, #12315
    movz x28, #12316
    movz x29, #12317
    movz x30, #12318
    mov x8, #131
    svc #0
    stp x16, x17, [sp, #240]
    adrp x16, b4_post_gpr
    add x16, x16, :lo12:b4_post_gpr
    stp x0, x1, [x16, #0]
    stp x2, x3, [x16, #16]
    stp x4, x5, [x16, #32]
    stp x6, x7, [x16, #48]
    stp x8, x9, [x16, #64]
    stp x10, x11, [x16, #80]
    stp x12, x13, [x16, #96]
    stp x14, x15, [x16, #112]
    stp x18, x19, [x16, #144]
    stp x20, x21, [x16, #160]
    stp x22, x23, [x16, #176]
    stp x24, x25, [x16, #192]
    stp x26, x27, [x16, #208]
    stp x28, x29, [x16, #224]
    str x30, [x16, #240]
    ldp x17, x18, [sp, #240]
    stp x17, x18, [x16, #128]
    adrp x16, b4_post_sp
    add x16, x16, :lo12:b4_post_sp
    mov x17, sp
    str x17, [x16]
    adrp x16, b4_post_vector
    add x16, x16, :lo12:b4_post_vector
    stp q0, q1, [x16, #0]
    stp q2, q3, [x16, #32]
    stp q4, q5, [x16, #64]
    stp q6, q7, [x16, #96]
    stp q8, q9, [x16, #128]
    stp q10, q11, [x16, #160]
    stp q12, q13, [x16, #192]
    stp q14, q15, [x16, #224]
    stp q16, q17, [x16, #256]
    stp q18, q19, [x16, #288]
    stp q20, q21, [x16, #320]
    stp q22, q23, [x16, #352]
    stp q24, q25, [x16, #384]
    stp q26, q27, [x16, #416]
    stp q28, q29, [x16, #448]
    stp q30, q31, [x16, #480]
    adrp x16, b4_post_fpsr
    add x16, x16, :lo12:b4_post_fpsr
    mrs x17, fpsr
    str x17, [x16]
    adrp x16, b4_post_fpcr
    add x16, x16, :lo12:b4_post_fpcr
    mrs x17, fpcr
    str x17, [x16]
    ldr x12, [sp, #224]
    msr fpcr, x12
    ldr x12, [sp, #232]
    msr fpsr, x12
    ldr x18, [sp, #256]
    ldp q8, q9, [sp, #96]
    ldp q10, q11, [sp, #128]
    ldp q12, q13, [sp, #160]
    ldp q14, q15, [sp, #192]
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #272
    ret
    .size b4_register_probe, .-b4_register_probe

/* A conventional permission-denial check on the probe's own PROT_NONE page. */
    .balign 16
    .global b4_fault_read
    .type b4_fault_read, %function
b4_fault_read:
    movz x10, #0x5432
    .global b4_fault_site
b4_fault_site:
    ldr x0, [x0]
    ret
    .size b4_fault_read, .-b4_fault_read

/* A bounded-by-harness ordinary loop; its own signal handler publishes stop.
 * Only actual PC within this routine and separate profiling evidence are used. */
    .balign 16
    .global b4_hot_spin
    .type b4_hot_spin, %function
b4_hot_spin:
    mov x10, #0
    movz x11, #0x6262
    .global b4_hot_begin
b4_hot_begin:
    add x10, x10, #1
    ldar w9, [x0]
    cbz w9, b4_hot_begin
    .global b4_hot_end
b4_hot_end:
    mov x0, x10
    ret
    .size b4_hot_spin, .-b4_hot_spin

/* Four raw child entry points for the owned B5 litmus workers. */
    .macro spawn_b5_entry label, worker
    .balign 16
    .global \label
    .type \label, %function
\label:
    mov x8, #220
    svc #0
    cbnz x0, 1f
    mov x0, #\worker
    bl b5_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
1:
    ret
    .size \label, .-\label
    .endm
    spawn_b5_entry spawn_b5_worker0, 0
    spawn_b5_entry spawn_b5_worker1, 1
    spawn_b5_entry spawn_b5_worker2, 2
    spawn_b5_entry spawn_b5_worker3, 3



/* Raw owned B6 worker entries. */
    .macro spawn_b6_entry label, worker
    .balign 16
    .global \label
    .type \label, %function
\label:
    mov x8, #220
    svc #0
    cbnz x0, 1f
    mov x0, #\worker
    bl b6_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
1:
    ret
    .size \label, .-\label
    .endm
    spawn_b6_entry spawn_b6_worker0, 0
    spawn_b6_entry spawn_b6_worker1, 1
    spawn_b6_entry spawn_b6_worker2, 2
    spawn_b6_entry spawn_b6_worker3, 3

/* Separate, branch-free access kernels. ops_end excludes only result
 * packing and return, so the profiler must cover the entire actual memory
 * sequence, including any DMB or acquire/release instructions. */

    .balign 16
    .global b6_sb_dmb
    .type b6_sb_dmb, %function
b6_sb_dmb:
    str w2, [x0]
    dmb ish
    ldr w0, [x1]
    .global b6_sb_dmb_ops_end
b6_sb_dmb_ops_end:
    ret
    .size b6_sb_dmb, .-b6_sb_dmb

    .balign 16
    .global b6_sb_acqrel
    .type b6_sb_acqrel, %function
b6_sb_acqrel:
    stlr w2, [x0]
    ldar w0, [x1]
    .global b6_sb_acqrel_ops_end
b6_sb_acqrel_ops_end:
    ret
    .size b6_sb_acqrel, .-b6_sb_acqrel

    .balign 16
    .global b6_sb_plain
    .type b6_sb_plain, %function
b6_sb_plain:
    str w2, [x0]
    ldr w0, [x1]
    .global b6_sb_plain_ops_end
b6_sb_plain_ops_end:
    ret
    .size b6_sb_plain, .-b6_sb_plain

    .balign 16
    .global b6_lb_dmb
    .type b6_lb_dmb, %function
b6_lb_dmb:
    ldr w3, [x0]
    dmb ish
    str w2, [x1]
    .global b6_lb_dmb_ops_end
b6_lb_dmb_ops_end:
    mov w0, w3
    ret
    .size b6_lb_dmb, .-b6_lb_dmb

    .balign 16
    .global b6_lb_acqrel
    .type b6_lb_acqrel, %function
b6_lb_acqrel:
    ldar w3, [x0]
    stlr w2, [x1]
    .global b6_lb_acqrel_ops_end
b6_lb_acqrel_ops_end:
    mov w0, w3
    ret
    .size b6_lb_acqrel, .-b6_lb_acqrel

    .balign 16
    .global b6_store2_dmb
    .type b6_store2_dmb, %function
b6_store2_dmb:
    str w2, [x0]
    dmb ish
    str w2, [x1]
    .global b6_store2_dmb_ops_end
b6_store2_dmb_ops_end:
    mov w0, #0
    ret
    .size b6_store2_dmb, .-b6_store2_dmb

    .balign 16
    .global b6_store2_acqrel
    .type b6_store2_acqrel, %function
b6_store2_acqrel:
    stlr w2, [x0]
    stlr w2, [x1]
    .global b6_store2_acqrel_ops_end
b6_store2_acqrel_ops_end:
    mov w0, #0
    ret
    .size b6_store2_acqrel, .-b6_store2_acqrel

    .balign 16
    .global b6_read2_dmb
    .type b6_read2_dmb, %function
b6_read2_dmb:
    ldr w3, [x0]
    dmb ish
    ldr w4, [x1]
    .global b6_read2_dmb_ops_end
b6_read2_dmb_ops_end:
    lsl x3, x3, #32
    orr x0, x3, x4
    ret
    .size b6_read2_dmb, .-b6_read2_dmb

    .balign 16
    .global b6_read2_acqrel
    .type b6_read2_acqrel, %function
b6_read2_acqrel:
    ldar w3, [x0]
    ldar w4, [x1]
    .global b6_read2_acqrel_ops_end
b6_read2_acqrel_ops_end:
    lsl x3, x3, #32
    orr x0, x3, x4
    ret
    .size b6_read2_acqrel, .-b6_read2_acqrel

    .balign 16
    .global b6_store1_plain
    .type b6_store1_plain, %function
b6_store1_plain:
    str w2, [x0]
    .global b6_store1_plain_ops_end
b6_store1_plain_ops_end:
    mov w0, #0
    ret
    .size b6_store1_plain, .-b6_store1_plain

    .balign 16
    .global b6_store1_acqrel
    .type b6_store1_acqrel, %function
b6_store1_acqrel:
    stlr w2, [x0]
    .global b6_store1_acqrel_ops_end
b6_store1_acqrel_ops_end:
    mov w0, #0
    ret
    .size b6_store1_acqrel, .-b6_store1_acqrel

/* One raw worker of the code-rewriting cases, started by clone(flags, stack,
 * ptid, tls, ctid) or by clone3(args, size). */
    .macro spawn_smc_entry label, number
    .balign 16
    .global \label
    .type \label, %function
\label:
    mov x8, #\number
    svc #0
    cbnz x0, 1f
    bl smc_worker
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0
1:
    ret
    .size \label, .-\label
    .endm
    spawn_smc_entry spawn_smc_worker, 220
    spawn_smc_entry spawn_smc_worker3, 435

/* One raw thread of the s2 cases. Its argument is its first stack pointer, where
 * its own numbers are, and what it returns is its exit status. */
    .balign 16
    .global spawn_s2_worker
    .type spawn_s2_worker, %function
spawn_s2_worker:
    mov x8, #220
    svc #0
    cbnz x0, 1f
    mov x0, sp
    bl s2_worker
    mov x8, #93
    svc #0
    brk #0
1:
    ret
    .size spawn_s2_worker, .-spawn_s2_worker

/* The own jump buffer: x19-x30, sp and d8-d15. s2_jump_save returns 0, and 1
 * once more for every s2_jump_to. The signal mask is the caller's work. */
    .balign 16
    .global s2_jump_save
    .type s2_jump_save, %function
s2_jump_save:
    stp x19, x20, [x0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x1, sp
    str x1, [x0, #96]
    stp d8, d9, [x0, #104]
    stp d10, d11, [x0, #120]
    stp d12, d13, [x0, #136]
    stp d14, d15, [x0, #152]
    mov x0, #0
    ret
    .size s2_jump_save, .-s2_jump_save

    .balign 16
    .global s2_jump_to
    .type s2_jump_to, %function
s2_jump_to:
    ldp x19, x20, [x0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x1, [x0, #96]
    mov sp, x1
    ldp d8, d9, [x0, #104]
    ldp d10, d11, [x0, #120]
    ldp d12, d13, [x0, #136]
    ldp d14, d15, [x0, #152]
    mov x0, #1
    ret
    .size s2_jump_to, .-s2_jump_to

    .section .note.GNU-stack,"",%progbits
