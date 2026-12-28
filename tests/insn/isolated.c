/* SPDX-License-Identifier: Apache-2.0
 * Hosted CI only. One process measures one instruction word (isolated.py).
 * Freestanding: the linker script fixes every address, so a wrong jump lands
 * where nothing is executable or on a breakpoint, never in code that happens to be near.
 * The signal handler only reads its frame. It leaves through this program's own
 * checkpoint and never edits the interrupted context. */
#define _GNU_SOURCE
#include <asm/sigcontext.h>
#include <asm/unistd.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>

enum { FALL = 1, TAKEN, SIGNAL, LOOP };
enum { STUCK_SAMPLES = 5 };

struct record {
    uint64_t kind, sig, code, pc, addr, sp, nzcv, fpsr, fpcr, pad, x[31], fpsimd;
    unsigned char v[32][16];
    uint64_t dczid, zero_at, zero_len, dirtied;
};
_Static_assert(offsetof(struct record, x) == 80, "x");
_Static_assert(offsetof(struct record, v) == 336, "v");
_Static_assert(sizeof(struct record) == RECORD, "record");

struct kernel_action {
    void (*handler)(int, siginfo_t *, void *);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

_Alignas(16) struct record given, seen;
_Alignas(4096) unsigned char arena[12288];
_Alignas(16) unsigned char main_stack[65536], test_stack[16384];
static _Alignas(16) unsigned char signal_stack[524288];
extern void (*const starts[NENT])(void);
extern void enter(void (*start)(void));
extern _Noreturn void back(void);
static volatile sig_atomic_t active;
static volatile uint64_t last_pc;
static volatile unsigned same_pc;

/* The compiler may still emit calls to these. */
void *memcpy(void *to, const void *from, size_t n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    while (n--) *t++ = *f++;
    return to;
}
void *memset(void *to, int c, size_t n) {
    unsigned char *t = to;
    while (n--) *t++ = (unsigned char)c;
    return to;
}

static long call(long number, long a, long b, long c, long d) {
    register long x8 asm("x8") = number;
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return x0;
}
static _Noreturn void leave(int status) {
    for (;;) call(__NR_exit_group, status, 0, 0, 0);
}

static void on_signal(int sig, siginfo_t *info, void *raw) {
    const mcontext_t *mc = &((const ucontext_t *)raw)->uc_mcontext;
    if (!active) {
        if (sig == SIGALRM) return;
        leave(90); /* a fault outside the measured code is a harness failure */
    }
    if (sig == SIGALRM) {
        /* Guest code resumes between two samples. Only a program that is still
         * at one PC after several of them is reported as a loop. */
        if (!same_pc || mc->pc != last_pc) {
            last_pc = mc->pc;
            same_pc = 1;
            return;
        }
        if (++same_pc < STUCK_SAMPLES) return;
    }
    active = 0;
    seen.kind = sig == SIGALRM ? LOOP : SIGNAL;
    seen.sig = (uint64_t)sig;
    seen.code = (uint64_t)(int64_t)info->si_code;
    seen.pc = mc->pc;
    seen.addr = sig == SIGALRM ? 0 : (uint64_t)info->si_addr;
    seen.sp = mc->sp;
    seen.nzcv = mc->pstate & 0xf0000000u;
    for (unsigned i = 0; i < 31; i++) seen.x[i] = mc->regs[i];
    const unsigned char *p = mc->__reserved, *end = p + sizeof(mc->__reserved);
    while ((size_t)(end - p) >= sizeof(struct _aarch64_ctx)) {
        const struct _aarch64_ctx *h = (const void *)p;
        if (!h->magic || h->size < sizeof(*h) || (h->size & 15) || h->size > (size_t)(end - p)) break;
        if (h->magic == FPSIMD_MAGIC && h->size >= sizeof(struct fpsimd_context)) {
            const struct fpsimd_context *fp = (const void *)p;
            seen.fpsr = fp->fpsr;
            seen.fpcr = fp->fpcr;
            memcpy(seen.v, fp->vregs, sizeof(seen.v));
            seen.fpsimd = 1;
            break;
        }
        p += h->size;
    }
    unsigned long none = 0;
    if (call(__NR_rt_sigprocmask, SIG_SETMASK, (long)&none, 0, 8)) leave(91);
    back();
}

static int take(void *to, size_t n) {
    size_t done = 0;
    while (done < n) {
        long r = call(__NR_read, 0, (long)((char *)to + done), (long)(n - done), 0);
        if (r == -4) continue; /* EINTR */
        if (r <= 0) return 0;
        done += (size_t)r;
    }
    return 1;
}
static void give(const void *from, size_t n) {
    size_t done = 0;
    while (done < n) {
        long r = call(__NR_write, 1, (long)((const char *)from + done), (long)(n - done), 0);
        if (r == -4) continue;
        if (r <= 0) leave(92);
        done += (size_t)r;
    }
}

static void timer(long first_us, long every_us) {
    const long value[4] = {0, every_us, 0, first_us}; /* struct itimerval */
    if (call(__NR_setitimer, 0 /* ITIMER_REAL */, (long)value, 0, 0)) leave(93);
}

static void one(unsigned index) {
    memset(&seen, 0, sizeof(seen));
    same_pc = 0;
    active = 1;
    enter(starts[index]);
    active = 0;
}

static void measure(unsigned index) {
    uint64_t dczid;
    asm volatile("mrs %0,dczid_el0" : "=r"(dczid));
    memset(arena, 0xa5, sizeof(arena));
    give("S", 1); /* the per-input clock of the parent starts here */
    timer(500000, 100000);
    one(index);
    timer(0, 0);
    seen.dczid = dczid;
    size_t i = 0;
    while (i < sizeof(arena) && arena[i]) i++;
    if (i < sizeof(arena)) seen.zero_at = i;
    while (i < sizeof(arena) && !arena[i]) {
        i++;
        seen.zero_len++;
    }
    for (size_t j = 0; j < sizeof(arena); j++) seen.dirtied += arena[j] != 0xa5;
    seen.dirtied -= seen.zero_len;
    give(&seen, sizeof(seen));
}

_Noreturn void run(void) {
    const stack_t stack = {.ss_sp = signal_stack, .ss_size = sizeof(signal_stack)};
    if (call(__NR_sigaltstack, (long)&stack, 0, 0, 0)) leave(94);
    static const int signals[] = {SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGALRM};
    for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        const struct kernel_action action = {on_signal, SA_SIGINFO | SA_ONSTACK, 0, 0};
        if (call(__NR_rt_sigaction, signals[i], (long)&action, 0, 8)) leave(95);
    }
    for (;;) {
        uint64_t head[2]; /* entry index, number of unmeasured warm-up calls */
        if (!take(head, sizeof(head))) leave(0);
        if (head[0] >= NENT || head[1] > 100000 || !take(&given, sizeof(given))) leave(96);
        if (!head[1]) {
            measure((unsigned)head[0]);
            continue;
        }
        int clean = 1;
        for (uint64_t i = 0; i < head[1] && clean; i++) {
            one((unsigned)head[0]);
            clean = seen.kind == FALL || seen.kind == TAKEN;
        }
        give(clean ? "W" : "X", 1);
    }
}
