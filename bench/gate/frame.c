// A game that rests at 60 frames per second: every frame calls <funcs> different small functions once each and
// sleeps. <warm> frames run without a pause before. Prints the CPU time of the thread and of the process, in us per frame, for every window of <win> seconds.
#include "sys.h"
void* memcpy(void* restrict d, const void* restrict s, size_t n) { u8* a = d; const u8* b = s; while (n--) { *a++ = *b++; __asm__ volatile("" ::: "memory"); } return d; }
void* memset(void* d, int c, size_t n) { u8* a = d; while (n--) { *a++ = c; __asm__ volatile("" ::: "memory"); } return d; }
int memcmp(const void* a, const void* b, size_t n) { const u8 *x = a, *y = b; while (n--) { if (*x != *y) return *x - *y; x++; y++; } return 0; }
enum { FUNCS = 16384, STRIDE = 256, CODE = FUNCS * STRIDE };
typedef long (*Fn)(u64* mem, long v);
static u64 mem[64];
static u32* code;
static u16 order[FUNCS];
static u32 rng = 71;
static u32 rnd(void) { return rng = rng * 1664525u + 1013904223u; }
// Leaf functions of 5 to 28 instructions: loads, stores, arithmetic, a select, a branch, scalar FP.
static u32 gen(u32* p, u32 r) {
  u32 n = 0, blocks = 1 + (r & 3);
  for (u32 b = 0; b < blocks; b++, r = r * 1664525u + 1013904223u) {
    u32 off = (r >> 8 & 63) << 10, imm = (r >> 14 & 4095) << 10;
    switch (r >> 29) {
      case 0: case 1: p[n++] = 0xf9400002 | off; p[n++] = 0x8b020021; p[n++] = 0x91000021 | imm; p[n++] = 0xf9000001 | off; break;          // ldr x2; add; add #; str
      case 2: case 3: p[n++] = 0xf100001f | imm | 1 << 5; p[n++] = 0x9a81a423; p[n++] = 0xca030c21; p[n++] = 0xd3440c22 | 0xf000; p[n++] = 0x8b020021; break;  // cmp x1,#; csinc; eor; ubfx; add
      case 4: p[n++] = 0xf9400002 | off; p[n++] = 0xb4000062; p[n++] = 0xd1000442; p[n++] = 0xf9000002 | off; p[n++] = 0x8b020021; break;   // ldr; cbz +12; sub; str; add
      case 5: p[n++] = 0x9b017c22; p[n++] = 0x8b428421; p[n++] = 0x92409c21; break;                                                        // mul; add lsr #33; and
      default: p[n++] = 0x9e620020; p[n++] = 0x1e602800; p[n++] = 0x9e780002; p[n++] = 0xca020421; break;                                  // scvtf d0; fadd; fcvtzs; eor lsl
    }
  }
  p[n++] = 0xd65f03c0;
  return n;
}
static void setup(void) {
  if (code) return;
  code = (u32*)sys(SYS_mmap, 0, CODE, 7, 0x22, -1, 0);
  for (u32 i = 0; i < FUNCS; i++) { gen(code + i * (STRIDE / 4), rnd()); order[i] = i; }
  for (u32 i = FUNCS - 1; i; i--) { u32 j = (rnd() >> 8) % (i + 1); u16 t = order[i]; order[i] = order[j]; order[j] = t; }
  for (int i = 0; i < 64; i++) mem[i] = i;
  __asm__ volatile("dsb ish\n isb\n");
}
static long call_all(long h, u32 funcs) {
  for (u32 i = 0; i < funcs; i++) h += ((Fn)(code + order[i] * (STRIDE / 4)))(mem, h & 0xffff);
  return h;
}
static u64 cpu(int clock) { u64 t[2]; sys(SYS_clock, clock, (long)t, 0, 0, 0, 0); return t[0] * 1000000000ull + t[1]; }
static u64 usage(int i) { u64 r[18]; sys(sizeof(long) == 8 ? 165 : 0, 1, (long)r, 0, 0, 0, 0); return i == 8 ? r[8] : r[i] * 1000000 + r[i + 1]; }
static u32 num(const char* a) { u32 n = 0; while (*a) n = n * 10 + *a++ - '0'; return n; }
static void run(long* sp) {
  int argc = sp[0]; char** argv = (char**)(sp + 1);
  u32 funcs = argc > 1 ? num(argv[1]) : 6000, secs = argc > 2 ? num(argv[2]) : 40, win = argc > 3 ? num(argv[3]) : 5, warm = argc > 4 ? num(argv[4]) : 0, fps = 60;
  setup(); long h = 1; for (u32 i = 0; i < warm; i++) h = call_all(h, funcs);
  if (argc > 5) for (u32 i = funcs - 1; i; i--) { u32 j = (rnd() >> 8) % (i + 1); u16 t = order[i]; order[i] = order[j]; order[j] = t; }  /* another order than the one it was optimized in */ char l[128];
  if (!secs) {  // no pause: evict the caches between frames instead, and print the median and the lowest time of a frame in ns
    enum { N = 301, SIZE = 24 << 20 }; static u32 t[N]; volatile u8* junk = (u8*)sys(SYS_mmap, 0, SIZE, 3, 0x22, -1, 0);
    for (int i = 0; i < N; i++) {
      for (u32 j = 0; j < SIZE; j += 64) junk[j]++;
      u64 b = now(); h = call_all(h, funcs); u32 d = now() - b; int k = i; while (k && t[k - 1] > d) t[k] = t[k - 1], k--; t[k] = d;
    }
    size_t n = put_num(l, t[N / 2] / funcs); l[n++] = '.'; n += put_num(l + n, t[N / 2] * 10ull / funcs % 10); l[n++] = ' '; n += put_num(l + n, t[0] / funcs); l[n++] = ' '; n += put_num(l + n, (u32)h); l[n++] = '\n'; out(l, n);
    sys(SYS_exit, 0, 0, 0, 0, 0, 0);
  }
  u64 next = now();
  for (u32 w = 0; w < secs / win; w++) {
    u64 pr = cpu(2), us = usage(0), ks = usage(2), mf = usage(8), work = 0, worst = 0, worst_at = 0;
    for (u32 f = 0; f < win * fps; f++) {
      u64 b = now(); h = call_all(h, funcs); b = now() - b; work += b; if (b > worst) worst = b, worst_at = w * win * fps + f; next += 1000000000ull / fps; u64 t = now();
      if (next > t) { u64 d[2] = {(next - t) / 1000000000ull, (next - t) % 1000000000ull}; sys(101, (long)d, 0, 0, 0, 0, 0); } else next = t;
    }
    // Per frame: wall time of the calls, user and system time of the thread, time of the process, in us; page faults of the window
    u64 v[] = {work / 1000, usage(0) - us, usage(2) - ks, (cpu(2) - pr) / 1000, (usage(8) - mf) * win * fps};
    size_t n = put_num(l, (w + 1) * win);
    for (int i = 0; i < 5; i++) { l[n++] = i ? '/' : ' '; n += put_num(l + n, v[i] / (win * fps)); }
    l[n++] = '^'; n += put_num(l + n, worst / 1000); l[n++] = '@'; n += put_num(l + n, worst_at);
    l[n++] = '\n'; out(l, n);
  }
  size_t n = put_num(l, (u32)h); l[n++] = '\n'; out(l, n);
  sys(SYS_exit, 0, 0, 0, 0, 0, 0); __builtin_unreachable();
}
__asm__(".globl _start\n_start: mov x0, sp\n and sp, x0, #-16\n b start_c\n");
__attribute__((used)) void start_c(long* sp) { run(sp); }
