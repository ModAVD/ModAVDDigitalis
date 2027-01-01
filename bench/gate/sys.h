// Minimal freestanding Linux layer shared by both architectures.
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t i32; typedef int64_t i64;
#define NOINLINE __attribute__((noinline))
#if defined(__aarch64__)
enum { SYS_write = 64, SYS_clock = 113, SYS_exit = 94, SYS_mmap = 222 };
static long sys(long n, long a, long b, long c, long d, long e, long f) {
  register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
  register long x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "cc", "memory");
  return x0;
}
#else
enum { SYS_write = 1, SYS_clock = 228, SYS_exit = 231, SYS_mmap = 9 };
static long sys(long n, long a, long b, long c, long d, long e, long f) {
  long r;
  register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "cc", "memory");
  return r;
}
#endif
static u64 now(void) {
  struct { long s, n; } t;
  sys(SYS_clock, 1, (long)&t, 0, 0, 0, 0);
  return (u64)t.s * 1000000000u + t.n;
}
static void out(const char* s, size_t n) { sys(SYS_write, 1, (long)s, n, 0, 0, 0); }
static size_t put_str(char* p, const char* s) { size_t n = 0; while (s[n]) { p[n] = s[n]; n++; } return n; }
static size_t put_num(char* p, u64 v) {
  char t[24]; size_t n = 0, i = 0;
  do { t[n++] = '0' + v % 10; v /= 10; } while (v);
  while (n) p[i++] = t[--n];
  return i;
}
NOINLINE void* memcpy(void* restrict d, const void* restrict s, size_t n);
NOINLINE void* memset(void* d, int c, size_t n);
NOINLINE int memcmp(const void* a, const void* b, size_t n);
