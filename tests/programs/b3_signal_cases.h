/* SPDX-License-Identifier: Apache-2.0 */
/* Included by the freestanding ARM64 probe after its raw syscall/record helpers.
 * Only ordinary signals in this case's own disposable process are used. */
#include <asm/siginfo.h>
#include <asm/sigcontext.h>
#include <asm/ucontext.h>

#define B3_USR1 (UINT64_C(1) << (SIGUSR1 - 1))
#define B3_USR2 (UINT64_C(1) << (SIGUSR2 - 1))
#define B3_STACK_BYTES 65536
/* Linux UAPI altstack flag; kernel asm/signal.h need not export SS_DISABLE. */
#define B3_SS_DISABLE 2
#define B3_FUTEX_WORD 0x13572468

/* Linux AArch64 kernel sigaction: separate restorer and eight-byte sigset. */
struct b3_action { uintptr_t handler; unsigned long flags; uintptr_t restorer; uint64_t mask; };
struct b3_stack { void *sp; int flags; unsigned pad; unsigned long size; };
_Static_assert(sizeof(struct b3_action) == 32, "AArch64 kernel sigaction");
_Static_assert(sizeof(struct b3_stack) == 24, "AArch64 kernel stack_t");

unsigned char b3_alt_stack[B3_STACK_BYTES] __attribute__((aligned(16)));
extern char b3_context_after[], b3_ill_site[], b3_ill_after[];
struct b3_restored {
    uint64_t x10, x11, nzcv, fpsr, fpcr, v0lo, v0hi;
};
extern long b3_trigger_context(long pid, long tid, long sig, struct b3_restored *out);
extern long b3_trigger_ill(void);
extern long spawn_b3_worker(long flags, void *stack, int *parent_tid, long tls, int *child_tid);

static long verified_host_pid;
static volatile unsigned legacy_calls, nested_order, interrupt_calls;
static int futex_shared_word;

static void clear_mask(void) {
    uint64_t empty = 0;
    if (SYS(rt_sigprocmask, SIG_SETMASK, &empty, 0, 8, 0, 0) != 0) finish(130);
}

static uint64_t current_mask(void) {
    uint64_t out = UINT64_MAX;
    if (SYS(rt_sigprocmask, SIG_BLOCK, 0, &out, 8, 0, 0) != 0) finish(131);
    return out;
}

static long get_verified_self(void) {
    /* The orchestrator writes its actual Popen PID atomically. Never send
     * tgkill to a positive PID obtained only from potentially wrong guest
     * results. Both main identities must agree with the independent receipt. */
    long fd;
    while ((fd = SYS(openat, AT_FDCWD, "host-pid", O_RDONLY, 0, 0, 0)) == -2) yield_guest();
    if (fd < 0) finish(132);
    long pid = 0;
    if (SYS(read, fd, &pid, sizeof(pid), 0, 0, 0) != (long)sizeof(pid)) finish(133);
    close_fd(fd);
    if (pid <= 0 || SYS(getpid, 0, 0, 0, 0, 0, 0) != pid ||
        SYS(gettid, 0, 0, 0, 0, 0, 0) != pid) finish(134);
    return pid;
}

void b3_legacy_handler(int sig) {
    if (sig == SIGUSR2) ++legacy_calls;
}

static void install_b3_action(int sig, uintptr_t handler, unsigned long flags, uint64_t mask) {
    struct b3_action sa = {handler, flags, 0, mask};
    if (SYS(rt_sigaction, sig, &sa, 0, 8, 0, 0) != 0) finish(135);
}

static void check_signal_actions(void) {
    clear_mask();
    verified_host_pid = get_verified_self();
    struct b3_action installed = {(uintptr_t)b3_legacy_handler, SA_RESTART, 0, B3_USR1};
    struct b3_action old = {0}, out = {0};
    REC(rt_sigaction, 1, SYS(rt_sigaction, SIGUSR2, &installed, &old, 8, 0, 0));
    REC(rt_sigaction, 2, old.handler);
    REC(rt_sigaction, 3, old.flags);
    REC(rt_sigaction, 4, old.mask);
    REC(rt_sigaction, 5, SYS(rt_sigaction, SIGUSR2, 0, &out, 8, 0, 0));
    REC(rt_sigaction, 6, out.handler);
    REC(rt_sigaction, 7, out.flags);
    REC(rt_sigaction, 8, out.restorer);
    REC(rt_sigaction, 9, out.mask);
    legacy_calls = 0;
    REC(tgkill, 1, SYS(tgkill, verified_host_pid, verified_host_pid, SIGUSR2, 0, 0, 0));
    REC(rt_sigaction, 10, legacy_calls);
    struct b3_action both = {1, 0, 0, 0};  /* SIG_IGN; same old/new address. */
    REC(rt_sigaction, 11, SYS(rt_sigaction, SIGUSR2, &both, &both, 8, 0, 0));
    REC(rt_sigaction, 12, both.handler);
    REC(rt_sigaction, 13, both.flags);
    REC(rt_sigaction, 14, both.mask);
    REC(rt_sigaction, 15, SYS(rt_sigaction, SIGUSR2, 0, &out, 8, 0, 0));
    REC(rt_sigaction, 16, out.handler);
    REC(tgkill, 2, SYS(tgkill, verified_host_pid, verified_host_pid, SIGUSR2, 0, 0, 0));
    REC(rt_sigaction, 17, legacy_calls);
    const struct b3_action dfl = {0};
    REC(rt_sigaction, 18, SYS(rt_sigaction, SIGUSR2, &dfl, 0, 8, 0, 0));
    REC(rt_sigaction, 19, SYS(rt_sigaction, SIGUSR2, 0, &out, 8, 0, 0));
    REC(rt_sigaction, 20, out.handler);
    REC(rt_sigaction, 21, SYS(rt_sigaction, SIGUSR2, &installed, 0, 1, 0, 0));
    REC(rt_sigaction, 22, SYS(rt_sigaction, 0, &installed, 0, 8, 0, 0));
    finish(EXIT_STATUS);
}

static void check_signal_mask(void) {
    clear_mask();
    uint64_t one = B3_USR1, two = B3_USR2, empty = 0, old = UINT64_MAX;
    REC(rt_sigprocmask, 1, SYS(rt_sigprocmask, SIG_BLOCK, &one, &old, 8, 0, 0));
    REC(rt_sigprocmask, 2, old);
    REC(rt_sigprocmask, 3, current_mask());
    REC(rt_sigprocmask, 4, SYS(rt_sigprocmask, SIG_BLOCK, &two, &old, 8, 0, 0));
    REC(rt_sigprocmask, 5, old);
    REC(rt_sigprocmask, 6, current_mask());
    REC(rt_sigprocmask, 7, SYS(rt_sigprocmask, SIG_UNBLOCK, &one, &old, 8, 0, 0));
    REC(rt_sigprocmask, 8, old);
    REC(rt_sigprocmask, 9, current_mask());
    REC(rt_sigprocmask, 10, SYS(rt_sigprocmask, SIG_SETMASK, &one, &old, 8, 0, 0));
    REC(rt_sigprocmask, 11, old);
    REC(rt_sigprocmask, 12, current_mask());
    REC(rt_sigprocmask, 13, SYS(rt_sigprocmask, SIG_SETMASK, &empty, &old, 8, 0, 0));
    REC(rt_sigprocmask, 14, old);
    REC(rt_sigprocmask, 15, current_mask());
    REC(rt_sigprocmask, 16, SYS(rt_sigprocmask, 3, &one, 0, 8, 0, 0));
    REC(rt_sigprocmask, 17, SYS(rt_sigprocmask, SIG_BLOCK, &one, 0, 1, 0, 0));
    uint64_t unmaskable = B3_USR2 | (UINT64_C(1) << (SIGKILL-1)) |
                          (UINT64_C(1) << (SIGSTOP-1));
    REC(rt_sigprocmask, 18, SYS(rt_sigprocmask, SIG_BLOCK, &unmaskable, 0, 8, 0, 0));
    REC(rt_sigprocmask, 19, current_mask());
    clear_mask();
    finish(EXIT_STATUS);
}

static struct fpsimd_context *find_fpsimd(struct ucontext *ctx) {
    unsigned char *data = ctx->uc_mcontext.__reserved;
    unsigned off = 0;
    while (off + sizeof(struct _aarch64_ctx) <= sizeof(ctx->uc_mcontext.__reserved)) {
        struct _aarch64_ctx *head = (struct _aarch64_ctx *)(data + off);
        if (head->magic == FPSIMD_MAGIC && head->size == sizeof(struct fpsimd_context))
            return (struct fpsimd_context *)head;
        if (head->magic == 0 || head->size < sizeof(*head) || head->size % 16 ||
            head->size > sizeof(ctx->uc_mcontext.__reserved) - off) break;
        off += head->size;
    }
    return 0;
}

void b3_context_handler(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    REC(rt_sigaction, 41, sig);
    REC(tgkill, 41, info->si_signo);
    REC(tgkill, 42, info->si_code);
    REC(tgkill, 43, info->si_pid);
    REC(tgkill, 44, info->si_uid);
    REC(rt_sigreturn, 1, ctx->uc_mcontext.regs[10]);
    REC(rt_sigreturn, 2, ctx->uc_mcontext.regs[11]);
    /* Report the actual signed PC displacement from the exact ELF symbol. */
    REC(rt_sigreturn, 3, ctx->uc_mcontext.pc - (uintptr_t)b3_context_after);
    REC(rt_sigreturn, 4, ctx->uc_mcontext.pstate & UINT64_C(0xf0000000));
    struct fpsimd_context *fp = find_fpsimd(ctx);
    REC(rt_sigreturn, 5, fp ? fp->head.magic : 0);
    if (!fp) finish(136);
    REC(rt_sigreturn, 6, fp->head.size);
    REC(rt_sigreturn, 7, fp->fpsr);
    REC(rt_sigreturn, 8, fp->fpcr);
    REC(rt_sigreturn, 9, (uint64_t)fp->vregs[0]);
    REC(rt_sigreturn, 10, (uint64_t)(fp->vregs[0] >> 64));
    uintptr_t sp;
    __asm__ volatile ("mov %0, sp" : "=r"(sp));
    REC(sigaltstack, 10, sp);
    struct b3_stack cur = {0};
    REC(sigaltstack, 11, SYS(sigaltstack, 0, &cur, 0, 0, 0, 0));
    REC(sigaltstack, 12, cur.flags);
    REC(sigaltstack, 13, (uintptr_t)cur.sp);
    REC(sigaltstack, 14, cur.size);
    struct b3_stack disabled = {0, B3_SS_DISABLE, 0, 0};
    REC(sigaltstack, 15, SYS(sigaltstack, &disabled, 0, 0, 0, 0, 0));
    REC(rt_sigprocmask, 40, current_mask());
    /* A real signal return must consume the modified saved state, not just
     * resume a C function with its current host register values. */
    ctx->uc_mcontext.regs[10] = 0x4567;
    fp->fpsr = 2;
    fp->fpcr = 0x800000;
    fp->vregs[0] = ((__uint128_t)0x4444 << 64) | 0x3333;
}

static void check_signal_context(void) {
    clear_mask();
    verified_host_pid = get_verified_self();
    struct b3_stack old = {0}, cur = {0};
    REC(sigaltstack, 1, SYS(sigaltstack, 0, &old, 0, 0, 0, 0));
    REC(sigaltstack, 2, old.flags);
    struct b3_stack alt = {b3_alt_stack, 0, 0, sizeof(b3_alt_stack)};
    struct b3_stack invalid = {b3_alt_stack, 3, 0, sizeof(b3_alt_stack)};
    struct b3_stack small = {b3_alt_stack, 0, 0, 1};
    REC(sigaltstack, 3, SYS(sigaltstack, &invalid, 0, 0, 0, 0, 0));
    REC(sigaltstack, 4, SYS(sigaltstack, &small, 0, 0, 0, 0, 0));
    REC(sigaltstack, 5, SYS(sigaltstack, &alt, 0, 0, 0, 0, 0));
    REC(sigaltstack, 6, SYS(sigaltstack, 0, &cur, 0, 0, 0, 0));
    REC(sigaltstack, 7, (uintptr_t)cur.sp);
    REC(sigaltstack, 8, cur.flags);
    REC(sigaltstack, 9, cur.size);
    struct b3_action sa = {(uintptr_t)b3_context_handler, SA_SIGINFO | SA_ONSTACK, 0, B3_USR2};
    struct b3_action observed = {0};
    REC(rt_sigaction, 42, SYS(rt_sigaction, SIGUSR1, &sa, 0, 8, 0, 0));
    REC(rt_sigaction, 43, SYS(rt_sigaction, SIGUSR1, 0, &observed, 8, 0, 0));
    REC(rt_sigaction, 44, observed.handler);
    REC(rt_sigaction, 45, observed.flags);
    REC(rt_sigaction, 46, observed.mask);
    REC(tgkill, 45, SYS(tgkill, verified_host_pid, verified_host_pid, 0, 0, 0, 0));
    REC(tgkill, 46, SYS(tgkill, verified_host_pid, verified_host_pid, -1, 0, 0, 0));
    struct b3_restored out = {0};
    REC(tgkill, 47, b3_trigger_context(verified_host_pid, verified_host_pid, SIGUSR1, &out));
    REC(rt_sigreturn, 11, out.x10);
    REC(rt_sigreturn, 12, out.x11);
    REC(rt_sigreturn, 13, out.nzcv);
    REC(rt_sigreturn, 14, out.fpsr);
    REC(rt_sigreturn, 15, out.fpcr);
    REC(rt_sigreturn, 16, out.v0lo);
    REC(rt_sigreturn, 17, out.v0hi);
    REC(rt_sigprocmask, 41, current_mask());
    struct b3_stack disabled = {0, B3_SS_DISABLE, 0, 0};
    REC(sigaltstack, 16, SYS(sigaltstack, &disabled, 0, 0, 0, 0, 0));
    REC(sigaltstack, 17, SYS(sigaltstack, 0, &cur, 0, 0, 0, 0));
    REC(sigaltstack, 18, cur.flags);
    finish(EXIT_STATUS);
}

static void b3_nested_inner(int sig, siginfo_t *info, void *vp) {
    (void)vp;
    REC(rt_sigaction, 62, sig);
    REC(tgkill, 61, info->si_code);
    REC(rt_sigaction, 63, ++nested_order);
    REC(rt_sigprocmask, 62, current_mask());
}

static void b3_nested_outer(int sig, siginfo_t *info, void *vp) {
    (void)info; (void)vp;
    REC(rt_sigaction, 60, sig);
    REC(rt_sigaction, 61, ++nested_order);
    REC(rt_sigprocmask, 60, current_mask());
    REC(tgkill, 60, SYS(tgkill, verified_host_pid, verified_host_pid, SIGUSR2, 0, 0, 0));
    REC(rt_sigaction, 64, ++nested_order);
    REC(rt_sigprocmask, 61, current_mask());
}

static void check_signal_nested(void) {
    clear_mask();
    verified_host_pid = get_verified_self();
    nested_order = 0;
    install_b3_action(SIGUSR1, (uintptr_t)b3_nested_outer, SA_SIGINFO, 0);
    install_b3_action(SIGUSR2, (uintptr_t)b3_nested_inner, SA_SIGINFO, 0);
    REC(tgkill, 62, SYS(tgkill, verified_host_pid, verified_host_pid, SIGUSR1, 0, 0, 0));
    REC(rt_sigaction, 65, nested_order);
    REC(rt_sigprocmask, 63, current_mask());
    finish(EXIT_STATUS);
}

static void b3_interrupt_handler(int sig, siginfo_t *info, void *vp) {
    (void)vp;
    REC(rt_sigaction, 80, sig);
    REC(rt_sigaction, 81, ++interrupt_calls);
    REC(rt_sigaction, 82, info->si_code);
    REC(rt_sigaction, 83, info->si_pid);
    REC(rt_sigaction, 84, info->si_uid);
}

static void check_signal_interrupt(void) {
    clear_mask();
    interrupt_calls = 0;
    install_b3_action(SIGUSR1, (uintptr_t)b3_interrupt_handler, SA_SIGINFO, 0);
    int fds[2] = {-1, -1};
    if (SYS(pipe2, fds, 0, 0, 0, 0, 0) != 0) finish(137);
    /* Publish the real fd. The host checks /proc's syscall+fd+sleep state
     * before it sends its own Popen child SIGUSR1; no timing-only guess. */
    long ready = SYS(openat, AT_FDCWD, "interrupt-ready", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    long read_fd = fds[0];
    if (ready < 0 || SYS(write, ready, &read_fd, sizeof(read_fd), 0, 0, 0) != (long)sizeof(read_fd))
        finish(138);
    close_fd(ready);
    char byte = 'Q';
    REC(read, 101, SYS(read, fds[0], &byte, 1, 0, 0, 0));
    REC(read, 102, (unsigned char)byte);
    REC(rt_sigaction, 85, interrupt_calls);
    close_fd(fds[0]); close_fd(fds[1]);
    finish(EXIT_STATUS);
}

static void b3_ill_handler(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    REC(rt_sigaction, 90, sig);
    REC(rt_sigaction, 91, info->si_code);
    REC(rt_sigaction, 92, (uintptr_t)info->si_addr - (uintptr_t)b3_ill_site);
    REC(rt_sigreturn, 90, ctx->uc_mcontext.pc - (uintptr_t)b3_ill_site);
    REC(rt_sigreturn, 91, ctx->uc_mcontext.regs[10]);
    /* This is an intentional UDF in our disposable probe. The handler
     * resumes only at that probe's next instruction. */
    ctx->uc_mcontext.pc = (uintptr_t)b3_ill_after;
    ctx->uc_mcontext.regs[10] = 0x7abc;
}

static void check_signal_synchronous(void) {
    clear_mask();
    install_b3_action(SIGILL, (uintptr_t)b3_ill_handler, SA_SIGINFO, 0);
    REC(rt_sigreturn, 92, b3_trigger_ill());
    finish(EXIT_STATUS);
}

/* How long a worker waits for a wake or signal that got lost. It only has to be
 * longer than what the main thread may take on a slow machine, and end before
 * the harness stops the case after 30 seconds. */
#define B3_WORKER_SECONDS 20

void b3_worker(void) {
    __atomic_store_n(&worker_ready, 1, __ATOMIC_RELEASE);
    const struct __kernel_timespec deadline = {B3_WORKER_SECONDS, 0};
    long rc = SYS(futex, &futex_shared_word, FUTEX_WAIT, B3_FUTEX_WORD, &deadline, 0, 0);
    REC_T(futex, 20, 1, 0, rc);
}

static void check_futex_real_wake(void) {
    child_tid_word = -88;
    parent_tid_word = -77;
    worker_ready = 0;
    futex_shared_word = B3_FUTEX_WORD;
    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                 CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                 CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    long tid = spawn_b3_worker(flags, worker_stack+sizeof(worker_stack),
                               &parent_tid_word, 0, &child_tid_word);
    if (tid <= 0) finish(139);
    while (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)) yield_guest();
    long woken = 0;
    const struct __kernel_timespec delay = {0, 1000000};
    /* No change to the expected futex value: a returned wake count of 1
     * proves the other thread was actually queued, not an EAGAIN race. */
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        woken = SYS(futex, &futex_shared_word, FUTEX_WAKE, 1, 0, 0, 0);
        if (woken != 0) break;
        (void)SYS(nanosleep, &delay, 0, 0, 0, 0, 0);
    }
    REC(futex, 21, woken);
    REC(futex, 22, __atomic_load_n(&futex_shared_word, __ATOMIC_ACQUIRE));
    int current;
    while ((current = __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &child_tid_word, FUTEX_WAIT, current, 0, 0, 0);
    finish(EXIT_STATUS);
}

static void b3_named_case(const char *arg) {
    if (same_string(arg, "signal-actions")) check_signal_actions();
    if (same_string(arg, "signal-mask")) check_signal_mask();
    if (same_string(arg, "signal-context")) check_signal_context();
    if (same_string(arg, "signal-nested")) check_signal_nested();
    if (same_string(arg, "signal-interrupt")) check_signal_interrupt();
    if (same_string(arg, "signal-synchronous")) check_signal_synchronous();
    if (same_string(arg, "futex-real-wake")) check_futex_real_wake();
}

