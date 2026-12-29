/* SPDX-License-Identifier: Apache-2.0 */
/* A program whose writable data is all zeros at the start. The linker gives it a
 * PT_LOAD with memory but no bytes in the file, as any program without
 * initialized data has. It writes one record: the bytes that were not zero, and
 * the sum of two bytes written at both ends of that memory. */
#include <stdint.h>

#if !defined(__aarch64__)
#error Build this guest program on the AArch64 reference runner.
#endif

static volatile unsigned char area[3 * 65536];

__asm__(".text\n.balign 4\n.global _start\n.type _start, %function\n_start:\n"
        "ldr x0, [sp]\nldr x1, [sp, #16]\nb zero_filesz_main\n"
        ".size _start, .-_start\n");

static long call3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile ("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
}

__attribute__((noreturn)) void zero_filesz_main(long argc, const char *arg);
void zero_filesz_main(long argc, const char *arg) {
    int negative = argc == 2 && arg[0] == 'n' && arg[1] == 'e' && arg[2] == 'g' && arg[3] == '-';
    uint64_t dirty = 0;
    for (unsigned i = 0; i < sizeof(area); ++i) dirty += area[i] != 0;
    area[0] = negative ? 0x11 : 0x5a;
    area[sizeof(area) - 1] = 0xa5;
    /* As struct result in syscalls.c: mmap/820. */
    struct { uint32_t nr, number; int64_t value; uint32_t thread, round; } row = {
        222, 820, (int64_t)(dirty * 65536 + area[0] + area[sizeof(area) - 1]), 0, 0};
    _Static_assert(sizeof(row) == 24, "record format");
    long status = call3(64, 1, (long)&row, sizeof(row)) == (long)sizeof(row) ? 37 : 111;
    for (;;) (void)call3(94, status, 0, 0);
}
