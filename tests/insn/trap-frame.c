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
uint64_t operand,operand2;
unsigned have_sme,mem_sme2,mem_sve21;
/* Max reported ZVA block is 4 << 15. Align and leave two full guard
 * segments specifically for that case; other matrix/atomic tests remain
 * centred at byte 32768 with their original tighter bounds. */
unsigned char arena[393216] __attribute__((aligned(131072)));
extern const unsigned char base_regs[],index_regs[],address_shifts[];
uintptr_t base_value;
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
        int ok=(got.addr==got.pc && got.sp==initial_sp && got.flags==0xa0000000 &&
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
        pos+=snprintf(line+pos,cap-pos," %016" PRIx64 ":%016" PRIx64 ":%016" PRIx64 ":%d:%d",
                      operand,val,got.regs[0],ok,got.code);
    }
    if(pos<0 || (size_t)pos>=cap) return -1;
    return pos+snprintf(line+pos,cap-pos," runs=%d\n",support);
}
/* Register-only operands: never dereference a tagged address and never
 * modify memory tags, tag-check mode, or process security settings. */
static int mte_frame(unsigned long idx,char *line,size_t cap) {
    unsigned op=operations[idx]-0x300; if(op>3) return -1;
    const uint64_t base[]={0x4200,0x4204,0x41fc,0x4210};
    unsigned hw=(getauxval(26)>>18)&1;
    int pos=snprintf(line,cap,"hwcap=%u cpuinfo=%d",hw,arm_feature("mte")),supported=-1;
    for(unsigned i=0;i<4;i++){
        unsigned tag=1+3*i;
        operand=((uint64_t)tag<<56)|base[i];
        operand2=op<=1?(0x0900000000004200ULL):op==2?0xffff:0x42;
        if(!once(idx)) return -1;
        uintptr_t pc=(uintptr_t)sites[idx];
        int runs=got.sig==SIGTRAP && got.pc==pc+4,ill=got.sig==SIGILL && got.pc==pc;
        if(runs==ill || (supported!=-1 && supported!=runs)) return -1;
        supported=runs;
        uint64_t val=!runs?0x3100:op<=1?base[i]-0x4200:op==2?base[i]:(operand2|(1ULL<<tag));
        unsigned flags=0xa0000000;
        if(runs && op==1) flags=((val>>63)<<31)|((unsigned)(val==0)<<30)|((unsigned)(base[i]>=0x4200)<<29);
        int ok=got.code==1 && got.addr==got.pc && got.sp==initial_sp && got.flags==flags &&
               got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27);
        for(unsigned j=0;j<31;j++){
            uint64_t want=j==0?val:j==1?operand:j==2?operand2:0x3100+j;
            ok &= (got.regs[j]==want);
        }
        for(unsigned j=0;j<32;j++){
            unsigned char want[16];memset(want,j+1,16);ok &= !memcmp(&got.fp.vregs[j],want,16);
        }
        if(pos<0 || (size_t)pos>=cap) return -1;
        pos+=snprintf(line+pos,cap-pos," %016" PRIx64 ":%08" PRIx64 ":%d",got.regs[0],got.flags,ok);
    }
    if(pos<0 || (size_t)pos>=cap) return -1;
    return pos+snprintf(line+pos,cap-pos," runs=%d\n",supported);
}
/* FEAT_LSFE atomics: exact values from a private scalar and unchanged
 * boundaries, entirely within this process. No MMIO or shared mappings. */
/* DC ZVA operates only on the emulator's own private arena here. The
 * block size is architectural state, not a byte count copied from ARM CI. */
static int zva_frame(unsigned long idx,char *line,size_t cap) {
    uint64_t reg; asm volatile("mrs %0,dczid_el0":"=r"(reg));
    unsigned bs=reg&15,dzp=(reg>>4)&1; size_t len=4u<<bs;
    uintptr_t begin=(uintptr_t)arena,end=begin+sizeof(arena);
    if(base_value<begin+16 || base_value>end-16 || len>end-16-base_value || (base_value&(len-1)))return -1;
    memset(arena,0xa5,sizeof(arena));
    if(!once(idx)) return -1;
    uintptr_t pc=(uintptr_t)sites[idx];
    int runs=got.sig==SIGTRAP && got.pc==pc+4,ill=got.sig==SIGILL && got.pc==pc;
    if(runs==ill)return -1;
    int intact=got.sp==initial_sp && got.fpsimd && got.flags==0xa0000000 &&
               got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27);
    for(unsigned j=0;j<31;j++) intact &= got.regs[j]==(j?0x3100+j:base_value);
    for(unsigned j=0;j<32;j++){unsigned char v[16];memset(v,j+1,16);intact &= !memcmp(&got.fp.vregs[j],v,16);}
    unsigned zeros=0;
    for(size_t j=0;j<sizeof(arena);j++){uintptr_t p=begin+j;int inside=runs && p>=base_value && p<base_value+len;
        intact &= arena[j]==(inside?0:0xa5); zeros+=arena[j]==0;}
    return snprintf(line,cap,"dcz-bs=%u dzp=%u runs=%d signo=%d code=%d pc=1 addr=%d preserved=%d exact-bytes=%u\n",
                    bs,dzp,runs,got.sig,got.code,got.addr==got.pc,intact,zeros);
}

/* Feature SME only changes this private process's streaming/ZA register state.
 * Use all four SM/ZA starting values; sample the raw 2-bit result via MRS
 * before the deliberate BRK. Linux enters handlers with both bits clear. */
static int svcr_frame(unsigned long idx,char *line,size_t cap) {
    unsigned code=operations[idx]-0x600,mask=code&3,setting=(code>>2)&1;
    int pos=snprintf(line,cap,"hwcap=%u cpuinfo=%d",have_sme,arm_feature("sme")),supported=-1;
    uintptr_t site=(uintptr_t)sites[idx];
    for(unsigned i=0;i<4;i++) {
        operand=i;
        if(!once(idx)) return -1;
        int runs=got.sig==SIGTRAP && got.pc==site+8,ill=got.sig==SIGILL && got.pc==site;
        if(runs==ill || (supported!=-1 && supported!=runs)) {
            /* The observation MRS is NOT the instruction under test. If it
             * faults, preserve the original input and exact site offset in
             * the normal frame; never count a helper's signal as tested. */
            return snprintf(line,cap,"hwcap=%u cpuinfo=%d input=%u inconsistent-transition-or-observer\n",
                            have_sme,arm_feature("sme"),i);
        }
        supported=runs;
        uint64_t value=runs ? ((i&~mask)|(setting?mask:0)):0x310f;
        /* Arm DDI0601 SVCR.SM: entering or exiting streaming mode sets all
         * cumulative FPSR bits. Changing ZA alone does not. Re-seed FPSR
         * after fixture setup so this checks only the tested instruction. */
        const unsigned fpsr=runs && ((value^i)&1) ? 0x0800009f:1u<<27;
        int ok=got.addr==got.pc && got.sp==initial_sp && got.flags==0xa0000000 &&
               got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==fpsr;
        for(unsigned j=0;j<31;j++)ok &= got.regs[j]==(j==15?value:0x3100+j);
        for(unsigned j=0;j<32;j++){uint8_t z[16]={0};ok &= memcmp(z,&got.fp.vregs[j],sizeof(z))==0;}
        if(pos<0 || (size_t)pos>=cap)return -1;
        pos+=snprintf(line+pos,cap-pos," %u:%016" PRIx64 ":%08" PRIx32 ":%d:%d",i,got.regs[15],got.fp.fpsr,ok,got.code);
    }
    if(pos<0 || (size_t)pos>=cap)return -1;
    return pos+snprintf(line+pos,cap-pos," runs=%d\n",supported);
}

static int lsfe_frame(unsigned long idx,char *line,size_t cap) {
    unsigned code=operations[idx], width=(code>>15)&3, func=(code>>12)&7;
    unsigned src=(code>>5)&31,dst=code&31,bytes=width<2?2:width==2?4:8;
    static const uint64_t bits[4][3]={{0x3f80,0x4000,0x4040},{0x3c00,0x4000,0x4200},
        {0x3f800000,0x40000000,0x40400000},{0x3ff0000000000000ULL,0x4000000000000000ULL,0x4008000000000000ULL}};
    unsigned hw=(getauxval(29)>>2)&1; int support=-1;
    int pos=snprintf(line,cap,"hwcap=%u cpuinfo=%d",hw,arm_feature("lsfe"));
    for(unsigned i=0;i<2;i++) {
        uint64_t initial=bits[width][i], target=bits[width][1-i];
        operand=target;
        memset(arena,0xa5,sizeof(arena)); memcpy((void*)base_value,&initial,bytes);
        if(!once(idx)) return -1;
        uintptr_t pc=(uintptr_t)sites[idx];
        int runs=got.sig==SIGTRAP && got.pc==pc+4,ill=got.sig==SIGILL && got.pc==pc;
        if(runs==ill || (support!=-1 && runs!=support)) return -1;
        support=runs;
        uint64_t expect=!runs?initial:func==0?bits[width][2]:(func&1)?bits[width][0]:bits[width][1];
        uint64_t actual=0,dest=0; memcpy(&actual,(void*)base_value,bytes);
        memcpy(&dest,&got.fp.vregs[dst],bytes);
        int ok=got.addr==got.pc && got.sp==(base_regs[idx]==31?base_value:initial_sp) &&
               got.flags==0xa0000000 && got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27);
        for(unsigned j=0;j<31;j++) ok &= got.regs[j]==(j==base_regs[idx]?base_value:0x3100+j);
        for(unsigned j=0;j<32;j++) {
            unsigned char v[16];memset(v,j+1,16);
            if(j==src){memset(v,0,16);memcpy(v,&target,bytes);}
            if(runs && j==dst){memset(v,0,16);memcpy(v,&initial,bytes);}
            ok &= !memcmp(&got.fp.vregs[j],v,16);
        }
        for(unsigned j=0;j<sizeof(arena);j++) if(j<32768 || j>=32768+bytes) ok &= arena[j]==0xa5;
        ok &= actual==expect;
        if(pos<0 || (size_t)pos>=cap) return -1;
        pos+=snprintf(line+pos,cap-pos," %016" PRIx64 ":%016" PRIx64 ":%d:%d",actual,dest,ok,got.code);
    }
    if(pos<0 || (size_t)pos>=cap) return -1;
    return pos+snprintf(line+pos,cap-pos," runs=%d\n",support);
}
static int sme_frame(unsigned long idx,char *line,size_t cap) {
    static const char *names[]={"sme_i16i64","sme_f64f64","sme_i8i32","sme_f16f32","sme_b16f32","sme_f32f32"};
    unsigned bit=operations[idx]-0x400;
    int feat, cpu, prepared;
    unsigned long features=getauxval(26);
    if(bit==23) {
        feat=have_sme;cpu=arm_feature("sme");prepared=have_sme;
    } else if(bit==37) {
        feat=(features>>37)&1;cpu=arm_feature("sme2");prepared=mem_sme2;
    } else if(bit==64) {
        feat=!!(features&((1UL<<36)|(1UL<<37)));
        int a=arm_feature("sve2p1"),b=arm_feature("sme2");
        cpu=a==1||b==1 ? 1:a==-1&&b==-1 ? -1:0; prepared=mem_sve21;
    } else if(bit==65 || bit==66 || bit==67) {
        int first=bit==67 ? !!(features&(1UL<<37)):!!(getauxval(16)&(1UL<<47));
        int a=arm_feature(bit==67 ? "sme2":"sme_smop4"), b=bit==65?1:arm_feature("sme_i16i64");
        feat=first && (bit==65 || (features&(1UL<<24)));
        cpu=a==0||b==0 ? 0:a<0||b<0 ? -1:1;
        prepared=have_sme;
    } else if(bit>=68 && bit<=70) {
        /* FEAT_SME_TMOP and, for the two encoded floating types, their
         * separate ZA arithmetic capability. HWCAP is relative to each host. */
        const unsigned long extra=bit==69 ? 1UL<<59:bit==70 ? 1UL<<41:0;
        int a=arm_feature("sme_stmop");
        int b=bit==68?1:arm_feature(bit==69?"sme_f8f32":"sme_b16b16");
        feat=!!(getauxval(16)&(1UL<<46)) && (!extra || (features&extra));
        cpu=(a==0 || b==0)?0:(a<0 || b<0)?-1:1;
        prepared=have_sme;
    } else if(bit==41 || bit==42 || bit==58 || bit==59) {
        const char *tag=bit==41?"sme_b16b16":bit==42?"sme_f16f16":bit==58?"sme_f8f16":"sme_f8f32";
        feat=(features>>bit)&1;cpu=arm_feature(tag);prepared=have_sme;
    } else {
        if(bit<24 || bit>29) return -1;
        feat=(features>>bit)&1;cpu=arm_feature(names[bit-24]);prepared=have_sme;
    }
    memset(arena,0xa5,sizeof(arena));
    if(!once(idx)) return -1;
    uintptr_t pc=(uintptr_t)sites[idx];
    int runs=got.sig==SIGTRAP && got.pc==pc+4;
    int illegal=got.sig==SIGILL && got.pc==pc;
    int gpr=1,vec=1; for(unsigned j=0;j<31;j++) {
        uint64_t expect=j==base_regs[idx]?base_value:j==index_regs[idx]?0:0x3100+j;
        gpr &= (got.regs[j]==expect);
    }
    for(unsigned j=0;j<32;j++) {
        unsigned char want[16];memset(want,j+1,16);vec &= !memcmp(&got.fp.vregs[j],want,16);
    }
    uintptr_t expect_sp=base_regs[idx]==31 ? base_value:initial_sp;
    int intact=gpr && got.sp==expect_sp && got.flags==0xa0000000;
    if(illegal) intact &= got.fpsimd && got.fp.fpcr==(1u<<22) && got.fp.fpsr==(1u<<27) && vec;
    for(unsigned j=0;j<sizeof(arena);j++)
        if(illegal || j<16384 || j>=49152) intact &= arena[j]==0xa5;
    int pos=snprintf(line,cap,"hwcap=%d cpuinfo=%d runs=%d illegal=%d code=%d addr=%d state=%d base=%u",
                     feat,cpu,runs,illegal,got.code,got.addr==got.pc,intact,!!prepared);
    if(pos<0 || (size_t)pos>=cap)return -1;
    if(!intact){
        /* Record booleans and synthetic masks in the artifact, not process
         * pointers or raw host registers. Never silently accept a changed V. */
        pos+=snprintf(line+pos,cap-pos," mismatch:gpr=%d/sp=%d/nzcv=%d/fpsimd=%d/fpcr=%x/fpsr=%x/vlow=%d",
                      gpr,got.sp==expect_sp,got.flags==0xa0000000,got.fpsimd,got.fp.fpcr,got.fp.fpsr,vec);
    }
    if(pos<0 || (size_t)pos>=cap)return -1;
    return pos+snprintf(line+pos,cap-pos,"\n");
}
int main(int argc,char **argv) {
    if(argc!=3) return 2;
    have_sme=(getauxval(26)>>23)&1;
    mem_sme2=(have_sme && (getauxval(26)&(1UL<<37))) ? 1:0;
    mem_sve21=mem_sme2 ? 1: ((getauxval(16)&(1UL<<22)) && (getauxval(26)&(1UL<<36))) ? 2:0;
    char *end; unsigned long idx=strtoul(argv[1],&end,10);
    if(*end || idx>=case_count) return 2;
    base_value=(uintptr_t)(arena+(operations[idx]==0x500?131072:32768));
    if(base_regs[idx]<31 && base_regs[idx]==index_regs[idx]) {
        unsigned shift=address_shifts[idx]; if(shift>4) return 2;
        uintptr_t mult=1+(1u<<shift), align=16*mult;
        /* If Rn==Rm, a single register times (1+2^shift) is the address.
         * Solve only for an aligned address strictly *inside our own arena*. */
        uintptr_t ea=(base_value+align-1)/align*align;
        base_value=ea/mult;
        if(base_value+(base_value<<shift)!=ea || ea<(uintptr_t)(arena+32768) ||
           ea>(uintptr_t)(arena+33792) || (base_value&15)) return 2;
    }
    long min=sysconf(_SC_MINSIGSTKSZ);
    stack_t alt={.ss_size=262144+(size_t)(min>0?min:16384)};
    alt.ss_sp=malloc(alt.ss_size);
    if(!alt.ss_sp || sigaltstack(&alt,NULL)) return 2;
    struct sigaction sa={0}; sigemptyset(&sa.sa_mask);
    sa.sa_sigaction=capture;
    sa.sa_flags=SA_SIGINFO|SA_ONSTACK;
    if(sigaction(SIGILL,&sa,NULL) || sigaction(SIGTRAP,&sa,NULL)) return 3;
    unsigned long warm=strtoul(argv[2],&end,10);
    if(*end || warm>65536) return 2;
    for(unsigned long i=0;i<warm;i++) {
        if(!once(idx)) return 4;
        unsigned next=operations[idx]>=0x600 && operations[idx]<0x608 ? 8:4;
        if(got.pc!=(uintptr_t)sites[idx] && !(operations[idx] && got.sig==SIGTRAP && got.pc==(uintptr_t)sites[idx]+next)) return 4;
    }
    char go;
    if(write(1,"W",1)!=1 || read(0,&go,1)!=1 || go!='g') return 3;
    char line[2048];
    if(operations[idx]) {
        int n=operations[idx]>=0x600 && operations[idx]<0x608?svcr_frame(idx,line,sizeof(line)):operations[idx]==0x500?zva_frame(idx,line,sizeof(line)):operations[idx]&(1u<<31)?lsfe_frame(idx,line,sizeof(line)):operations[idx]>=0x400?sme_frame(idx,line,sizeof(line)):operations[idx]>=0x300?mte_frame(idx,line,sizeof(line)):cssc_frame(idx,line,sizeof(line));
        /* Add the terminal signal metadata separately from the numerical and
         * full-register predicates. Only disclose relative site tags, never
         * host pointers. Earlier cases have their own strict per-sample checks. */
        if(n<=0 || (size_t)n>=sizeof(line) || line[n-1]!='\n') return 4;
        const uintptr_t site=(uintptr_t)sites[idx];
        int tag=got.pc==site?0:got.pc==site+4?4:got.pc==site+8?8:-1;
        int tail=snprintf(line+n-1,sizeof(line)-(size_t)n+1,
            " | observed-signo=%d observed-code=%d pc-offset=%d addr-matches-pc=%d\n",
            got.sig,got.code,tag,got.addr==got.pc);
        if(tail<=0 || (size_t)tail>=sizeof(line)-(size_t)n+1) return 4;
        n+=tail-1;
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
