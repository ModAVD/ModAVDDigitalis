/* SPDX-License-Identifier: Apache-2.0 */
/* Batch 6 ordinary signals delivered only to the independently verified
 * disposable process. The signal frame is observed, never redirected. */
#define B6_RT_SIG 40
#define B6_RT_BIT (UINT64_C(1) << (B6_RT_SIG-1))
static long b6_self;
static volatile unsigned b6_signal_calls, b6_nested_order;
static int b6_restart_write;

static uint64_t b6_saved_mask(const void *vp) {
    const struct ucontext *ctx = (const struct ucontext *)vp;
    return little_value((const unsigned char *)&ctx->uc_sigmask, 8);
}

static void b6_pending_handler(int sig, siginfo_t *info, void *vp) {
    (void)info;
    REC(rt_sigaction, 330, sig);
    REC(rt_sigaction, 331, ++b6_signal_calls);
    REC(rt_sigreturn, 330, b6_saved_mask(vp));
}

static void check_b6_signal_mask(void) {
    clear_mask();
    b6_self = get_verified_self();
    uint64_t high = B6_RT_BIT, one = B3_USR1, two = B3_USR2, old = 0;
    REC(rt_sigprocmask, 330, SYS(rt_sigprocmask, SIG_BLOCK, &high, &old, 8, 0, 0));
    REC(rt_sigprocmask, 331, old);
    REC(rt_sigprocmask, 332, current_mask());
    REC(rt_sigprocmask, 333, SYS(rt_sigprocmask, SIG_SETMASK, &two, &old, 8, 0, 0));
    REC(rt_sigprocmask, 334, old);
    REC(rt_sigprocmask, 335, current_mask());
    uint64_t both = one;
    REC(rt_sigprocmask, 336, SYS(rt_sigprocmask, SIG_SETMASK, &both, &both, 8, 0, 0));
    REC(rt_sigprocmask, 337, both);
    REC(rt_sigprocmask, 338, current_mask());
    REC(rt_sigprocmask, 339, SYS(rt_sigprocmask, SIG_BLOCK, 0, 0, 8, 0, 0));
    REC(rt_sigprocmask, 340, SYS(rt_sigprocmask, 999, 0, &old, 8, 0, 0));
    REC(rt_sigprocmask, 341, old);
    b6_signal_calls = 0;
    install_b3_action(SIGUSR1, (uintptr_t)b6_pending_handler, SA_SIGINFO, 0);
    REC(tgkill, 330, SYS(tgkill, b6_self, b6_self, SIGUSR1, 0, 0, 0));
    REC(rt_sigaction, 332, b6_signal_calls);
    uint64_t pending = 0;
    REC(rt_sigpending, 330, SYS(rt_sigpending, &pending, 8, 0, 0, 0, 0));
    REC(rt_sigpending, 331, pending);
    REC(rt_sigprocmask, 342, SYS(rt_sigprocmask, SIG_UNBLOCK, &one, 0, 8, 0, 0));
    REC(rt_sigaction, 333, b6_signal_calls);
    REC(rt_sigprocmask, 343, current_mask());
    REC(rt_sigpending, 332, SYS(rt_sigpending, &pending, 8, 0, 0, 0, 0));
    REC(rt_sigpending, 333, pending);
    finish(EXIT_STATUS);
}

static void b6_alt_inner(int sig, siginfo_t *info, void *vp) {
    (void)info;
    struct b3_stack state = {0};
    REC(rt_sigaction, 340, sig);
    REC(rt_sigaction, 341, ++b6_nested_order);
    REC(sigaltstack, 340, b6_current_sp());
    REC(sigaltstack, 341, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 342, state.flags);
    REC(rt_sigreturn, 341, b6_saved_mask(vp));
}

static void b6_alt_outer(int sig, siginfo_t *info, void *vp) {
    (void)info;
    struct b3_stack state = {0};
    REC(rt_sigaction, 342, sig);
    REC(rt_sigaction, 343, ++b6_nested_order);
    REC(sigaltstack, 343, b6_current_sp());
    REC(sigaltstack, 344, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 345, state.flags);
    REC(rt_sigreturn, 340, b6_saved_mask(vp));
    REC(tgkill, 340, SYS(tgkill, b6_self, b6_self, SIGUSR2, 0, 0, 0));
    REC(rt_sigaction, 344, ++b6_nested_order);
    REC(rt_sigprocmask, 344, current_mask());
}

static void check_b6_altstack_alias(void) {
    /* Only the ordinary sigaltstack input/output alias behavior. No signal
     * is sent; isolate this case from subsequent nested delivery. */
    struct b3_stack both = {b3_alt_stack, 0, 0, sizeof(b3_alt_stack)};
    struct b3_stack state = {(void *)(uintptr_t)1, -1, 0, 99};
    REC(sigaltstack, 354, SYS(sigaltstack, &both, &both, 0, 0, 0, 0));
    REC(sigaltstack, 355, (uintptr_t)both.sp);
    REC(sigaltstack, 356, both.flags);
    REC(sigaltstack, 357, both.size);
    REC(sigaltstack, 358, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 359, (uintptr_t)state.sp);
    REC(sigaltstack, 360, state.size);
    REC(sigaltstack, 365, state.flags);
    finish(EXIT_STATUS);
}

static void check_b6_altstack_nested(void) {
    clear_mask();
    b6_self = get_verified_self();
    struct b3_stack state = {(void *)(uintptr_t)1, -1, 0, 99};
    REC(sigaltstack, 350, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 351, (uintptr_t)state.sp);
    REC(sigaltstack, 352, state.size);
    REC(sigaltstack, 353, SYS(sigaltstack, 0, 0, 0, 0, 0, 0));
    /* Separate input/output so the nested test actually installs its own
     * alternate stack independently of the alias fixture. */
    struct b3_stack next = {b3_alt_stack, 0, 0, sizeof(b3_alt_stack)};
    struct b3_stack old = {(void *)(uintptr_t)1, -1, 0, 99};
    REC(sigaltstack, 354, SYS(sigaltstack, &next, &old, 0, 0, 0, 0));
    REC(sigaltstack, 355, (uintptr_t)old.sp);
    REC(sigaltstack, 356, old.flags);
    REC(sigaltstack, 357, old.size);
    REC(sigaltstack, 358, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 359, (uintptr_t)state.sp);
    REC(sigaltstack, 360, state.size);
    REC(sigaltstack, 365, state.flags);
    b6_nested_order = 0;
    install_b3_action(SIGUSR1, (uintptr_t)b6_alt_outer, SA_SIGINFO | SA_ONSTACK, 0);
    install_b3_action(SIGUSR2, (uintptr_t)b6_alt_inner, SA_SIGINFO | SA_ONSTACK, 0);
    REC(tgkill, 341, SYS(tgkill, b6_self, b6_self, SIGUSR1, 0, 0, 0));
    REC(rt_sigaction, 345, b6_nested_order);
    REC(rt_sigprocmask, 345, current_mask());
    struct b3_stack disabled = {0, B3_SS_DISABLE, 0, 0};
    REC(sigaltstack, 361, SYS(sigaltstack, &disabled, 0, 0, 0, 0, 0));
    REC(sigaltstack, 362, SYS(sigaltstack, 0, &state, 0, 0, 0, 0));
    REC(sigaltstack, 363, (uintptr_t)state.sp);
    REC(sigaltstack, 364, state.size);
    finish(EXIT_STATUS);
}

static void b6_restart_handler(int sig, siginfo_t *info, void *vp) {
    (void)vp;
    const unsigned char marker = 'R';
    REC(rt_sigaction, 370, sig);
    REC(rt_sigaction, 371, ++b6_signal_calls);
    REC(rt_sigaction, 372, info->si_code);
    REC(rt_sigaction, 373, info->si_pid);
    REC(write, 370, SYS(write, b6_restart_write, &marker, 1, 0, 0, 0));
}

static void check_b6_restart_read(void) {
    clear_mask();
    b6_signal_calls = 0;
    install_b3_action(SIGUSR1, (uintptr_t)b6_restart_handler, SA_SIGINFO | SA_RESTART, 0);
    int fds[2] = {-1, -1};
    if (SYS(pipe2, fds, 0, 0, 0, 0, 0) != 0) finish(156);
    b6_restart_write = fds[1];
    long marker = SYS(openat, AT_FDCWD, "interrupt-ready", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    long read_fd = fds[0];
    if (marker < 0 || SYS(write, marker, &read_fd, sizeof(read_fd), 0, 0, 0) != (long)sizeof(read_fd))
        finish(156);
    close_fd(marker);
    unsigned char byte = 'Q';
    REC(read, 370, SYS(read, fds[0], &byte, 1, 0, 0, 0));
    REC(read, 371, byte);
    REC(rt_sigaction, 374, b6_signal_calls);
    close_fd(fds[0]); close_fd(fds[1]);
    finish(EXIT_STATUS);
}

static void b6_rt_handler(int sig, siginfo_t *info, void *vp) {
    (void)vp;
    unsigned order = ++b6_signal_calls;
    REC_T(rt_sigaction, 380, 0, order, sig);
    REC_T(rt_sigaction, 381, 0, order, info->si_code);
    REC_T(rt_sigaction, 382, 0, order, info->si_pid);
    REC_T(rt_sigaction, 383, 0, order, info->si_uid);
    if (order >= 3) REC_T(rt_sigaction, 384, 0, order, info->si_int);
}

static void check_b6_realtime_queue(void) {
    clear_mask();
    b6_self = get_verified_self();
    b6_signal_calls = 0;
    uint64_t mask = B6_RT_BIT, pending = 0;
    install_b3_action(B6_RT_SIG, (uintptr_t)b6_rt_handler, SA_SIGINFO, 0);
    REC(rt_sigprocmask, 380, SYS(rt_sigprocmask, SIG_BLOCK, &mask, 0, 8, 0, 0));
    for (unsigned order = 1; order <= 2; ++order)
        REC_T(tgkill, 380, 0, order, SYS(tgkill, b6_self, b6_self, B6_RT_SIG, 0, 0, 0));
    for (unsigned order = 3; order <= 5; ++order) {
        siginfo_t info = {0};
        info.si_signo = B6_RT_SIG;
        info.si_code = SI_QUEUE;
        info.si_pid = b6_self;
        info.si_uid = SYS(getuid, 0, 0, 0, 0, 0, 0);
        info.si_int = 100 + order*17;
        REC_T(rt_tgsigqueueinfo, 380, 0, order,
              SYS(rt_tgsigqueueinfo, b6_self, b6_self, B6_RT_SIG, &info, 0, 0));
    }
    REC(rt_sigaction, 385, b6_signal_calls);
    REC(rt_sigpending, 380, SYS(rt_sigpending, &pending, 8, 0, 0, 0, 0));
    REC(rt_sigpending, 381, pending);
    REC(rt_sigprocmask, 381, SYS(rt_sigprocmask, SIG_UNBLOCK, &mask, 0, 8, 0, 0));
    REC(rt_sigaction, 386, b6_signal_calls);
    REC(rt_sigpending, 382, SYS(rt_sigpending, &pending, 8, 0, 0, 0, 0));
    REC(rt_sigpending, 383, pending);
    finish(EXIT_STATUS);
}

static void b6_signal_named_case(const char *arg) {
    if (same_string(arg, "signal-mask-owned-extended")) check_b6_signal_mask();
    if (same_string(arg, "signal-altstack-alias-owned")) check_b6_altstack_alias();
    if (same_string(arg, "signal-altstack-nested-owned")) check_b6_altstack_nested();
    if (same_string(arg, "signal-restart-read")) check_b6_restart_read();
    if (same_string(arg, "signal-realtime-owned")) check_b6_realtime_queue();
}

