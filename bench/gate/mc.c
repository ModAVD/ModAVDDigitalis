// Scaling over threads. mc <scenario> <threads> <milliseconds>: prints "<scenario> <threads> <operations per millisecond, all threads> <slowest thread's share in %>".
#include "sys.h"
void* memcpy(void* restrict d, const void* restrict s, size_t n) { u8* a = d; const u8* b = s; while (n--) { *a++ = *b++; __asm__ volatile("" ::: "memory"); } return d; }
void* memset(void* d, int c, size_t n) { u8* a = d; while (n--) { *a++ = c; __asm__ volatile("" ::: "memory"); } return d; }
int memcmp(const void* a, const void* b, size_t n) { const u8 *x = a, *y = b; while (n--) { if (*x != *y) return *x - *y; x++; y++; } return 0; }
enum { MAX = 16 };
static struct { _Alignas(256) u64 ops, data[24]; } T[MAX];
static _Alignas(256) u64 shared; static _Alignas(256) u32 lock; static _Alignas(256) u64 guarded[4]; static _Alignas(256) volatile int go, stop, started, done;
static int scenario;
#if defined(__aarch64__)
enum { N_yield = 124, N_exit1 = 93, FRESH = 1 };
long spawn(void (*fn)(long), long id, void* stack, void* tls);
__asm__(".globl spawn\nspawn: stp x0, x1, [x2, #-16]!\n mov x1, x2\n mov x2, #0\n mov x4, #0\n mov x0, #0x0f00\n movk x0, #0x000d, lsl #16\n mov x8, #220\n svc 0\n cbz x0, 1f\n ret\n"
        "1: ldp x9, x0, [sp], #16\n mov x29, #0\n mov x30, #0\n blr x9\n mov x0, #0\n mov x8, #93\n svc 0\n");
static inline void add_lse(u64* p) { u64 o; __asm__ volatile(".arch_extension lse\n ldaddal %2, %0, %1" : "=r"(o), "+Q"(*p) : "r"(1ul) : "memory"); }
static inline void add_llsc(u64* p) { u64 o; u32 f; __asm__ volatile("1: ldaxr %0, %2\n add %0, %0, #1\n stlxr %w1, %0, %2\n cbnz %w1, 1b" : "=&r"(o), "=&r"(f), "+Q"(*p) :: "memory"); }
static u32 rng = 71; static u32 rnd(u32* s) { return *s = *s * 1664525u + 1013904223u; }
enum { INSNS = 16 };
static void gen(u32* p, u32* s) {
  for (u32 n = 0; n < INSNS - 1; n++) { u32 r = rnd(s), k = r >> 24; p[n] = k < 90 ? 0xf9400002 | (r >> 8 & 15) << 10 : k < 150 ? 0x8b020021 : k < 200 ? 0xca010c23 : 0xd3440c22 | 0xf000; }
  p[INSNS - 1] = 0xd65f03c0;
}
#else
enum { N_yield = 24, N_exit1 = 60, FRESH = 0 };
long spawn(void (*fn)(long), long id, void* stack, void* tls);
__asm__(".globl spawn\nspawn: mov %rdi,-16(%rdx)\n mov %rsi,-8(%rdx)\n lea -16(%rdx),%rsi\n mov $0x50f00,%edi\n xor %edx,%edx\n xor %r10d,%r10d\n xor %r8d,%r8d\n mov $56,%eax\n syscall\n test %rax,%rax\n jz 1f\n ret\n1: pop %rax\n pop %rdi\n call *%rax\n xor %edi,%edi\n mov $60,%eax\n syscall\n");
static inline void add_lse(u64* p) { __atomic_fetch_add(p, 1, 5); }
static inline void add_llsc(u64* p) { u64 o = *p; while (!__atomic_compare_exchange_n(p, &o, o + 1, 1, 5, 0)) {} }
#endif
static NOINLINE u64 mix(u64 h, u64* d) { for (int i = 0; i < 64; i++) { h ^= d[i & 15]; h *= 0x9E3779B97F4A7C15ull; h ^= h >> 29; d[i & 15] += h; } return h; }
static void worker(long id) {
  u64* d = T[id].data; u64 h = id, n = 0; __atomic_fetch_add(&started, 1, 5); while (!go) sys(N_yield, 0, 0, 0, 0, 0, 0);
  switch (scenario) {
    case 'c': while (!stop) { for (int i = 0; i < 16; i++) h = mix(h, d); n += 16; } break;
    case 'a': while (!stop) { for (int i = 0; i < 256; i++) add_lse(d); n += 256; } break;
    case 'A': while (!stop) { for (int i = 0; i < 256; i++) add_lse(&shared); n += 256; } break;
    case 'x': while (!stop) { for (int i = 0; i < 256; i++) add_llsc(d); n += 256; } break;
    case 'X': while (!stop) { for (int i = 0; i < 256; i++) add_llsc(&shared); n += 256; } break;
    case 'r': while (!stop) { for (int i = 0; i < 256; i++) __atomic_store_n(d + (i & 7), i, __ATOMIC_RELEASE); n += 256; } break;
    case 'l': while (!stop) { for (int i = 0; i < 16; i++) { while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) while (__atomic_load_n(&lock, __ATOMIC_RELAXED)) __asm__ volatile("" ::: "memory"); guarded[0]++; guarded[1] += h; __atomic_store_n(&lock, 0, __ATOMIC_RELEASE); h = mix(h, d); } n += 16; } break;
#if defined(__aarch64__)
    case 'f': case 'g': {  // new code all the time: each function runs 3 times, or 2,000 times to gear up
      u32 s = 1234567 * (id + 1); int calls = scenario == 'f' ? 3 : 2000; u32 *b = 0, k = 1 << 14;
      while (!stop) { if (k == 1 << 14) { b = (u32*)sys(SYS_mmap, 0, 1 << 20, 7, 0x22, -1, 0); k = 0; } u32* p = b + k++ * 16; gen(p, &s); for (int i = 0; i < calls; i++) h += ((long (*)(u64*, long))p)(d, h & 0xffff); n++; } break; }
    case 's': {  // the same new functions on all threads
      static u32* volatile block[64]; static u32 turn; u32 k = 0;
      while (!stop && k < 64 << 14) { u32 b = k >> 14; if (!(k & 16383)) { while (!block[b] && !stop) { u32 e = b; if (__atomic_compare_exchange_n(&turn, &e, b + 1, 0, 5, 5)) { u32* m = (u32*)sys(SYS_mmap, 0, 1 << 20, 7, 0x22, -1, 0); u32 s = b + 1; for (int i = 0; i < 1 << 14; i++) gen(m + i * 16, &s); block[b] = m; } } if (stop) break; } u32* p = block[b] + (k & 16383) * 16; for (int i = 0; i < 3; i++) h += ((long (*)(u64*, long))p)(d, h & 0xffff); k++; n++; } break; }
#endif
  }
  d[20] = h; T[id].ops = n; __atomic_fetch_add(&done, 1, 5);
}
static int num(const char* s) { int v = 0; while (*s) v = v * 10 + *s++ - '0'; return v; }
static void run(long* sp) {
  char** av = (char**)(sp + 1); scenario = av[1][0]; int t = num(av[2]), ms = num(av[3]);
  for (long i = 0; i < t; i++) { u8* s = (u8*)sys(SYS_mmap, 0, 1 << 18, 3, 0x22, -1, 0); spawn(worker, i, s + (1 << 17), s + (3 << 16)); }
  while (started != t) sys(N_yield, 0, 0, 0, 0, 0, 0);
  u64 b = now(); go = 1; long ts[2] = {ms / 1000, ms % 1000 * 1000000l};
#if defined(__aarch64__)
  sys(101, (long)ts, 0, 0, 0, 0, 0);
#else
  sys(35, (long)ts, 0, 0, 0, 0, 0);
#endif
  stop = 1; b = now() - b; while (done != t) sys(N_yield, 0, 0, 0, 0, 0, 0);
  u64 n = 0, least = ~0ull; for (int i = 0; i < t; i++) { n += T[i].ops; if (T[i].ops < least) least = T[i].ops; }
  char l[128]; size_t k = 0; l[k++] = scenario; l[k++] = ' '; k += put_num(l + k, t); l[k++] = ' '; k += put_num(l + k, n * 1000000 / b); l[k++] = ' '; k += put_num(l + k, n ? least * t * 100 / n : 0); l[k++] = '\n'; out(l, k);
  sys(SYS_exit, 0, 0, 0, 0, 0, 0); __builtin_unreachable();
}
#if defined(__aarch64__)
__asm__(".globl _start\n_start: mov x0, sp\n and sp, x0, #-16\n b start_c\n");
#else
__asm__(".globl _start\n_start: mov %rsp,%rdi\n and $-16,%rsp\n call start_c\n");
#endif
__attribute__((used)) void start_c(long* sp) { run(sp); }
