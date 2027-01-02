// Two variable-shift image kernels and a constant-shift control. All inputs are
// synthetic. One sample renders 64 tiles of 128x128 pixels (1,048,576 pixels).
#include <stdint.h>
struct stamp {long sec,nsec;};
extern int clock_gettime(int,struct stamp*);
extern int printf(const char *,...);
extern void exit(int) __attribute__((noreturn));

static uint64_t now(void) {
    struct stamp t;
    if(clock_gettime(1,&t)) exit(1);
    return (uint64_t)t.sec*1000000000+t.nsec;
}

enum { N = 128*128, TILES = 64 };
static uint32_t src[N], coordinates[N], dst[N];

static inline __attribute__((always_inline)) unsigned unorm10(unsigned mantissa,unsigned q) {
    // RGB9E5: mantissa * 2^(exponent - 24). Preserve one rounding bit
    // before clamping to 10-bit UNORM.
    unsigned scaled = (((mantissa*2046u) >> q) + 1u) >> 1;
    return scaled < 1023 ? scaled : 1023;
}

static inline __attribute__((always_inline)) void hdr(void) {
    for(unsigned i=0; i<N; i++) {
        unsigned p=src[i], e=p>>27;
        unsigned q=24-(e < 24 ? e : 24);
        unsigned r=unorm10(p&511,q), g=unorm10((p>>9)&511,q), b=unorm10((p>>18)&511,q);
        dst[i]=r | (g<<10) | (b<<20) | 0xc0000000u;
    }
}

static inline __attribute__((always_inline)) void alpha(void) {
    // Nearest sampling from 8x8 4-bit alpha tiles. Rows have been fetched
    // by the texture walker. Select the nibble and apply coverage to luma.
    for(unsigned i=0; i<N; i++) {
        unsigned coord=coordinates[i], row=src[i];
        unsigned opacity=(row >> ((coord&7)*4))&15;
        unsigned luma=(coord>>8)&255;
        dst[i]=(luma*opacity + 7)/15;
    }
}

static inline __attribute__((always_inline)) void rgb565(void) {
    // Expand RGB565 to 8 bits per channel by replicating the high bits.
    for(unsigned i=0; i<N; i++) {
        unsigned p=src[i], r=(p>>11)&31, g=(p>>5)&63, b=p&31;
        unsigned red=(r<<3)|(r>>2), green=(g<<2)|(g>>4), blue=(b<<3)|(b>>2);
        dst[i]=0xff000000u | (red<<16) | (green<<8) | blue;
    }
}

typedef void (*kernel)(void);
#define VERSION(label,attr) \
    static __attribute__((noinline)) attr void hdr_##label(void) { hdr(); } \
    static __attribute__((noinline)) attr void alpha_##label(void) { alpha(); } \
    static __attribute__((noinline)) attr void rgb_##label(void) { rgb565(); } \
    static const kernel label[] = {hdr_##label, alpha_##label, rgb_##label}
VERSION(base,);
#ifdef __x86_64__
VERSION(wide,__attribute__((target("avx2"))));
static int avx2(void) {
    unsigned a,b,c,d;
    __asm__("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(0));
    if(a<7) return 0;
    __asm__("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(1));
    if((c&0x18000000)!=0x18000000) return 0;
    __asm__ volatile("xgetbv" : "=a"(a),"=d"(d) : "c"(0));
    if((a&6)!=6) return 0;
    __asm__("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(7),"c"(0));
    return (b >> 5) & 1;
}
__attribute__((force_align_arg_pointer))
#endif
void _start(void) {
    const kernel *kernels=base;
#ifdef __x86_64__
    if(avx2()) kernels=wide;
    printf("backend %s\n",kernels==wide?"avx2":"baseline");
#else
    printf("backend neon\n");
#endif
    for(unsigned trial=0;trial<10;trial++) {
        for(unsigned i=0;i<N;i++) {
            unsigned x=i%128, y=i/128;
            unsigned r=(x*3+y+trial)&511, g=(y*4+trial*7)&511, b=(x*y+trial)&511;
            unsigned e=10+((x*5+y*3+trial)%17);
            src[i]=r|(g<<9)|(b<<18)|(e<<27);
            coordinates[i]=((x*13+trial+y*y)>>2)&7;
            coordinates[i]|=((x+3*y+trial)&255)<<8;
        }
        unsigned sums[3]={0};
        unsigned long times[3];
        for(unsigned k=0;k<3;k++) {
            uint64_t begin=now();
            for(unsigned tile=0;tile<TILES;tile++) {
                __asm__ volatile("":::"memory");
                kernels[k]();
            }
            times[k]=now()-begin;
            for(unsigned i=0;i<N;i++) sums[k]=sums[k]*33 + dst[i];
        }
        printf("trial %u %lu %lu %lu %u %u %u\n",trial,times[0],times[1],times[2],sums[0],sums[1],sums[2]);
    }
    exit(0);
}
