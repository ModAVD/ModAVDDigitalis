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
#include <sys/auxv.h>

extern void (*const starts[])(void);
extern const void *const sites[];
extern const unsigned case_count, operations[];
uintptr_t initial_sp;
uint64_t operand;
unsigned have_sme;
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
/* Valid CSSC instruction executes then traps at a deliberate BRK witness;
 * absent CSSC traps on the original word. Preserve all unaffected state. */
static const uint64_t cases[]={0,1,16,~0ULL,0x80000000u,0x8000000000000000ULL,
    0xffffffffffffffffULL-3,0xaaaaaaaa55555555ULL,0x0123456789abcdefULL};
static uint64_t cssc_expected(unsigned op,uint64_t v) {
    unsigned width=(op&256)?64:32;
    uint64_t mask=width==64 ? UINT64_MAX:UINT32_MAX;
    v &= mask;
    switch(op&63) {
        case 6:{ unsigned z=0;uint64_t u=v;while(z<width && !(u&1)) {++z;u>>=1;} return z;}
        case 7:{ unsigned count=0;while(v){count+=v&1;v>>=1;}return count;}
        default:return (v>>(width-1)) ? ((-v)&mask) : v;
    }
}
static int arm_feature(const char *feature) {
    FILE *f=fopen("/proc/cpuinfo","r"); if(!f) return -1;
    char *buf=NULL; size_t cap=0; int found=-1;
    while(getline(&buf,&cap,f)>0) {
        if(strncmp(buf,"Features",8)) continue;
        char *p=strchr(buf,':'); if(!p) continue;
        found=0; char *save=NULL;
        char *t=strtok_r(p+1," \t\r\n",&save);
        while(t){if(!strcmp(t,feature)) found=1;t=strtok_r(NULL," \t\r\n",&save);}
        break;
    }
    free(buf);fclose(f);return found;
}
static int cssc_frame(unsigned long idx, char *line,size_t cap) {
    unsigned op=operations[idx];
    int support=-1;
    int pos=snprintf(line,cap,"hwcap=%d cpuinfo=%d",(int)((getauxval(26)>>34)&1),arm_feature("cssc"));
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++) {
        operand=cases[i]; if(!once(idx)) return -1;
        uintptr_t pc=(uintptr_t)sites[idx];
        int runs=(got.sig==SIGTRAP && got.pc==pc+4);
        if(!runs && !(got.sig==SIGILL && got.pc==pc)) return -1;
        if(support!=-1 && runs!=support) return -1;
        support=runs;
        uint64_t val=runs?cssc_expected(op,operand):0x3100;
        int ok=(got.code==1 && got.addr==got.pc && got.sp==initial_sp && got.flags==0xa0000000 &&
            got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27));
        for(unsigned j=0;j<31;j++) {
            uint64_t want=j==0?val:j==1?operand:0x3100+j;
            ok &= (got.regs[j]==want);
        }
        for(unsigned j=0;j<32;j++) {
            unsigned char want[16];memset(want,j+1,16);
            ok &= !memcmp(&got.fp.vregs[j],want,16);
        }
        if(pos<0 || (size_t)pos>=cap) return -1;
        pos+=snprintf(line+pos,cap-pos," %016" PRIx64 ":%016" PRIx64 ":%016" PRIx64 ":%d",
                      operand,val,got.regs[0],ok);
    }
    if(pos<0 || (size_t)pos>=cap) return -1;
    return pos+snprintf(line+pos,cap-pos," runs=%d\n",support);
}
static int sme_frame(unsigned long idx,char *line,size_t cap) {
    static const char *names[]={"sme_i16i64","sme_f64f64","sme_i8i32","sme_f16f32","sme_b16f32","sme_f32f32"};
    unsigned bit=operations[idx]-0x400;
    if(bit<24 || bit>29 || !once(idx)) return -1;
    uintptr_t pc=(uintptr_t)sites[idx];
    int runs=got.sig==SIGTRAP && got.pc==pc+4;
    int illegal=got.sig==SIGILL && got.pc==pc;
    int gpr=1,vec=1; for(unsigned j=0;j<31;j++) gpr &= got.regs[j]==0x3100+j;
    for(unsigned j=0;j<32;j++) {
        unsigned char want[16];memset(want,j+1,16);vec &= !memcmp(&got.fp.vregs[j],want,16);
    }
    int intact=gpr && got.sp==initial_sp && got.flags==0xa0000000;
    if(illegal) intact &= got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27) && vec;
    return snprintf(line,cap,"hwcap=%d cpuinfo=%d runs=%d illegal=%d code=%d addr=%d state=%d base=%u\n",
                    (int)((getauxval(26)>>bit)&1),arm_feature(names[bit-24]),runs,illegal,got.code,
                    got.addr==got.pc,intact,have_sme);
}
int main(int argc,char **argv) {
    if(argc!=3) return 2;
    have_sme=(getauxval(26)>>23)&1;
    char *end; unsigned long idx=strtoul(argv[1],&end,10);
    if(*end || idx>=case_count) return 2;
    struct sigaction sa={0}; sigemptyset(&sa.sa_mask);
    sa.sa_sigaction=capture;
    sa.sa_flags=SA_SIGINFO;
    if(sigaction(SIGILL,&sa,NULL) || sigaction(SIGTRAP,&sa,NULL)) return 3;
    unsigned long warm=strtoul(argv[2],&end,10);
    if(*end || warm>65536) return 2;
    for(unsigned long i=0;i<warm;i++) {
        if(!once(idx)) return 4;
        if(got.pc!=(uintptr_t)sites[idx] && !(operations[idx] && got.sig==SIGTRAP && got.pc==(uintptr_t)sites[idx]+4)) return 4;
    }
    char go;
    if(write(1,"W",1)!=1 || read(0,&go,1)!=1 || go!='g') return 3;
    char line[2048];
    if(operations[idx]) {
        int n=operations[idx]>=0x400?sme_frame(idx,line,sizeof(line)):cssc_frame(idx,line,sizeof(line));
        if(n<=0 || (size_t)n>=sizeof(line)) return 4;
        uint32_t len=(uint32_t)n;
        if(write(1,&len,sizeof(len))!=sizeof(len) || write(1,line,len)!=n) return 3;
        (void)read(0,&go,1); return 0;
    }
    if(!once(idx)) return 4;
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
