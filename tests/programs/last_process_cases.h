/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary process calls. Only own children are created, waited
 * for, signalled and looked into. */
static long last_wait(long child) {
    int status = -1;
    if (child <= 0) finish(214);
    long rc;
    while ((rc = SYS(wait4, child, &status, 0, 0, 0, 0)) == -4) {}
    if (rc != child) finish(215);
    return status;
}
static long last_fork(long flags) {
    long child = SYS(clone, SIGCHLD | flags, 0, 0, 0, 0, 0);
    if (child < 0) finish(216);
    return child;
}
static uint64_t last_cpu_ns(void) {
    struct __kernel_timespec t = {0, 0};
    last_done(SYS(clock_gettime, 2, &t, 0, 0, 0, 0));
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

/* Children that never touch the stack they share or were given. x5 is not an
 * argument of clone, so both sides still have it afterwards. */
extern long last_clone_exit(long flags, void *stack);
extern long last_clone_store(long flags, void *stack, int *parent_tid, long tls, int *child_tid, uint64_t *where);
extern long last_clone_ignore(long flags, void *stack, int *parent_tid, long tls, int *child_tid, const struct b3_action *action);
extern long last_clone_link(long flags, void *stack, int *parent_tid, long tls, int *child_tid, uint64_t *where);
__asm__(".text\n.balign 4\n"
        ".type last_clone_exit,%function\nlast_clone_exit:\n"
        "mov x2,#0\nmov x3,#0\nmov x4,#0\nmov x8,#220\nsvc #0\ncbnz x0,1f\n"
        "mov x0,#55\nmov x8,#93\nsvc #0\n1: ret\n.size last_clone_exit,.-last_clone_exit\n"
        ".type last_clone_store,%function\nlast_clone_store:\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\n"
        "mov x9,#77\nstr x9,[x5]\nmov x0,#52\nmov x8,#93\nsvc #0\n1: ret\n"
        ".size last_clone_store,.-last_clone_store\n"
        ".type last_clone_ignore,%function\nlast_clone_ignore:\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\n"
        "mov x0,#10\nmov x1,x5\nmov x2,#0\nmov x3,#8\nmov x8,#134\nsvc #0\n"
        "add x0,x0,#53\nmov x8,#93\nsvc #0\n1: ret\n.size last_clone_ignore,.-last_clone_ignore\n"
        ".type last_clone_link,%function\nlast_clone_link:\n"
        "str x30,[x5]\nmov x8,#220\nsvc #0\ncbnz x0,1f\n"
        "str x30,[x5,#8]\nmov x0,#0\nmov x8,#93\nsvc #0\n1: ret\n"
        ".size last_clone_link,.-last_clone_link\n");
static unsigned char last_stack[65536] __attribute__((aligned(16)));
static void *const last_stack_top = last_stack + sizeof(last_stack);

static void last_clone_flags(void) {
    static const uint32_t flags[] = {0x00400000, 0x80000000, CLONE_PTRACE, CLONE_SYSVSEM, CLONE_UNTRACED};
    for (unsigned i = 0; i < 5; ++i) {
        long child = last_fork(flags[i]);
        if (child == 0) finish(61 + i + (d13_negative && i == 0));
        const long status = last_wait(child);
        if (i == 0) REC(clone, 900, status);
        if (i == 1) REC(clone, 901, status);
        if (i == 2) REC(clone, 902, status);
        if (i == 3) REC(clone, 903, status);
        if (i == 4) REC(clone, 904, status);
    }
    /* A child of the child that belongs to us, not to its maker. */
    const long own = SYS(getpid, 0, 0, 0, 0, 0, 0);
    long child = last_fork(0);
    if (child == 0) {
        long sibling = last_fork(CLONE_PARENT);
        if (sibling == 0) finish(SYS(getppid, 0, 0, 0, 0, 0, 0) == own ? 66 : 67);
        finish(SYS(wait4, sibling, 0, 0, 0, 0, 0) == -10 ? 65 : 64);
    }
    int status[2] = {-1, -1};
    for (unsigned i = 0; i < 2; ++i)
        if (SYS(wait4, -1, &status[i], 0, 0, 0, 0) <= 0) finish(215);
    REC(clone, 905, status[0] + status[1]);
}

static long last_refused(long rc) {
    if (rc == 0) finish(99);
    if (rc < 0) return rc;
    (void)last_wait(rc);
    return 1;
}

static void last_clone_refused(void) {
    REC(clone, 900, last_refused(SYS(clone, SIGCHLD | (d13_negative ? 0 : CLONE_SIGHAND), 0, 0, 0, 0, 0)));
    REC(clone, 901, last_refused(SYS(clone, SIGCHLD | CLONE_THREAD, 0, 0, 0, 0, 0)));
    REC(clone, 902, last_refused(SYS(clone, SIGCHLD | CLONE_NEWNS | CLONE_FS, 0, 0, 0, 0, 0)));
}

static int last_tid_word;
static long last_thread_flags(void) {
    last_tid_word = 1;
    return CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_CHILD_CLEARTID;
}
static void last_join(void) {
    int current;
    while ((current = __atomic_load_n(&last_tid_word, __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &last_tid_word, FUTEX_WAIT, current, 0, 0, 0);
}

static void last_clone_thread_refused(void) {
    /* A thread always shares the signal handlers. */
    static uint64_t word;
    const long flags = last_thread_flags() & ~(d13_negative ? 0L : (long)CLONE_SIGHAND);
    const long rc = last_clone_store(flags, last_stack_top, 0, 0, &last_tid_word, &word);
    REC(clone, 900, rc > 0 ? 1 : rc);
}

static void last_clone_shared_memory(void) {
    /* Always with CLONE_VFORK. Without it both processes run in one C library that
     * does not know the second one, and a lock may miss its wake-up. */
    static uint64_t word;
    const long flags = CLONE_VM | CLONE_VFORK | SIGCHLD;
    long child = d13_negative ? last_clone_exit(flags, last_stack_top)
                              : last_clone_store(flags, last_stack_top, 0, 0, 0, &word);
    long status = last_wait(child);
    REC(clone, 900, word);
    REC(clone, 901, status);
    /* Without CLONE_SIGHAND the child has a copy of the handlers. */
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)d13_saw_signal, SA_SIGINFO, 0);
    static const struct b3_action ignore = {1, 0, 0, 0};
    child = last_clone_ignore(CLONE_VM | CLONE_VFORK | SIGCHLD, last_stack_top, 0, 0, 0, &ignore);
    status = last_wait(child);
    REC(clone, 902, status);
    struct b3_action now = {0, 0, 0, 0};
    last_done(SYS(rt_sigaction, SIGUSR1, 0, &now, 8, 0, 0));
    REC(clone, 903, now.handler == (uintptr_t)d13_saw_signal);
}

static void last_clone_same_stack(void) {
    /* No new stack: the child goes on with the caller's stack pointer, and here
     * it uses no stack at all. */
    int status = -1;
    static uint64_t word;
    const long child = d13_negative ? last_clone_store(SIGCHLD | CLONE_VM, 0, 0, 0, 0, &word)
                                    : last_clone_exit(SIGCHLD | CLONE_VM, 0);
    REC(clone, 900, child > 0 && SYS(wait4, child, &status, 0, 0, 0, 0) == child);
    REC(clone, 901, status);
}

static void last_clone_link_register(void) {
    static uint64_t links[2];
    /* The control's child has a copy of the memory: its answer does not arrive. */
    const long flags = d13_negative ? SIGCHLD : last_thread_flags();
    const long tid = last_clone_link(flags, last_stack_top, 0, 0, &last_tid_word, links);
    if (tid <= 0) finish(217);
    if (d13_negative) (void)last_wait(tid);
    else last_join();
    REC(clone, 900, links[0] == links[1]);
}

static void last_clone_null_parent_tid(void) {
    /* The kernel tries to store the number and does not mind that it cannot. */
    static uint64_t word;
    const long flags = last_thread_flags() | CLONE_PARENT_SETTID;
    const long tid = last_clone_store(d13_negative ? flags & ~(long)CLONE_VM : flags, last_stack_top, 0, 0, &last_tid_word, &word);
    REC(clone, 900, tid > 0 ? 1 : tid);
    if (tid > 0) last_join();
}

static void last_fork_with_threads(void) {
    /* The child starts with the calling thread alone, and can start its own. */
    s2_worker_kind = S2_GROUP_EXIT;
    if (s2_start(1, 0) <= 0) finish(217);
    while (!b4_acquire(&s2_spinning)) yield_guest();
    long child = last_fork(0);
    if (child == 0) {
        s2_worker_kind = S2_CHURN;
        unsigned good = 0;
        for (unsigned round = 1; round <= (d13_negative ? 2U : 3U); ++round) {
            s2_results[0] = 0;
            if (s2_start(0, round) <= 0) finish(217);
            s2_join(0);
            good += s2_results[0] == s2_churn_result(0, round);
        }
        finish(good == 3 ? 57 : 58);
    }
    REC(clone, 900, last_wait(child));
}

static void last_clone3_processes(void) {
    static struct clone_args args;
    args.exit_signal = SIGCHLD;
    long child = SYS(clone3, &args, sizeof(args), 0, 0, 0, 0);
    if (child == 0) finish(d13_negative ? 42 : 41);
    REC(clone3, 900, last_wait(child));
    /* Handlers go back to the default. What is ignored stays ignored. */
    install_b3_action(SIGUSR1, (uintptr_t)d13_saw_signal, SA_SIGINFO, 0);
    install_b3_action(SIGUSR2, 1, 0, 0);
    args.flags = UINT64_C(0x100000000);
    child = SYS(clone3, &args, sizeof(args), 0, 0, 0, 0);
    if (child == 0) {
        struct b3_action first = {9, 0, 0, 0}, second = {9, 0, 0, 0};
        last_done(SYS(rt_sigaction, SIGUSR1, 0, &first, 8, 0, 0));
        last_done(SYS(rt_sigaction, SIGUSR2, 0, &second, 8, 0, 0));
        finish(70 + (first.handler == 0) + 2 * (second.handler == 1));
    }
    REC(clone3, 901, last_wait(child));
}

static volatile uint64_t last_child_word;
static const uint64_t last_child_mask = B3_USR1;

/* A child that has set its own word, says so, and waits for one signal. */
static long last_waiting_child(int ready) {
    long child = last_fork(0);
    if (child) return child;
    const struct __kernel_timespec limit = {25, 0};
    siginfo_t info = {0};
    last_child_word = UINT64_C(0x1122334455667788);
    if (SYS(write, ready, "r", 1, 0, 0, 0) != 1) finish(217);
    const long got = SYS(rt_sigtimedwait, &last_child_mask, &info, &limit, 8, 0, 0);
    finish(got == SIGUSR1 && info.si_code == 0 && info.si_pid == SYS(getppid, 0, 0, 0, 0, 0, 0) ? (last_child_word == 99 ? 62 : 63) : 60);
}

static void last_child_control(void) {
    int notes[2];
    char byte;
    long file = open_file();
    last_child_word = 5;
    last_done(SYS(pipe2, notes, O_CLOEXEC, 0, 0, 0, 0));
    last_done(SYS(rt_sigprocmask, SIG_BLOCK, &last_child_mask, 0, 8, 0, 0));
    const long child = last_waiting_child(notes[1]), second = last_waiting_child(notes[1]);
    last_done(SYS(read, notes[0], &byte, 1, 0, 0, 0) != 1 || SYS(read, notes[0], &byte, 1, 0, 0, 0) != 1);
    int status = -7;
    REC(wait4, 900, SYS(wait4, child, &status, 1, 0, 0, 0));
    REC(wait4, 901, status);
    REC(getsid, 900, SYS(getsid, child, 0, 0, 0, 0, 0) == SYS(getsid, 0, 0, 0, 0, 0, 0));
    REC(getpgid, 900, SYS(getpgid, child, 0, 0, 0, 0, 0) == SYS(getpgid, 0, 0, 0, 0, 0, 0));
    last_done(SYS(setpgid, child, child, 0, 0, 0, 0));
    REC(getpgid, 901, SYS(getpgid, child, 0, 0, 0, 0, 0) == child);
    REC(setpgid, 900, SYS(setpgid, second, child, 0, 0, 0, 0));
    REC(setpgid, 901, SYS(getpgid, second, 0, 0, 0, 0, 0) == child);
    int priority = -1;
    REC(sched_getparam, 900, SYS(sched_getparam, child, &priority, 0, 0, 0, 0));
    REC(sched_getparam, 901, priority);
    REC(sched_getscheduler, 900, SYS(sched_getscheduler, child, 0, 0, 0, 0, 0));
    REC(sched_setscheduler, 900, SYS(sched_setscheduler, child, 3, &priority, 0, 0, 0));
    REC(sched_setscheduler, 901, SYS(sched_getscheduler, child, 0, 0, 0, 0, 0));
    REC(sched_setparam, 900, SYS(sched_setparam, child, &priority, 0, 0, 0, 0));
    REC(sched_setparam, 901, SYS(sched_getscheduler, child, 0, 0, 0, 0, 0));
    const long usual = SYS(getpriority, 0, child, 0, 0, 0, 0);
    REC(setpriority, 900, SYS(setpriority, 0, child, 20 - usual + 3, 0, 0, 0));
    REC(setpriority, 901, usual - SYS(getpriority, 0, child, 0, 0, 0, 0));
    struct last_limit limit = {0, 0}, old = {0, 0};
    last_done(SYS(prlimit64, child, 7, 0, &limit, 0, 0));
    limit.soft = d13_negative ? 65 : 64;
    REC(prlimit64, 900, SYS(prlimit64, child, 7, &limit, &old, 0, 0));
    REC(prlimit64, 901, old.hard == limit.hard && old.soft != limit.soft);
    old.soft = 0;
    last_done(SYS(prlimit64, child, 7, 0, &old, 0, 0));
    REC(prlimit64, 902, old.soft);
    /* The child's memory, where it has another value than ours. */
    uint64_t here = 0;
    struct last_iovec local = {&here, 8}, remote = {(void *)&last_child_word, 8}, nowhere = {(void *)8, 8};
    REC(process_vm_readv, 900, SYS(process_vm_readv, child, &local, 1, &remote, 1, 0));
    REC(process_vm_readv, 901, here);
    REC(process_vm_readv, 902, last_child_word);
    REC(process_vm_readv, 903, SYS(process_vm_readv, child, &local, 1, &nowhere, 1, 0));
    here = 99;
    REC(process_vm_writev, 900, SYS(process_vm_writev, child, &local, 1, &remote, 1, 0));
    REC(process_vm_writev, 901, SYS(process_vm_writev, child, &local, 1, &nowhere, 1, 0));
    REC(process_vm_writev, 902, last_child_word);
    const long process = SYS(pidfd_open, child, O_NONBLOCK, 0, 0, 0, 0);
    REC(pidfd_open, 900, SYS(fcntl, process, F_GETFD, 0, 0, 0, 0));
    REC(pidfd_open, 901, flags_of(process) & O_NONBLOCK);
    const long taken = SYS(pidfd_getfd, process, file, 0, 0, 0, 0);
    REC(pidfd_getfd, 900, taken >= 0 ? 1 : taken);
    REC(pidfd_getfd, 901, last_file_word(taken, 0));
    REC(pidfd_getfd, 902, SYS(fcntl, taken, F_GETFD, 0, 0, 0, 0));
    REC(pidfd_getfd, 903, SYS(pidfd_getfd, process, 9999, 0, 0, 0, 0));
    REC(pidfd_getfd, 904, SYS(pidfd_getfd, process, file, 1, 0, 0, 0));
    REC(pidfd_send_signal, 900, SYS(pidfd_send_signal, process, SIGUSR1, 0, 0, 0, 0));
    siginfo_t info = {0};
    REC(waitid, 900, SYS(waitid, 1, child, &info, 4, 0, 0));
    REC(waitid, 901, info.si_pid == child ? info.si_status : -1);
    REC(waitid, 902, SYS(waitid, 1, child, &info, 4, 0, 0));
    last_done(SYS(kill, second, SIGUSR1, 0, 0, 0, 0));
    if (last_wait(second) != 63 << 8) finish(218);
}

static void last_orphan(void) {
    /* This process asks to become the parent of orphans below it. */
    const long own = SYS(getpid, 0, 0, 0, 0, 0, 0);
    if (!d13_negative) last_done(SYS(prctl, 36, 1, 0, 0, 0, 0));
    int alive[2], done[2];
    last_done(SYS(pipe2, alive, 0, 0, 0, 0, 0));
    last_done(SYS(pipe2, done, 0, 0, 0, 0, 0));
    long child = last_fork(0);
    if (child == 0) {
        const long parent = SYS(getpid, 0, 0, 0, 0, 0, 0);
        if (last_fork(0) != 0) finish(0);
        const struct __kernel_timespec pause = {0, 1000000};
        for (unsigned i = 0; i < 20000 && SYS(getppid, 0, 0, 0, 0, 0, 0) == parent; ++i)
            (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
        const char answer = SYS(getppid, 0, 0, 0, 0, 0, 0) == own ? 58 : 59;
        if (SYS(write, done[1], &answer, 1, 0, 0, 0) != 1) finish(217);
        finish(answer);
    }
    last_done(last_wait(child));
    char answer = 0;
    last_done(SYS(read, done[0], &answer, 1, 0, 0, 0) != 1);
    REC(getppid, 900, answer);
    int status = -1;
    const long reaped = SYS(wait4, -1, &status, 0, 0, 0, 0);
    REC(getppid, 901, reaped > 0 ? status : reaped);
}

static void last_child_accounting(void) {
    long child = last_fork(0);
    if (child == 0) {
        volatile uint64_t work = 1;
        while (last_cpu_ns() < (d13_negative ? 0 : 80000000))
            for (unsigned i = 0; i < 1000; ++i) work = work * 5 + 3;
        finish(work != 0 ? 44 : 45);
    }
    if (last_wait(child) != 44 << 8) finish(218);
    struct d13_tms ticks;
    struct d13_usage usage;
    d13_poison_output(&ticks, sizeof(ticks));
    d13_poison_output(&usage, sizeof(usage));
    last_done(SYS(times, &ticks, 0, 0, 0, 0, 0) == -14);
    REC(times, 900, ticks.tms_cutime + ticks.tms_cstime >= 5);
    REC(getrusage, 900, SYS(getrusage, -1, &usage, 0, 0, 0, 0));
    REC(getrusage, 901, (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 + usage.ru_utime.tv_usec + usage.ru_stime.tv_usec >= 70000);
    REC(getrusage, 902, usage.ru_minflt > 0 && usage.ru_maxrss > 0);
}

/* A child that lets its parent look into it, stops, and says at the end whether
 * its word was changed meanwhile. */
static long last_traced_child(void) {
    const long child = last_fork(0);
    if (child) {
        int status = -1;
        if (SYS(wait4, child, &status, 0, 0, 0, 0) != child || status != 0x137f) finish(218);
        return child;
    }
    last_child_word = UINT64_C(0x1122334455667788);
    if (SYS(ptrace, 0, 0, 0, 0, 0, 0) != 0) finish(217);
    last_done(SYS(kill, SYS(getpid, 0, 0, 0, 0, 0, 0), SIGSTOP, 0, 0, 0, 0));
    finish(last_child_word == 99 ? 68 : 69);
}

static void last_ptrace_memory(void) {
    enum { peek = 2, poke = 5, resume = 7, options = 0x4200 };
    uint64_t value = 0;
    last_child_word = 5;
    const long child = last_traced_child();
    REC(ptrace, 900, SYS(ptrace, peek, child, &last_child_word, &value, 0, 0));
    REC(ptrace, 901, value);
    REC(ptrace, 902, SYS(ptrace, poke, child, &last_child_word, d13_negative ? 98 : 99, 0, 0));
    REC(ptrace, 903, SYS(ptrace, options, child, 0, 0x100000, 0, 0));
    REC(ptrace, 904, SYS(ptrace, resume, child, 0, 0, 0, 0));
    REC(ptrace, 905, last_wait(child));
    REC(ptrace, 906, SYS(ptrace, peek, child, &last_child_word, &value, 0, 0));
}

static void last_ptrace_registers(void) {
    enum { resume = 7, get_info = 0x4202, get_registers = 0x4204, general = 1, no_such_set = 0x7777 };
    static uint64_t registers[34];
    struct last_iovec part = {registers, sizeof(registers)};
    siginfo_t info = {0};
    const long child = last_traced_child();
    REC(ptrace, 900, SYS(ptrace, get_registers, child, d13_negative ? no_such_set : general, &part, 0, 0));
    REC(ptrace, 901, part.length);
    REC(ptrace, 902, registers[8]);
    REC(ptrace, 903, SYS(ptrace, get_info, child, 0, &info, 0, 0));
    REC(ptrace, 904, info.si_signo);
    last_done(SYS(ptrace, resume, child, 0, 0, 0, 0));
    if (last_wait(child) != 69 << 8) finish(218);
}
