/* SPDX-License-Identifier: Apache-2.0 */
/* Hosted CI only. Read a signal frame from this program, never change it.
 * siglongjmp returns to this worker's own POSIX checkpoint, not a guest-
 * supplied address. The guest instruction bytes are immutable. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <asm/sigcontext.h>

_Alignas(16) unsigned char zero_input[RECORD], zero_out[RECORD];
static _Alignas(16) unsigned char alternate[128 * 1024];
static _Alignas(16) unsigned char arena[RECORD-O_pre_guard], incoming[256][RECORD];
extern const uintptr_t zero_pcs[NENT];
extern void zero_dispatch(unsigned);
static sigjmp_buf checkpoint;
static volatile sig_atomic_t active;
static volatile uintptr_t expected_pc;
static volatile sig_atomic_t consecutive, observations_needed, preparation;
static const struct itimerval timer = {{0,50000},{0,50000}};
static const struct itimerval timer_off = {{0,0},{0,0}};

static void put(unsigned at, uint64_t value) { memcpy(zero_out+at,&value,8); }
static void copy_arena(void) { memcpy(zero_out+O_pre_guard,arena,sizeof(arena)); }
_Noreturn void zero_fell(void) { put(O_padding,0); copy_arena();siglongjmp(checkpoint,1); }
static void sample(int sig,siginfo_t *info,void *frame) {
    if (!active) { if(sig==SIGALRM)return; _exit(89); }
    const mcontext_t *mc=&((ucontext_t *)frame)->uc_mcontext;
    /* Interrupts between samples, inside the libc scheduler or in a non-taken
     * path prove nothing. Let those handlers return normally, unchanged. */
    if(sig==SIGILL){
        /* Match the common hosted protocol, but only with a real guest PC and
         * real siginfo for this program. Never synthesize an illegal result. */
        if(mc->pc!=(uintptr_t)info->si_addr || mc->pc!=expected_pc)_exit(90);
        /* An exact target fault during discarded preparation is not a
         * wire result. Let the independent formal pass observe it again.
         * A warm request is different: report its actual SIGILL rather
         * than acknowledging an unsupported instruction or retrying it. */
        if(preparation)siglongjmp(checkpoint,3);
        struct {char magic[8]; uint64_t sig,address;} fault={{'I','N','S','N','I','L','L','!'},(uint64_t)sig,mc->pc};
        if(write(1,&fault,sizeof(fault))!=(ssize_t)sizeof(fault))_exit(91);
        _exit(128+SIGILL);
    }
    if(sig!=SIGALRM)_exit(89);
    if(mc->pc!=expected_pc){consecutive=0;return;}
    /* A pending alarm may be delivered before the first guest instruction.
     * Return normally at the first formal observation; a second distinct
     * delivery at the same PC, with no intervening other PC, is required. */
    if(++consecutive<observations_needed)return;
    memcpy(zero_out+O_X0,mc->regs,31*sizeof(uint64_t));
    put(O_SP,mc->sp);put(O_NZCV,mc->pstate & UINT64_C(0xf0000000));
    const unsigned char *p=mc->__reserved,*end=p+sizeof(mc->__reserved);
    int got=0;
    while ((size_t)(end-p)>=sizeof(struct _aarch64_ctx)) {
        const struct _aarch64_ctx *h=(const void *)p;
        if(!h->magic && !h->size) break;
        if(h->size<sizeof(*h) || (h->size&15) || h->size>(size_t)(end-p)) _exit(80);
        if(h->magic==FPSIMD_MAGIC) {
            if(got || h->size!=sizeof(struct fpsimd_context)) _exit(81);
            const struct fpsimd_context *fp=(const void *)p;
            put(O_FPCR,fp->fpcr);put(O_FPSR,fp->fpsr);
            memcpy(zero_out+O_V0,fp->vregs,sizeof(fp->vregs));got=1;break;
        }
        p+=h->size;
    }
    if(!got) _exit(82);
    put(O_padding,1);copy_arena();siglongjmp(checkpoint,2);
}
static int transfer(int fd,void *buf,size_t n,int writing) {
    size_t off=0;
    while(off<n) {
        ssize_t r=writing?write(fd,(char *)buf+off,n-off):read(fd,(char *)buf+off,n-off);
        if (r<0 && errno==EINTR) continue;
        if (r<=0) return !writing && !off && !r ? 0 : -1;
        off+=(size_t)r;
    }
    return 1;
}
static int one(unsigned i, unsigned observations, int preparation_pass) {
    memcpy(arena,zero_input+O_pre_guard,sizeof(arena));
    memset(zero_out,0xa5,sizeof(zero_out));
    expected_pc=zero_pcs[i];consecutive=0;observations_needed=observations;preparation=preparation_pass;
    int result=sigsetjmp(checkpoint,1);
    if (!result) {
        /* Do not inherit the previous sample's periodic alarm. A self-loop
         * still needs a watchdog even during discarded preparation. */
        if(setitimer(ITIMER_REAL,&timer_off,0))_exit(84);
        consecutive=0;active=1;
        if(setitimer(ITIMER_REAL,&timer,0))_exit(84);
        zero_dispatch(i);_exit(83);
    }
    active=0;
    if(setitimer(ITIMER_REAL,&timer_off,0))_exit(84);
    return result;
}
int main(void) {
    stack_t stack={.ss_sp=alternate,.ss_size=sizeof(alternate)};
    struct sigaction action={0};
    action.sa_flags=SA_SIGINFO|SA_ONSTACK;action.sa_sigaction=sample;sigemptyset(&action.sa_mask);
    if(sigaltstack(&stack,0)||sigaction(SIGALRM,&action,0)||sigaction(SIGILL,&action,0)) return 84;
    for(;;) {
        uint64_t h[3];int r=transfer(0,h,sizeof(h),0);
        if(r==0)return 0;
        if(r<0||h[0]>=NENT||!h[1]||h[1]>256||h[2]>100000||(h[2]&&h[1]!=1))return 85;
        /* Consume the entire request before any result is written, even
         * when both pipe capacities are less than one batch. */
        if(transfer(0,incoming,h[1]*sizeof(zero_input),0)!=1)return 86;
        for(uint64_t j=0;j<h[1];++j){
            memcpy(zero_input,incoming[j],sizeof(zero_input));
            if(h[2]) {
                for(uint64_t k=0;k<h[2];++k) {
                    /* A taken branch has already spent a full timer quantum
                     * looping. The outside runner still requires a genuine
                     * installed-tier receipt before and after the real sample. */
                    if(one((unsigned)h[0],1,0)==2)break;
                }
                char ack='W';if(transfer(1,&ack,1,1)!=1)return 87;
            }else{
                /* Unscored preparation: never publish its state or use it
                 * as a formal observation. Taken infinite loops still have
                 * the same bounded watchdog during preparation. */
                one((unsigned)h[0],1,1);
                one((unsigned)h[0],2,0);
                if(transfer(1,zero_out,sizeof(zero_out),1)!=1)return 88;
            }
        }
    }
}
