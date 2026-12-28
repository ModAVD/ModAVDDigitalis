/* SPDX-License-Identifier: Apache-2.0
 * Linux AArch64 EL0 functional probes. Values vary per machine. Compare
 * the promises of this process (auxv/ID registers) to its own behavior.
 */
#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <errno.h>
#include <limits.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>

typedef void (*probe)(void);
static sigjmp_buf env;
static volatile sig_atomic_t active;
static void ill(int sig) { if (!active) _Exit(128+sig); siglongjmp(env,1); }
static int available(probe f) {
    if (sigsetjmp(env,1)) { active=0; return 0; }
    active=1; f(); active=0; return 1;
}
#define FN(name,op) static void name(void) { asm volatile(".inst " #op :::"v0","v1","v2","memory"); }
FN(aes,0x4e284820)
FN(pmull,0x0ee0e000)
FN(sha1,0x5e000000)
FN(sha256,0x5e024020)
FN(sha512,0xce628020)
FN(sha3,0xce006900)
FN(sm3,0xce60c041)
FN(sm4,0xcec08400)
static uint64_t id0,pfr0,pfr1,vct,frq,ctr,dcz;
#define READ(name,str) static void read_##name(void) { asm volatile("isb; mrs %0," str:"=r"(name)::"memory"); }
READ(id0,"id_aa64isar0_el1")
READ(pfr0,"id_aa64pfr0_el1")
READ(pfr1,"id_aa64pfr1_el1")
READ(vct,"cntvct_el0")
READ(frq,"cntfrq_el0")
READ(ctr,"ctr_el0")
READ(dcz,"dczid_el0")
static unsigned char *zero_at;
static void clear_zva(void) { asm volatile("dc zva,%0; dsb ish"::"r"(zero_at):"memory"); }
struct Feature {const char *name; unsigned long hw; int shift, level; probe test;};
static const struct Feature table[]={
    {"aes",HWCAP_AES,4,1,aes},{"pmull",HWCAP_PMULL,4,2,pmull},
    {"sha1",HWCAP_SHA1,8,1,sha1},{"sha256",HWCAP_SHA2,12,1,sha256},
    {"sha512",HWCAP_SHA512,12,2,sha512},{"sha3",HWCAP_SHA3,32,1,sha3},
    {"sm3",HWCAP_SM3,36,1,sm3},{"sm4",HWCAP_SM4,40,1,sm4}
};
int main(void) {
    struct sigaction sa={0}; sa.sa_handler=ill; sigemptyset(&sa.sa_mask);
    if(sigaction(SIGILL,&sa,NULL)!=0) return 2;
    unsigned long hw=getauxval(AT_HWCAP), hw2=getauxval(AT_HWCAP2);
    printf("AT_HWCAP=0x%lx AT_HWCAP2=0x%lx\n",hw,hw2);
    int ok=1, has_id=available(read_id0);
    printf("ID_AA64ISAR0_EL1 readable=%d raw=0x%llx\n",has_id,(unsigned long long)id0);
    int rp0=available(read_pfr0),rp1=available(read_pfr1);
    printf("ID_AA64PFR0 readable=%d raw=0x%llx ID_AA64PFR1 readable=%d raw=0x%llx\n",
           rp0,(unsigned long long)pfr0,rp1,(unsigned long long)pfr1);
    if ((hw&HWCAP_CPUID) && (!has_id || !rp0 || !rp1)) ok=0;
    /* When userspace is promised FP/ASIMD, the architectural field must not
     * say 0xf (absent); optional SVE, BTI and MTE must not read as absent. */
    if(rp0 && (((hw&HWCAP_FP) && ((pfr0>>16)&15)==15) ||
               ((hw&HWCAP_ASIMD) && ((pfr0>>20)&15)==15) ||
               ((hw&HWCAP_SVE) && ((pfr0>>32)&15)==0))) ok=0;
    if(rp1 && (((hw2&HWCAP2_BTI) && (pfr1&15)==0) ||
               ((hw2&HWCAP2_MTE) && ((pfr1>>8)&15)==0))) ok=0;
    for (size_t i=0;i<sizeof(table)/sizeof(table[0]);i++) {
        const struct Feature *r=&table[i]; int executes=available(r->test);
        int claims=(id0>>r->shift&15)>=r->level && has_id;
        printf("feature=%s hwcap=%d register=%d executes=%d\n",r->name,!!(hw&r->hw),claims,executes);
        if (((hw&r->hw) || claims) && !executes) ok=0;
    }
    int clock_readable=available(read_vct) && available(read_frq);
    uint64_t start=vct, prev=vct, freq=frq; int monotonic=1;
    if (clock_readable) {
        for(int i=0;i<256;i++) {
            read_vct(); read_frq();
            if(vct<prev || frq!=freq || !frq) monotonic=0;
            prev=vct;
        }
    }
    printf("virtual-clock readable=%d freq=%llu stable+monotonic=%d progressed=%d\n",
           clock_readable,(unsigned long long)freq,monotonic,prev>start);
    ok &= clock_readable && monotonic && prev>start;
    int ctr_ok=available(read_ctr), dcz_ok=available(read_dcz);
    printf("CTR_EL0 readable=%d I-line=%llu D-line=%llu DCZID_EL0 readable=%d prohibits=%d\n",
           ctr_ok,4ull<<(ctr&15),4ull<<(ctr>>16&15),dcz_ok,(int)(dcz>>4&1));
    ok &= ctr_ok && dcz_ok;
    if (dcz_ok && !(dcz&16)) {
        size_t n=4u<<(dcz&15); unsigned char *p=NULL;
        if(posix_memalign((void**)&p,n<sizeof(void*)?sizeof(void*):n,n*3)) return 2;
        memset(p,0xa5,n*3); zero_at=p+n;
        int runs=available(clear_zva), exact=runs;
        for(size_t i=0;i<n*3;i++) if(p[i]!=(i>=n && i<2*n ? 0 : 0xa5)) exact=0;
        printf("DC ZVA block=%zu executes=%d exact+canaries=%d\n",n,runs,exact);
        ok &= exact; free(p);
    }
    return !ok;
}
