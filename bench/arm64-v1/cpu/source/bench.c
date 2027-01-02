// CPU throughput inside the same Android guest. See build.sh for both ABIs.
#include <stdint.h>

// Link directly to 64-bit Bionic so the probe also builds without an NDK.
struct timestamp { long sec, nsec; };
extern int clock_gettime(int, struct timestamp *);
extern int printf(const char *, ...);
extern void exit(int) __attribute__((noreturn));

static uint64_t now(void) {
    struct timestamp t;
    if (clock_gettime(1 /* CLOCK_MONOTONIC */, &t)) exit(1);
    return (uint64_t)t.sec * 1000000000 + t.nsec;
}

#ifdef __x86_64__
#define WITH_FMA __attribute__((target("fma"), noinline))
static int has_fma(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    const unsigned required = (1u << 12) | (1u << 27) | (1u << 28); // FMA, OSXSAVE, AVX
    if ((ecx & required) != required) return 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    return (eax & 6) == 6; // OS saves XMM + YMM
}
#else
#define WITH_FMA __attribute__((noinline))
static int has_fma(void) { return 1; } // AArch64
#endif

static volatile uint32_t integer_result;
static void integer_loop(uint32_t v) {
    for (unsigned i = 0; i < 2000000; ++i) {
        v += v << 5;
        v ^= v >> 9;
        v += i;
    }
    integer_result = v;
}

enum { POINTS = 4096 };
static float x[POINTS], y[POINTS], z[POINTS], out[POINTS];

// Same attenuation calculation with and without explicit fused rounding.
// Inlining specializes both versions so the inner loop has no mode dispatch.
static inline __attribute__((always_inline)) void lights(unsigned seed, int fused) {
    for (unsigned k = 0; k < 256; ++k) {
        float center = (k + seed) / 256.0f;
        for (unsigned i = 0; i < POINTS; ++i) {
            float dx = x[i] - center, dy = y[i] + center, dz = z[i] - 0.5f;
            float d2 = fused ? __builtin_fmaf(dz, dz, __builtin_fmaf(dy, dy, dx*dx))
                             : dx*dx + dy*dy + dz*dz;
            float value = fused ? __builtin_fmaf(0.1f, out[i], 1.0f) : 1.0f + 0.1f*out[i];
            out[i] = value / (1.0f + d2);
        }
    }
}

static __attribute__((noinline)) void fp32_loop(unsigned seed) { lights(seed, 0); }
static WITH_FMA void fma_loop(unsigned seed) { lights(seed, 1); }

static uint32_t checksum(void) {
    uint32_t hash = 0;
    for (unsigned i = 0; i < POINTS; ++i) {
        uint32_t bits;
        __builtin_memcpy(&bits, &out[i], sizeof(bits));
        hash = hash * 33 + bits;
        out[i] = 0;
    }
    return hash;
}

#ifdef __x86_64__
__attribute__((force_align_arg_pointer))
#endif
void _start(void) {
    const int fma = has_fma();
    for (unsigned i = 0; i < POINTS; ++i) {
        x[i] = (i % 251) / 256.0f;
        y[i] = (i % 257) / 256.0f;
        z[i] = (i % 47) / 64.0f;
    }
    for (unsigned t = 0; t < 10; ++t) {
        uint64_t start = now();
        integer_loop(17 + t);
        uint64_t int_ns = now() - start;
        start = now();
        fp32_loop(t);
        uint64_t fp_ns = now() - start;
        uint32_t fp_hash = checksum();
        uint64_t fma_ns = 0;
        uint32_t fma_hash = 0;
        if (fma) {
            start = now();
            fma_loop(t);
            fma_ns = now() - start;
            fma_hash = checksum();
        }
        // Zero time and checksum mark unsupported FMA on the baseline x86 CPU.
        printf("trial %u %lu %lu %lu %u %u %u\n", t, (unsigned long)int_ns,
               (unsigned long)fp_ns, (unsigned long)fma_ns, integer_result, fp_hash, fma_hash);
    }
    exit(0);
}
