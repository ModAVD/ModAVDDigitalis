/* SPDX-License-Identifier: Apache-2.0
 * Rewrite an owned leaf returning a constant. Mappings are never RWX.
 * Exercise the full publication sequence (it does not isolate cache flushing
 * from the kernel's own mprotect invalidation).
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

struct buf {unsigned char *base; size_t len; uint32_t *target; uint32_t *entry; uint32_t *neighbor;};
typedef uint32_t (*leaf)(void);
static void flush(const void *start,const void *end) {
    uint64_t ctr; asm volatile("mrs %0,ctr_el0":"=r"(ctr));
    uintptr_t d=4ul<<(ctr>>16&15),i=4ul<<(ctr&15);
    for(uintptr_t p=(uintptr_t)start&~(d-1);p<(uintptr_t)end;p+=d)
        asm volatile("dc cvau,%0"::"r"(p):"memory");
    asm volatile("dsb ish":::"memory");
    for(uintptr_t p=(uintptr_t)start&~(i-1);p<(uintptr_t)end;p+=i)
        asm volatile("ic ivau,%0"::"r"(p):"memory");
    asm volatile("dsb ish; isb":::"memory");
}
static uint32_t lo(unsigned n){return 0x52800000 | ((n&65535)<<5);}
static uint32_t hi(unsigned n){return 0x72a00000 | ((n&65535)<<5);}
static void *rewrite(void *arg) {
    struct buf *b=arg;
    fputs("cache-rewrite worker: enter\n",stderr);fflush(stderr);
    if(mprotect(b->base,b->len,PROT_READ|PROT_WRITE)) return (void*)1;
    b->target[0]=lo(0x2703);
    if(b->target[1]!=0xd503201f) b->target[1]=hi(0x4422);
    flush(b->target,b->target+3);
    int failed=mprotect(b->base,b->len,PROT_READ|PROT_EXEC)!=0;
    fputs("cache-rewrite worker: return\n",stderr);fflush(stderr);
    return (void*)(intptr_t)failed;
}
int main(int argc,char **argv) {
    int first=0,last=3;
    if(argc==2 && argv[1][0]>='0' && argv[1][0]<='2' && !argv[1][1]) {
        first=argv[1][0]-'0';last=first+1;
    } else if(argc!=1) return 2;
    long page=sysconf(_SC_PAGESIZE); if(page<=0) return 2;
    int all=1; struct buf held[3];
    for(int idx=first;idx<last;idx++) {
        struct buf *b=&held[idx]; b->len=2*(size_t)page;
        b->base=mmap(NULL,b->len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if(b->base==MAP_FAILED) return 3;
        b->target=(uint32_t*)(b->base+(idx==1 ? page-4:64));
        b->neighbor=(uint32_t*)(b->base+256);
        b->entry=b->target-(idx==1 ? 12:0);
        for(uint32_t *p=b->entry;p<b->target;++p) *p=0x11000529; /* add w9,w9,#1 */
        b->target[0]=lo(0x1122); b->target[1]=idx==1 ? hi(0x3344):0xd503201f;
        /* A three-word leaf can stay below the optimizer's normal minimum
         * length forever. Exercise a real value-carrying region; no changed
         * optimizer thresholds and no fabricated perf-map evidence. */
        for(unsigned j=0;j<8;j++) {
            b->target[2+2*j]=0x11000400;  /* add w0,w0,#1 */
            b->target[3+2*j]=0x51000400;  /* sub w0,w0,#1 */
        }
        b->target[18]=0xd65f03c0;
        b->neighbor[0]=lo(0x7365); b->neighbor[1]=0xd65f03c0;
        flush(b->base,b->base+b->len);
        if(mprotect(b->base,b->len,PROT_READ|PROT_EXEC)) return 4;
        leaf f=(leaf)(void*)b->entry,neighbor=(leaf)(void*)b->neighbor;
        unsigned expected=idx==1 ? 0x33441122:0x1122, after=idx==1 ? 0x44222703:0x2703;
        fprintf(stderr,"cache-rewrite case=%d phase=warm\n",idx);fflush(stderr);
        int before_ok=1;
        for(unsigned j=0;j<12288;j++) before_ok &= f()==expected && neighbor()==0x7365;
        printf("HOT %d %" PRIxPTR " %" PRIxPTR " %u %d\n",idx,(uintptr_t)b->entry,(uintptr_t)b->target,idx==1?2:1,before_ok);
        fflush(stdout);
        char go; if(read(0,&go,1)!=1 || go!='g')return 5;
        fprintf(stderr,"cache-rewrite case=%d phase=write\n",idx);fflush(stderr);
        void *err=NULL;
        if(idx==2) {
            pthread_t t;
            if(pthread_create(&t,NULL,rewrite,b)) return 6;
            fputs("cache-rewrite parent: created\n",stderr);fflush(stderr);
            if(pthread_join(t,&err)) return 6;
            fputs("cache-rewrite parent: joined\n",stderr);fflush(stderr);
            asm volatile("isb":::"memory");
        } else err=rewrite(b);
        if(err) return 7;
        fprintf(stderr,"cache-rewrite case=%d phase=execute-updated\n",idx);fflush(stderr);
        unsigned got=f(), guard=neighbor();
        printf("RESULT %d %08x %08x %08x\n",idx,after,got,guard);fflush(stdout);
        all &= before_ok && got==after && guard==0x7365;
    }
    for(int i=first;i<last;i++) munmap(held[i].base,held[i].len);
    return !all;
}
