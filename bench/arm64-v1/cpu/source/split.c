// Independent diagnostic. Link the original object files into a separate
// driver to time each operation. Not a CoreMark score or a performance run.
#include "coremark.h"
#include <time.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
extern list_head *core_list_find(list_head *,list_data *);
extern list_head *core_list_reverse(list_head *);
extern ee_s32 cmp_idx(list_data *,list_data *,core_results *);
extern list_head *core_list_mergesort(list_head *,ee_s32 (*)(list_data *,list_data *,core_results *),core_results *);
extern enum CORE_STATE core_state_transition(ee_u8 **,ee_u32 *);
static unsigned long ns(void) {
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)) exit(1);
    return (unsigned long)ts.tv_sec*1000000000UL+ts.tv_nsec;
}
static uint32_t step(uint32_t h,uint32_t value) {return (h^value)*16777619u;}
static uint32_t hashlist(list_head *x){
    unsigned n=0;
    uint32_t h=2166136261u;
    for(;x;x=x->next) {
        if(n++ >=256) exit(2);
        h=step(step(h,(uint16_t)x->info->idx),(uint16_t)x->info->data16);
    }
    if(n<20) exit(3);
    return h;
}
enum { LENGTH=2000/3 };
int main(void) {
    list_head *mem=calloc(1,LENGTH);
    ee_u8 *text=calloc(1,LENGTH+64);
    if(!mem||!text) return 4;
    for(unsigned j=0; j<10; ++j) {
        int seed=j%2?0x3415:0;
        list_head *list=core_list_init(LENGTH,mem,seed);
        core_init_state(LENGTH,seed,text);
        unsigned long t[5],a;
        uint32_t h[5]={0};
        uint32_t initial=hashlist(list);
        a=ns();
        for(int i=0;i<32768;i++) list=core_list_reverse(list);
        t[0]=ns()-a;
        h[0]=hashlist(list);
        if(initial!=h[0]) return 5;
        a=ns();
        for(unsigned i=0;i<32768;i++){
            const unsigned x=i+j;
            list_data key={(ee_s16)(x&255),x&1?-1:(ee_s16)((x>>1)&31)};
            list_head *node=core_list_find(list,&key);
            h[1]=step(h[1],node? (uint16_t)node->info->idx:0xffffu);
        }
        t[1]=ns()-a;
        a=ns();
        for(int i=0;i<2048;i++){
            list=core_list_reverse(list);
            list=core_list_mergesort(list,cmp_idx,NULL);
        }
        t[2]=ns()-a;
        h[2]=hashlist(list);
        if(h[2]!=initial) return 6;
        ee_u32 counts[NUM_CORE_STATES]={0},states[NUM_CORE_STATES]={0};
        a=ns();
        for(int i=0;i<2048;i++){
            ee_u8 *it=text;
            while(*it) states[core_state_transition(&it,counts)]++;
        }
        t[3]=ns()-a;
        for(int i=0;i<NUM_CORE_STATES;i++) h[3]=step(step(h[3],counts[i]),states[i]);
        ee_u16 crc=0;
        a=ns();
        for(int i=0;i<1024;i++) crc=core_bench_state(LENGTH,text,seed,seed,17+(i&15),crc);
        t[4]=ns()-a;
        h[4]=crc;
        printf("trial %u %lu %lu %lu %lu %lu %u %u %u %u %u\n",j,t[0],t[1],t[2],t[3],t[4],h[0],h[1],h[2],h[3],h[4]);
    }
    free(mem);free(text);
    return 0;
}
