/* SPDX-License-Identifier: Apache-2.0
 * Capture the native signal ABI of fixed, architected EL0 trap instructions.
 * Runs one case per disposable host process. No game or kernel code involved.
 */
#define _GNU_SOURCE
#include <asm/sigcontext.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

extern void (*const starts[])(void);
extern const void *const sites[];
extern const unsigned case_count;
uintptr_t initial_sp;
static sigjmp_buf out;
static struct {
    int sig, code, fpsimd;
    uintptr_t pc,addr,sp;
    uint64_t regs[31], flags;
    struct fpsimd_context fp;
} got;
static void capture(int sig,siginfo_t *si,void *raw) {
    ucontext_t *uc=raw;
    got.sig=sig; got.code=si->si_code; got.pc=uc->uc_mcontext.pc;
    got.sp=uc->uc_mcontext.sp; got.addr=(uintptr_t)si->si_addr;
    got.flags=uc->uc_mcontext.pstate & 0xf0000000;
    for (unsigned j=0;j<31;j++) got.regs[j]=uc->uc_mcontext.regs[j];
    const unsigned char *p=uc->uc_mcontext.__reserved;
    size_t left=sizeof(uc->uc_mcontext.__reserved);
    while(left>=sizeof(struct _aarch64_ctx)) {
        const struct _aarch64_ctx *h=(const void*)p;
        if(!h->magic || h->size<sizeof(*h) || h->size>left || (h->size & 15)) break;
        if(h->magic==FPSIMD_MAGIC && h->size>=sizeof(got.fp)) {
            got.fpsimd=1; memcpy(&got.fp,h,sizeof(got.fp)); break;
        }
        p+=h->size; left-=h->size;
    }
    siglongjmp(out,1);
}
static int once(unsigned long idx) {
    memset(&got,0,sizeof(got));
    if(!sigsetjmp(out,1)) { starts[idx](); return 0; }
    return 1;
}
int main(int argc,char **argv) {
    if(argc!=3) return 2;
    char *end; unsigned long idx=strtoul(argv[1],&end,10);
    if(*end || idx>=case_count) return 2;
    struct sigaction sa={0}; sigemptyset(&sa.sa_mask);
    sa.sa_sigaction=capture;
    sa.sa_flags=SA_SIGINFO;
    if(sigaction(SIGILL,&sa,NULL) || sigaction(SIGTRAP,&sa,NULL)) return 3;
    unsigned long warm=strtoul(argv[2],&end,10);
    if(*end || warm>65536) return 2;
    for(unsigned long i=0;i<warm;i++) if(!once(idx) || got.pc!=(uintptr_t)sites[idx]) return 4;
    char go;
    if(write(1,"W",1)!=1 || read(0,&go,1)!=1 || go!='g') return 3;
    if(!once(idx)) return 4;
    char line[2048];
    int used=snprintf(line,sizeof(line),"signo=%d code=%d pc=%d address=%d sp=%d nzcv=%" PRIx64,
           got.sig,got.code,got.pc==(uintptr_t)sites[idx],
           got.addr==(uintptr_t)sites[idx],got.sp==initial_sp,got.flags);
    int ok=got.pc==(uintptr_t)sites[idx] && got.addr==got.pc && got.sp==initial_sp && got.flags==0xa0000000;
    for(unsigned j=0;j<31;j++) {
        if(got.regs[j] != 0x3100+j) {
            used+=snprintf(line+used,sizeof(line)-used," X%u-actual=%" PRIx64,j,got.regs[j]); ok=0;
        }
    }
    if(!got.fpsimd || got.fp.fpcr!=(1u<<22) || got.fp.fpsr!=(1u<<27)) ok=0;
    for(unsigned j=0;j<32;j++) {
        unsigned char want[16]; memset(want,j+1,sizeof(want));
        if(memcmp(&got.fp.vregs[j],want,16)) { used+=snprintf(line+used,sizeof(line)-used," V%u-wrong",j); ok=0; }
    }
    used+=snprintf(line+used,sizeof(line)-used," fpsimd=%d fpcr=%x fpsr=%x registers=%s\n",got.fpsimd,got.fp.fpcr,got.fp.fpsr,ok?"exact":"wrong");
    if(used<0 || (size_t)used>=sizeof(line)) return 5;
    uint32_t len=(uint32_t)used;
    if(write(1,&len,sizeof(len))!=sizeof(len) || write(1,line,len)!=(ssize_t)len) return 3;
    (void)read(0,&go,1); /* keep map live for the final evidence check */
    return !ok;
}
