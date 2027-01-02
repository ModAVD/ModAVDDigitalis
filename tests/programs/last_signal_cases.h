/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary signal calls. Every signal goes to this process or to
 * an own child. */
static void last_block(uint64_t mask) {
    last_done(SYS(rt_sigprocmask, SIG_SETMASK, &mask, 0, 8, 0, 0));
}
static void last_raise(int sig) {
    last_done(SYS(tgkill, SYS(getpid, 0, 0, 0, 0, 0, 0), SYS(gettid, 0, 0, 0, 0, 0, 0), sig, 0, 0, 0));
}

static void last_sigaction_forms(void) {
    struct b3_action action = {(uintptr_t)d13_saw_signal, 0, 0, 0}, now = {0, 0, 0, 0};
    REC(rt_sigaction, 900, SYS(rt_sigaction, d13_negative ? SIGUSR1 : SIGKILL, &action, 0, 8, 0, 0));
    REC(rt_sigaction, 901, SYS(rt_sigaction, SIGSTOP, &action, 0, 8, 0, 0));
    REC(rt_sigaction, 902, SYS(rt_sigaction, SIGKILL, 0, &now, 8, 0, 0));
    /* The kernel knows no error value: it is one more address. */
    action.handler = UINT64_MAX;
    REC(rt_sigaction, 903, SYS(rt_sigaction, SIGUSR2, &action, 0, 8, 0, 0));
    last_done(SYS(rt_sigaction, SIGUSR2, 0, &now, 8, 0, 0));
    REC(rt_sigaction, 904, now.handler);
    action = (struct b3_action){1, 0x04000000, 0x123456, 0};
    REC(rt_sigaction, 905, SYS(rt_sigaction, SIGUSR2, &action, 0, 8, 0, 0));
    last_done(SYS(rt_sigaction, SIGUSR2, 0, &now, 8, 0, 0));
    REC(rt_sigaction, 906, now.flags);
    REC(rt_sigaction, 907, now.restorer);
}

static void last_sigaction_bad_new(void) {
    static const struct b3_action action = {1, 0, 0, 0};
    REC(rt_sigaction, 900, SYS(rt_sigaction, SIGUSR1, d13_negative ? (long)&action : BADPTR, 0, 8, 0, 0));
}

static void last_sigaction_bad_old(void) {
    static struct b3_action action;
    REC(rt_sigaction, 900, SYS(rt_sigaction, SIGUSR1, 0, d13_negative ? (long)&action : BADPTR, 8, 0, 0));
}

static void last_abort_handler(void) {
    /* Programs that report their own crashes handle this one. */
    struct b3_action action = {(uintptr_t)d13_saw_signal, SA_SIGINFO, 0, 0}, now = {0, 0, 0, 0};
    REC(rt_sigaction, 900, SYS(rt_sigaction, SIGABRT, d13_negative ? 0 : &action, 0, 8, 0, 0));
    last_done(SYS(rt_sigaction, SIGABRT, 0, &now, 8, 0, 0));
    REC(rt_sigaction, 901, now.handler == (uintptr_t)d13_saw_signal);
    const long child = last_fork(0);
    if (child == 0) {
        last_raise(SIGABRT);
        finish(d13_sigseen == SIGABRT ? 73 : 74);
    }
    REC(rt_sigaction, 902, last_wait(child));
}

static void last_abort_ignored(void) {
    /* The child goes on, as after any other ignored signal. */
    const struct b3_action ignored = {1, 0, 0, 0};
    const long child = last_fork(0);
    if (child == 0) {
        last_done(SYS(rt_sigaction, d13_negative ? SIGUSR1 : SIGABRT, &ignored, 0, 8, 0, 0));
        last_raise(SIGABRT);
        finish(73);
    }
    /* Whether there is a core file as well depends on the machine. */
    REC(rt_sigaction, 900, last_wait(child) & ~128);
}

static volatile long last_code, last_sender, last_receiver;
static void last_saw_sender(int sig, siginfo_t *info, void *vp) {
    last_code = info->si_code;
    last_sender = info->si_pid;
    last_receiver = SYS(gettid, 0, 0, 0, 0, 0, 0);
    d13_saw_signal(sig, info, vp);
}

static void last_abort_from_thread(void) {
    /* Watchdogs end a thread that hangs in this way, and its handler writes the report. */
    clear_mask();
    install_b3_action(SIGABRT, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    install_b3_action(SIGUSR1, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    s2_main_tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    s2_worker_kind = S2_SEND_SIGNAL;
    s2_sent_signal = d13_negative ? SIGUSR1 : SIGABRT;
    s2_results[0] = 1;
    if (s2_start(0, 0) <= 0) finish(217);
    s2_join(0);
    yield_guest();  /* The signal is there at the end of a system call. */
    REC(tgkill, 900, s2_results[0]);
    REC(tgkill, 901, d13_sigseen);
    REC(tgkill, 902, last_code);
    REC(tgkill, 903, last_sender == SYS(getpid, 0, 0, 0, 0, 0, 0));
    REC(tgkill, 904, last_receiver == s2_main_tid);
}

static void last_abort_from_process(void) {
    clear_mask();
    install_b3_action(SIGABRT, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    install_b3_action(SIGUSR1, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    const long own = SYS(getpid, 0, 0, 0, 0, 0, 0), child = last_fork(0);
    if (child == 0) finish(SYS(kill, own, d13_negative ? SIGUSR1 : SIGABRT, 0, 0, 0, 0) == 0 ? 73 : 74);
    const long status = last_wait(child);
    yield_guest();
    REC(kill, 900, status);
    REC(kill, 901, d13_sigseen);
    REC(kill, 902, last_code);
    REC(kill, 903, last_sender == child);
}

static void last_abort_blocked(void) {
    /* The action counts that is there when the signal gets through. But ignoring a
     * signal also drops the one that waits. */
    const struct b3_action ignored = {1, 0, 0, 0};
    clear_mask();
    last_block(1ull << (SIGABRT - 1));
    last_raise(SIGABRT);
    install_b3_action(SIGABRT, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    clear_mask();
    REC(rt_sigaction, 900, d13_sigseen);
    REC(rt_sigaction, 901, last_code);
    d13_sigseen = 0;
    last_block(1ull << (SIGABRT - 1));
    last_raise(SIGABRT);
    last_done(SYS(rt_sigaction, d13_negative ? SIGUSR1 : SIGABRT, &ignored, 0, 8, 0, 0));
    install_b3_action(SIGABRT, (uintptr_t)last_saw_sender, SA_SIGINFO, 0);
    clear_mask();
    REC(rt_sigaction, 902, d13_sigseen);
}

static void last_siginfo_without_handler(void) {
    /* SA_SIGINFO only says how to call a handler. The kernel keeps it, but does not
     * look at it for SIG_IGN and SIG_DFL. */
    clear_mask();
    const unsigned long flags = SA_SIGINFO | SA_RESTART;
    const struct b3_action ignored = {d13_negative ? (uintptr_t)d13_saw_signal : 1, flags, 0, 0};
    const struct b3_action standard = {0, flags, 0, 0};
    struct b3_action now = {0, 0, 0, 0};
    REC(rt_sigaction, 900, SYS(rt_sigaction, SIGUSR1, &ignored, 0, 8, 0, 0));
    last_raise(SIGUSR1);
    REC(rt_sigaction, 901, d13_sigcount);
    last_done(SYS(rt_sigaction, SIGUSR1, 0, &now, 8, 0, 0));
    REC(rt_sigaction, 902, now.handler);
    REC(rt_sigaction, 903, now.flags);
    const long child = last_fork(0);
    if (child == 0) {
        last_done(SYS(rt_sigaction, SIGUSR1, &standard, 0, 8, 0, 0));
        last_raise(SIGUSR1);
        finish(73);
    }
    REC(rt_sigaction, 904, last_wait(child));
}

/* What runs after a handler. One stub is exactly the kernel's own; the other one
 * counts first. The third is a handler that ends itself in the same way. */
extern void last_plain_restorer(void), last_counting_restorer(void), last_returning_handler(int);
extern volatile unsigned last_restored;
extern volatile long last_return_value;
volatile unsigned last_restored;
volatile long last_return_value;
__asm__(".text\n.balign 4\n"
        ".type last_plain_restorer,%function\nlast_plain_restorer:\nmov x8,#139\nsvc #0\n"
        ".size last_plain_restorer,.-last_plain_restorer\n"
        ".type last_counting_restorer,%function\nlast_counting_restorer:\n"
        "adrp x9,last_restored\nadd x9,x9,:lo12:last_restored\nldr w10,[x9]\nadd w10,w10,#1\nstr w10,[x9]\n"
        "mov x8,#139\nsvc #0\n.size last_counting_restorer,.-last_counting_restorer\n"
        ".type last_returning_handler,%function\nlast_returning_handler:\nmov x8,#139\nsvc #0\n"
        "adrp x9,last_return_value\nadd x9,x9,:lo12:last_return_value\nstr x0,[x9]\nret\n"
        ".size last_returning_handler,.-last_returning_handler\n");

static void last_signal_restorers(void) {
    clear_mask();
    const struct b3_action action = {(uintptr_t)d13_saw_signal, SA_SIGINFO | 0x04000000, (uintptr_t)last_plain_restorer, 0};
    last_done(SYS(rt_sigaction, SIGUSR1, &action, 0, 8, 0, 0));
    last_raise(SIGUSR1);
    if (!d13_negative) last_raise(SIGUSR1);
    REC(rt_sigaction, 900, d13_sigseen);
    REC(rt_sigaction, 901, d13_sigcount);
}

static void last_counting_restorer_case(void) {
    clear_mask();
    const struct b3_action action = {(uintptr_t)d13_saw_signal, SA_SIGINFO | 0x04000000, (uintptr_t)(d13_negative ? last_plain_restorer : last_counting_restorer), 0};
    last_done(SYS(rt_sigaction, SIGUSR1, &action, 0, 8, 0, 0));
    last_raise(SIGUSR1);
    REC(rt_sigaction, 900, d13_sigcount);
    REC(rt_sigaction, 901, last_restored);
}

static void last_ordinary_handler(int sig) {
    last_return_value = sig;
}

static void last_explicit_return(void) {
    /* The call does not come back to the handler, so nothing gets stored. */
    clear_mask();
    last_return_value = 1;
    install_b3_action(SIGUSR1, (uintptr_t)(d13_negative ? last_ordinary_handler : last_returning_handler), 0, 0);
    last_raise(SIGUSR1);
    REC(rt_sigreturn, 900, last_return_value);
    REC(rt_sigreturn, 901, current_mask());
}

/* Stand still at one stack pointer while the handler moves the saved one. */
extern uint64_t last_stack_probe(long pid, long tid, long sig, uint64_t *before);
__asm__(".text\n.balign 4\n.type last_stack_probe,%function\nlast_stack_probe:\n"
        "mov x9,sp\nstr x9,[x3]\nmov x8,#131\nsvc #0\n"
        "mov x0,sp\nldr x9,[x3]\nmov sp,x9\nret\n.size last_stack_probe,.-last_stack_probe\n");
static void last_move_stack(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    (void)sig;
    (void)info;
    ctx->uc_mcontext.sp -= d13_negative ? 32 : 64;
}
static volatile uint64_t last_frame[2];
static __attribute__((noinline)) void last_read_chain(int sig, siginfo_t *info, void *vp) {
    const struct ucontext *ctx = (const struct ucontext *)vp;
    const uintptr_t entered_with = *(const uintptr_t *)__builtin_frame_address(0);
    (void)sig;
    (void)info;
    /* Look only at a record that is part of this very signal frame. */
    if (entered_with % 16 || entered_with < (uintptr_t)ctx || entered_with - (uintptr_t)ctx > 65536) return;
    const uint64_t *record_of_caller = (const uint64_t *)entered_with;
    last_frame[0] = 1;
    last_frame[1] = record_of_caller[0] == ctx->uc_mcontext.regs[29] && record_of_caller[1] == ctx->uc_mcontext.regs[30];
}

static void last_context_stack_pointer(void) {
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)last_move_stack, SA_SIGINFO, 0);
    uint64_t before = 0;
    const uint64_t after = last_stack_probe(SYS(getpid, 0, 0, 0, 0, 0, 0), SYS(gettid, 0, 0, 0, 0, 0, 0), SIGUSR1, &before);
    REC(rt_sigreturn, 900, before - after);
}

static void last_context_frame_chain(void) {
    /* Unwinders walk from the handler into the interrupted function. */
    clear_mask();
    install_b3_action(SIGUSR1, d13_negative ? (uintptr_t)d13_saw_signal : (uintptr_t)last_read_chain, SA_SIGINFO, 0);
    last_raise(SIGUSR1);
    REC(rt_sigreturn, 900, last_frame[0]);
    REC(rt_sigreturn, 901, last_frame[1]);
}

static void last_break_context(int sig, siginfo_t *info, void *vp) {
    struct fpsimd_context *fp = find_fpsimd((struct ucontext *)vp);
    (void)info;
    REC(rt_sigreturn, 900, fp ? sig : -1);
    if (fp) fp->head.magic = 0xdeadbeef;
}

static void last_context_bad_magic(void) {
    /* The kernel refuses a frame that it does not understand. */
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)last_break_context, SA_SIGINFO, 0);
    install_b3_action(SIGUSR2, (uintptr_t)last_break_context, SA_SIGINFO, 0);
    last_raise(d13_negative ? SIGUSR2 : SIGUSR1);
}

static void last_terminate_self(void) {
    clear_mask();
    const long own = SYS(getpid, 0, 0, 0, 0, 0, 0);
    REC(kill, 900, SYS(kill, own, d13_negative ? 65 : 0, 0, 0, 0, 0));
    last_done(SYS(kill, own, SIGTERM, 0, 0, 0, 0));
    for (;;) yield_guest();
}

static void last_signal_bad_masks(void) {
    uint64_t mask = 0;
    REC(rt_sigprocmask, 900, SYS(rt_sigprocmask, SIG_BLOCK, d13_negative ? (long)&mask : BADPTR, 0, 8, 0, 0));
    REC(rt_sigprocmask, 901, SYS(rt_sigprocmask, SIG_BLOCK, 0, BADPTR, 8, 0, 0));
    REC(rt_sigpending, 900, SYS(rt_sigpending, &mask, 16, 0, 0, 0, 0));
}

static void last_signal_queue(void) {
    const uint64_t bits = UINT64_C(3) << 39, shared = UINT64_C(1) << 39;  /* 40 and 41, 40 */
    const struct __kernel_timespec none = {0, 0};
    const long own = SYS(getpid, 0, 0, 0, 0, 0, 0), tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    siginfo_t out = {0}, in = {0};
    last_block(bits);
    REC(rt_sigtimedwait, 900, SYS(rt_sigtimedwait, &bits, &in, &none, 8, 0, 0));
    out.si_signo = 40;
    out.si_code = -1;
    out.si_value.sival_int = 11;
    REC(rt_sigqueueinfo, 900, SYS(rt_sigqueueinfo, own, 40, &out, 0, 0, 0));
    out.si_value.sival_int = d13_negative ? 23 : 22;
    REC(rt_sigqueueinfo, 901, SYS(rt_sigqueueinfo, own, 40, &out, 0, 0, 0));
    out.si_signo = 41;
    out.si_value.sival_int = 33;
    REC(rt_tgsigqueueinfo, 900, SYS(rt_tgsigqueueinfo, own, tid, 41, &out, 0, 0));
    last_done(SYS(rt_sigtimedwait, &shared, &in, &none, 8, 0, 0) != 40);
    REC(rt_sigqueueinfo, 902, in.si_value.sival_int);
    last_done(SYS(rt_sigtimedwait, &shared, &in, &none, 8, 0, 0) != 40);
    REC(rt_sigqueueinfo, 903, in.si_value.sival_int);
    REC(rt_tgsigqueueinfo, 901, SYS(rt_sigtimedwait, &bits, &in, &none, 8, 0, 0));
    REC(rt_tgsigqueueinfo, 902, in.si_value.sival_int);
    /* A signal that is already there ends the wait, and the old mask comes back. */
    install_b3_action(SIGUSR1, (uintptr_t)d13_saw_signal, SA_SIGINFO, 0);
    const uint64_t empty = 0, first = B3_USR1, second = B3_USR2;
    last_block(first);
    last_raise(SIGUSR1);
    REC(rt_sigsuspend, 900, SYS(rt_sigsuspend, &empty, 8, 0, 0, 0, 0));
    REC(rt_sigsuspend, 901, d13_sigcount);
    REC(rt_sigsuspend, 902, current_mask());
    /* The same descriptor, now for another signal. */
    long fd = SYS(signalfd4, -1, &first, 8, O_NONBLOCK, 0, 0);
    REC(signalfd4, 900, SYS(signalfd4, fd, &second, 8, 0, 0, 0) == fd);
    last_block(first | second);
    last_raise(SIGUSR1);
    last_raise(SIGUSR2);
    static struct signalfd_siginfo seen;
    REC(signalfd4, 901, SYS(read, fd, &seen, sizeof(seen), 0, 0, 0));
    REC(signalfd4, 902, seen.ssi_signo);
    REC(signalfd4, 903, SYS(read, fd, &seen, sizeof(seen), 0, 0, 0));
    close_fd(fd);
}

/* SIGUSR1 and SIGUSR2 get through together. The kernel starts both handlers, the
 * second on top of the first. So that one runs first, unless the first blocks it. */
static volatile uint64_t last_order, last_order_after_wait;
static volatile long last_wait_result;
static enum { LAST_RETURNS, LAST_WAITS, LAST_JUMPS } last_first_handler;

static void last_note_order(int sig) {
    const uint64_t usr1 = B3_USR1;
    last_order = last_order * 100 + (uint64_t)sig;
    if (sig != SIGUSR1) return;
    if (last_first_handler == LAST_WAITS) {
        last_wait_result = SYS(rt_sigsuspend, &usr1, 8, 0, 0, 0, 0);
        last_order_after_wait = last_order;
    }
    if (last_first_handler == LAST_JUMPS) s2_jump_to(s2_jump_buffer);
}

static long last_suspend_for_two(uint64_t blocked_by_first) {
    const uint64_t none = 0;
    last_order = 0;
    install_b3_action(SIGUSR1, (uintptr_t)last_note_order, 0, blocked_by_first);
    install_b3_action(SIGUSR2, (uintptr_t)last_note_order, 0, 0);
    last_block(B3_USR1 | B3_USR2);
    last_raise(SIGUSR1);
    last_raise(SIGUSR2);
    return SYS(rt_sigsuspend, &none, 8, 0, 0, 0, 0);
}

static __attribute__((noinline)) void last_jump_from_two(uint64_t blocked_by_first) {
    if (s2_jump_save(s2_jump_buffer) == 0) {
        (void)last_suspend_for_two(blocked_by_first);
        finish(218);
    }
    clear_mask();  /* Lets through what the first handler has blocked. */
}

static void last_two_signals(void) {
    last_first_handler = LAST_RETURNS;
    REC(rt_sigsuspend, 900, last_suspend_for_two(d13_negative ? B3_USR2 : 0));
    REC(rt_sigsuspend, 901, last_order);
    REC(rt_sigsuspend, 902, current_mask());
    /* As the garbage collectors of Boehm and IL2CPP stop a thread and let it go on. */
    last_first_handler = LAST_WAITS;
    REC(rt_sigsuspend, 903, last_suspend_for_two(B3_USR2));
    REC(rt_sigsuspend, 904, last_order_after_wait);
    REC(rt_sigsuspend, 905, last_wait_result);
    last_first_handler = LAST_JUMPS;
    last_jump_from_two(0);
    REC(rt_sigsuspend, 906, last_order);
    last_jump_from_two(B3_USR2);
    REC(rt_sigsuspend, 907, last_order);
}

static struct b3_stack last_seen_stack;
static volatile uint64_t last_handler_sp;
static void last_stack_handler(int sig, siginfo_t *info, void *vp) {
    (void)sig;
    (void)info;
    (void)vp;
    last_handler_sp = b6_current_sp();
    last_done(SYS(sigaltstack, 0, &last_seen_stack, 0, 0, 0, 0));
}

static void last_altstack_size(void) {
    struct b3_stack stack = {last_stack, 0, 0, 5119}, now = {0, 0, 0, 0};
    REC(sigaltstack, 900, SYS(sigaltstack, &stack, 0, 0, 0, 0, 0));
    if (!d13_negative) stack.size = 5120;
    REC(sigaltstack, 901, SYS(sigaltstack, &stack, 0, 0, 0, 0, 0));
    last_done(SYS(sigaltstack, 0, &now, 0, 0, 0, 0));
    REC(sigaltstack, 902, now.size);
}

static void last_altstack_autodisarm(void) {
    const int autodisarm = INT32_MIN;
    struct b3_stack stack = {last_stack, d13_negative ? 0 : autodisarm, 0, sizeof(last_stack)}, now = {0, 0, 0, 0};
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)last_stack_handler, SA_SIGINFO | SA_ONSTACK, 0);
    REC(sigaltstack, 900, SYS(sigaltstack, &stack, 0, 0, 0, 0, 0));
    last_done(SYS(sigaltstack, 0, &now, 0, 0, 0, 0));
    REC(sigaltstack, 901, now.flags);
    last_raise(SIGUSR1);
    /* In the handler it is switched off, and afterwards it is there again. */
    REC(sigaltstack, 902, last_handler_sp - (uintptr_t)last_stack < sizeof(last_stack));
    REC(sigaltstack, 903, last_seen_stack.flags & 2);
    last_done(SYS(sigaltstack, 0, &now, 0, 0, 0, 0));
    REC(sigaltstack, 904, now.size);
}

static void last_altstack_bad_new(void) {
    static const struct b3_stack stack = {last_stack, 0, 0, sizeof(last_stack)};
    REC(sigaltstack, 900, SYS(sigaltstack, d13_negative ? (long)&stack : BADPTR, 0, 0, 0, 0, 0));
}

static void last_altstack_bad_old(void) {
    static struct b3_stack stack;
    REC(sigaltstack, 900, SYS(sigaltstack, 0, d13_negative ? (long)&stack : BADPTR, 0, 0, 0, 0));
}
