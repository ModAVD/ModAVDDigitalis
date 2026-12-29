/* SPDX-License-Identifier: Apache-2.0
 * Process-local, Linux arm64: ordinary accessible pages, one deliberately
 * inaccessible anonymous page, contended LSEs, and architected MTE values.
 * Each named case is run in a fresh child process by memory-aux.py.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <asm/hwcap.h>
#include <linux/prctl.h>
#ifndef PROT_MTE
#define PROT_MTE 0x20
#endif

static sigjmp_buf resume;
static volatile sig_atomic_t caught, code;
static void *volatile address;

static void save_fault(int sig, siginfo_t *si, void *u) {
    (void)u;
    caught=sig; code=si->si_code; address=si->si_addr;
    siglongjmp(resume,1);
}

static int fault(const char *which) {
    size_t ps=(size_t)sysconf(_SC_PAGESIZE);
    unsigned char *p=mmap(NULL,2*ps,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p==MAP_FAILED || mprotect(p+ps,ps,PROT_NONE)) return 3;
    struct sigaction sa={0}; sigemptyset(&sa.sa_mask);
    sa.sa_sigaction=save_fault; sa.sa_flags=SA_SIGINFO;
    if(sigaction(SIGSEGV,&sa,NULL)) return 4;
    unsigned char *boundary=p+ps;
    void *access=strcmp(which,"load-cross")==0 ? boundary-1 : boundary;
    p[ps-1]=0x5c;
    if(sigsetjmp(resume,1)==0) {
        if(strcmp(which,"store")==0) __asm__ volatile("strb wzr,[%0]"::"r"(access):"memory");
        else if(strcmp(which,"load-cross")==0) __asm__ volatile("ldr xzr,[%0]"::"r"(access):"memory");
        else if(strcmp(which,"ldar")==0) __asm__ volatile("ldarb wzr,[%0]"::"r"(boundary):"memory");
        else if(strcmp(which,"stlr")==0) __asm__ volatile("stlrb wzr,[%0]"::"r"(boundary):"memory");
        else if(strcmp(which,"ldapur")==0)
            __asm__ volatile("ldapurb wzr,[%0,#1]"::"r"(boundary-1):"memory");
        else if(strcmp(which,"stlur")==0)
            __asm__ volatile("stlurb wzr,[%0,#1]"::"r"(boundary-1):"memory");
        else __asm__ volatile("ldrb wzr,[%0]"::"r"(access):"memory");
        fputs("missing synchronous fault\n",stderr); return 5;
    }
    ptrdiff_t offset=(unsigned char *)address-boundary;
    printf("sig=%d code=%d boundary_offset=%td preceding=%02x\n",caught,code,offset,p[ps-1]);
    return caught==SIGSEGV && code==SEGV_ACCERR && offset==0 && p[ps-1]==0x5c ? 0:6;
}

enum { NTHREAD=4, NITER=4096, NOPS=NTHREAD*NITER };
static _Alignas(64) uint64_t shared;
static uint64_t seen[NTHREAD][NITER], ids[NTHREAD];
static pthread_barrier_t launch;
static int swap, values_only;
/* Supplementary value capture only: release publishes all finished writes
   before main reads them with acquire. It is not a pthread_join result.
   Separate named cases keep the original join/lifecycle assertions intact. */
static _Atomic unsigned worker_finished[NTHREAD], writer_finished;
static void wait_finished(_Atomic unsigned *done) {
    while(!atomic_load_explicit(done,memory_order_acquire)) sched_yield();
}

static void *worker(void *data) {
    uint64_t id=*(const uint64_t*)data;
    fprintf(stderr,"contention worker %llu entered\n",(unsigned long long)id);
    int b=pthread_barrier_wait(&launch);
    if(b!=0 && b!=PTHREAD_BARRIER_SERIAL_THREAD) return (void*)1;
    fprintf(stderr,"contention worker %llu released\n",(unsigned long long)id);
    for(unsigned i=0;i<NITER;i++){
        uint64_t arg=swap? id*NITER+i+1:1, old;
        if(swap) __asm__ volatile("swpal %x[in],%x[out],[%[p]]"
            :[out]"=&r"(old):[in]"r"(arg),[p]"r"(&shared):"memory");
        else __asm__ volatile("ldaddal %x[in],%x[out],[%[p]]"
            :[out]"=&r"(old):[in]"r"(arg),[p]"r"(&shared):"memory");
        seen[id][i]=old;
    }
    fprintf(stderr,"contention worker %llu finished\n",(unsigned long long)id);
    if(values_only) atomic_store_explicit(&worker_finished[id],1,memory_order_release);
    return NULL;
}
static int contention(int use_swap,int independently_capture) {
    swap=use_swap;
    values_only=independently_capture;
    pthread_t ts[NTHREAD];
    if(pthread_barrier_init(&launch,NULL,NTHREAD)) return 7;
    for(unsigned i=0;i<NTHREAD;i++){
        ids[i]=i;
        if(pthread_create(&ts[i],NULL,worker,&ids[i])) return 8;
        fprintf(stderr,"contention thread %u created\n",i);
    }
    if(values_only) {
        for(unsigned i=0;i<NTHREAD;i++) wait_finished(&worker_finished[i]);
        fputs("supplementary value capture: all four release/acquire completion flags observed\n",stderr);
    } else {
        for(unsigned i=0;i<NTHREAD;i++){void *v; if(pthread_join(ts[i],&v)||v) return 9;}
    }
    /* Every value occurs once in an admissible linearization. Merely seeing
       the right sum/XOR is not sufficient to catch a duplicated old value. */
    unsigned char used[NOPS+1]={0};
    for(unsigned t=0;t<NTHREAD;t++)for(unsigned i=0;i<NITER;i++){
        uint64_t old=seen[t][i];
        if(old>NOPS || used[old] || (!swap && old==NOPS)) {
            fprintf(stderr,"bad old value %llu at thread %u iter %u\n",(unsigned long long)old,t,i);
            return 10;
        }
        used[old]=1;
    }
    if(shared>NOPS || used[shared] || (swap ? shared==0:shared!=NOPS)) return 11;
    used[shared]=1;
    for(unsigned i=0;i<=NOPS;i++) if(!used[i]) return 12;
    printf("threads=%d operations=%d unique_chain=%d final_invariant=1\n",NTHREAD,NOPS,NOPS+1);
    return 0;
}

enum { HANDOFFS=4096 };
static _Atomic unsigned payload, published, acknowledged;
static void wait_epoch(_Atomic unsigned *word, unsigned n) {
    while(atomic_load_explicit(word,memory_order_relaxed)!=n) sched_yield();
}
static void *send_epochs(void *unused) {
    (void)unused;
    fprintf(stderr,"ordering writer entered\n");
    for(unsigned n=1;n<=HANDOFFS;n++){
        wait_epoch(&acknowledged,n-1);
        __asm__ volatile("dmb ish":::"memory");
        atomic_store_explicit(&payload,n^0x5aa5U,memory_order_relaxed);
        __asm__ volatile("dmb ishst":::"memory");
        atomic_store_explicit(&published,n,memory_order_relaxed);
    }
    if(values_only) atomic_store_explicit(&writer_finished,1,memory_order_release);
    return NULL;
}
static int ordering(int independently_capture) {
    values_only=independently_capture;
    pthread_t writer;
    if(pthread_create(&writer,NULL,send_epochs,NULL)) return 26;
    fprintf(stderr,"ordering writer created\n");
    unsigned wrong=0;
    for(unsigned n=1;n<=HANDOFFS;n++){
        wait_epoch(&published,n);
        __asm__ volatile("dmb ishld":::"memory");
        wrong+=atomic_load_explicit(&payload,memory_order_relaxed)!=(n^0x5aa5U);
        __asm__ volatile("dmb ish":::"memory");
        atomic_store_explicit(&acknowledged,n,memory_order_relaxed);
        if(n==1 || n==HANDOFFS) fprintf(stderr,"ordering acknowledged %u\n",n);
    }
    if(values_only) {
        wait_finished(&writer_finished);
        fputs("supplementary ordering capture: writer completion flag observed\n",stderr);
    } else if(pthread_join(writer,NULL)) return 27;
    printf("handoffs=%d ordering_errors=%u\n",HANDOFFS,wrong);
    return wrong ? 28:0;
}

static int exclusive(void) {
    size_t ps=(size_t)sysconf(_SC_PAGESIZE);
    volatile uint64_t *a=mmap(NULL,2*ps,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(a==MAP_FAILED) return 22;
    volatile uint64_t *b=(volatile uint64_t*)((char*)a+ps);
    *a=11; *b=23;
    uint64_t value=77,tmp; unsigned status=1;
    /* A preemption can clear the reservation. A short matched sequence
       must eventually store; never normalize a persistent failure to success. */
    for(unsigned i=0;i<128 && status;i++)
        __asm__ volatile("ldxr %x[t],[%[a]]; stxr %w[s],%x[v],[%[a]]"
           :[t]"=&r"(tmp),[s]"=&r"(status):[a]"r"(a),[v]"r"(value):"memory");
    if(status||*a!=77||*b!=23||tmp!=11) {
        fprintf(stderr,"exclusive matched status=%u first=%llu second=%llu loaded=%llu\n",
            status,(unsigned long long)*a,(unsigned long long)*b,(unsigned long long)tmp);
        return 23;
    }
    value=88;
    __asm__ volatile("ldxr %x[t],[%[a]]; clrex; stxr %w[s],%x[v],[%[a]]"
        :[t]"=&r"(tmp),[s]"=&r"(status):[a]"r"(a),[v]"r"(value):"memory");
    if(status!=1||*a!=77||*b!=23||tmp!=77) {
        fprintf(stderr,"exclusive cleared status=%u first=%llu second=%llu loaded=%llu\n",
            status,(unsigned long long)*a,(unsigned long long)*b,(unsigned long long)tmp);
        return 24;
    }
    __asm__ volatile("ldxr %x[t],[%[a]]; stxr %w[s],%x[v],[%[b]]"
        :[t]"=&r"(tmp),[s]"=&r"(status):[a]"r"(a),[b]"r"(b),[v]"r"(value):"memory");
    if(status!=1||*a!=77||*b!=23||tmp!=77) {
        fprintf(stderr,"exclusive different status=%u first=%llu second=%llu loaded=%llu\n",
            status,(unsigned long long)*a,(unsigned long long)*b,(unsigned long long)tmp);
        return 25;
    }
    puts("match=0 clear=1 other_page=1 first=77 second=23"); return 0;
}

static uintptr_t tagptr(void *base,unsigned tag) {
    return ((uintptr_t)base&UINT64_C(0x00ffffffffffffff))|((uintptr_t)tag<<56);
}
static unsigned tagat(void *base) {
    uintptr_t out;
    __asm__ volatile("ldg %0,[%1]":"=r"(out):"r"(base):"memory");
    return (out>>56)&15;
}
static int tagmem(void) {
    if(!(getauxval(AT_HWCAP2)&HWCAP2_MTE)) return 77;
    size_t ps=(size_t)sysconf(_SC_PAGESIZE);
    /* TCF_NONE lets us observe allocation tags separately from bad-tag
       exception behavior, and read data bytes through an untagged alias. */
    if(prctl(PR_SET_TAGGED_ADDR_CTRL,PR_TAGGED_ADDR_ENABLE | (0xfffeUL<<PR_MTE_TAG_SHIFT),0,0,0))
        return 13;
    uint8_t *p=mmap(NULL,ps,PROT_READ|PROT_WRITE|PROT_MTE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p==MAP_FAILED) return 14;
    memset(p,0x5a,160);
    uintptr_t t1=tagptr(p+16,3),t2=tagptr(p+48,5),t3=tagptr(p+96,7);
    __asm__ volatile("stg %0,[%0]"::"r"(t1):"memory");
    if(tagat(p+16)!=3 || tagat(p)!=0 || tagat(p+32)!=0) return 15;
    for(unsigned i=0;i<48;i++) if(p[i]!=0x5a) return 16;
    __asm__ volatile("st2g %0,[%0]"::"r"(t2):"memory");
    if(tagat(p+48)!=5 || tagat(p+64)!=5 || tagat(p+80)!=0) return 17;
    __asm__ volatile("stzg %0,[%0]"::"r"(t1):"memory");
    __asm__ volatile("stz2g %0,[%0]"::"r"(t3):"memory");
    for(unsigned i=0;i<160;i++){
        uint8_t expected=(i>=16&&i<32)||(i>=96&&i<128)?0:0x5a;
        if(p[i]!=expected) return 18;
    }
    if(tagat(p+96)!=7||tagat(p+112)!=7||tagat(p+128)!=0) return 19;
    uint64_t lo=UINT64_C(0x8102030405060708),hi=UINT64_C(0x1020304050607080);
    __asm__ volatile("stgp %0,%1,[%2]"::"r"(lo),"r"(hi),"r"(t1):"memory");
    if(memcmp(p+16,&lo,8)||memcmp(p+24,&hi,8)||tagat(p+16)!=3) return 20;
    uintptr_t a,b,tag,mask=0,dist,exclude=0xffffU^8U;
    __asm__ volatile("addg %0,%1,#32,#1":"=r"(a):"r"(t1));
    __asm__ volatile("subg %0,%1,#32,#1":"=r"(b):"r"(a));
    __asm__ volatile("gmi %0,%1,%2":"=r"(mask):"r"(t1),"r"(0x100ULL));
    __asm__ volatile("irg %0,%1,%2":"=r"(tag):"r"(p),"r"(exclude));
    __asm__ volatile("subp %0,%1,%2":"=r"(dist):"r"(t2),"r"(t1));
    /* SUBG subtracts the byte offset but, like ADDG, advances the tag.
       With tags 1..15 enabled, 3 -> 4 -> 5. */
    if(a!=tagptr(p+48,4)||b!=tagptr(p+16,5)||mask!=0x108||
       tag!=tagptr(p,3)||dist!=32) {
        fprintf(stderr,"pointer ops: ADDG offset/tag=%ld/%lu SUBG=%ld/%lu "
                "GMI=%lx IRG tag=%lu SUBP=%ld\n",
                (long)((a&UINT64_C(0x00ffffffffffffff))-(uintptr_t)p),
                (unsigned long)((a>>56)&15),
                (long)((b&UINT64_C(0x00ffffffffffffff))-(uintptr_t)p),
                (unsigned long)((b>>56)&15),(unsigned long)mask,
                (unsigned long)((tag>>56)&15),(long)dist);
        return 21;
    }
    puts("allocation_tags=3,5,5,7,7 bytes_and_canaries=1 pointer_ops=1");
    return 0;
}
int main(int argc,char **argv){
    if(argc!=2) return 2;
    if(!strcmp(argv[1],"fault-ld")) return fault("load");
    if(!strcmp(argv[1],"fault-st")) return fault("store");
    if(!strcmp(argv[1],"fault-cross")) return fault("load-cross");
    if(!strcmp(argv[1],"fault-ldar")) return fault("ldar");
    if(!strcmp(argv[1],"fault-stlr")) return fault("stlr");
    if(!strcmp(argv[1],"fault-ldapur")) return fault("ldapur");
    if(!strcmp(argv[1],"fault-stlur")) return fault("stlur");
    if(!strcmp(argv[1],"threads-add")) return contention(0,0);
    if(!strcmp(argv[1],"threads-swap")) return contention(1,0);
    if(!strcmp(argv[1],"ordering")) return ordering(0);
    if(!strcmp(argv[1],"threads-add-values")) return contention(0,1);
    if(!strcmp(argv[1],"threads-swap-values")) return contention(1,1);
    if(!strcmp(argv[1],"ordering-values")) return ordering(1);
    if(!strcmp(argv[1],"exclusive")) return exclusive();
    if(!strcmp(argv[1],"mte")) return tagmem();
    return 2;
}
