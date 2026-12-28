// SPDX-License-Identifier: Apache-2.0
// Linux AArch64: read the guest's own initial auxiliary vector and cpuinfo.
// Output only HWCAP words/availability and a bounded prefix of /proc/cpuinfo.
.text
.global _start
_start:
    mov x19,sp
    ldr x0,[x19],#8
    add x19,x19,x0,lsl #3
    add x19,x19,#8
1:  ldr x0,[x19],#8
    cbnz x0,1b
    adrp x20,receipt
    add x20,x20,:lo12:receipt
    mov x21,#0
2:  ldp x0,x1,[x19],#16
    cbz x0,7f
    cmp x0,#16
    b.ne 3f
    str x1,[x20,#16]
    orr x21,x21,#1
    b 2b
3:  cmp x0,#26
    b.ne 4f
    str x1,[x20,#24]
    orr x21,x21,#2
    b 2b
4:  cmp x0,#29
    b.ne 5f
    str x1,[x20,#32]
    orr x21,x21,#4
    b 2b
5:  cmp x0,#30
    b.ne 2b
    str x1,[x20,#40]
    orr x21,x21,#8
    b 2b
7:  str x21,[x20,#8]
    mov x1,x20
    mov x2,#48
    bl write_all
    mov x0,#-100
    adrp x1,cpuinfo
    add x1,x1,:lo12:cpuinfo
    mov x2,#0
    mov x3,#0
    mov x8,#56
    svc #0
    tbnz x0,#63,done
    mov x19,x0
    adrp x1,buffer
    add x1,x1,:lo12:buffer
    mov x2,#16384
    mov x8,#63
    svc #0
    cmp x0,#0
    b.le close_file
    mov x2,x0
    adrp x1,buffer
    add x1,x1,:lo12:buffer
    bl write_all
close_file:
    mov x0,x19
    mov x8,#57
    svc #0
done:
    mov x0,#0
    mov x8,#93
    svc #0
write_all:
    cbz x2,9f
8:  mov x0,#1
    mov x8,#64
    svc #0
    cmp x0,#0
    b.le failed
    add x1,x1,x0
    subs x2,x2,x0
    b.ne 8b
9:  ret
failed:
    mov x0,#1
    mov x8,#93
    svc #0
.data
.balign 8
receipt: .ascii "INSNCAP1"
.quad 0,0,0,0,0
cpuinfo: .asciz "/proc/cpuinfo"
.bss
.balign 16
buffer: .skip 16384
.section .note.GNU-stack,"",%progbits
