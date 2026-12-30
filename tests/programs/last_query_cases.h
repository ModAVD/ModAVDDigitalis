/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary queries about the own process, its limits and its
 * scheduling, and the clocks and timers. */

static void last_identity_queries(void) {
    unsigned ids[3] = {7, 7, 7};
    /* The second pointer is bad: the first word is written, the third is not. */
    REC(getresuid, 900, SYS(getresuid, &ids[0], d13_negative ? (long)&ids[1] : BADPTR, &ids[2], 0, 0, 0));
    REC(getresuid, 901, ids[0] == SYS(getuid, 0, 0, 0, 0, 0, 0));
    REC(getresuid, 902, ids[2]);
    ids[0] = 7;
    REC(getresgid, 900, SYS(getresgid, &ids[0], BADPTR, &ids[1], 0, 0, 0));
    REC(getresgid, 901, ids[0] == SYS(getgid, 0, 0, 0, 0, 0, 0));
    REC(getresgid, 902, ids[2]);
    static unsigned groups[64];
    const long count = SYS(getgroups, 0, 0, 0, 0, 0, 0);
    if (count < 2 || count > 64) finish(219);
    groups[0] = 0x71717171;
    REC(getgroups, 900, SYS(getgroups, count - 1, groups, 0, 0, 0, 0));
    REC(getgroups, 901, groups[0]);
    REC(getpriority, 900, SYS(getpriority, 1, 0, 0, 0, 0, 0) == SYS(getpriority, 0, 0, 0, 0, 0, 0));
    REC(getpriority, 901, SYS(getpriority, 9, 0, 0, 0, 0, 0));
    REC(setsid, 900, SYS(setsid, 0, 0, 0, 0, 0, 0));
    unsigned char bytes[16];
    d13_poison_output(bytes, sizeof(bytes));
    REC(getrandom, 900, SYS(getrandom, bytes + 4, 8, 1, 0, 0, 0));
    REC(getrandom, 901, little_value(bytes, 4) == UINT32_MAX && little_value(bytes + 12, 4) == UINT32_MAX);
    REC(getrandom, 902, SYS(getrandom, bytes, 8, 0x40, 0, 0, 0));
    REC(prctl, 900, SYS(prctl, 29, 70000, 0, 0, 0, 0));
    REC(prctl, 901, SYS(prctl, 30, 0, 0, 0, 0, 0));
    static struct new_utsname names;
    last_done(SYS(uname, &names, 0, 0, 0, 0, 0));
    REC(uname, 900, little_value((const unsigned char *)names.nodename, 8));
    REC(uname, 901, d13_bounded(names.nodename, 65));
    static struct sysinfo info;
    last_done(SYS(sysinfo, &info, 0, 0, 0, 0, 0));
    REC(sysinfo, 900, info.totalswap * info.mem_unit);
    REC(sysinfo, 901, info.freeswap <= info.totalswap && info.procs > 0);
}

static void last_limit_queries(void) {
    struct last_limit limit = {5, 5};
    REC(getrlimit, 900, SYS(getrlimit, 9, &limit, 0, 0, 0, 0));
    REC(getrlimit, 901, limit.soft);
    REC(getrlimit, 902, limit.hard);
    REC(getrlimit, 903, SYS(getrlimit, 1, &limit, 0, 0, 0, 0));
    REC(getrlimit, 904, limit.soft);
    REC(getrlimit, 905, limit.hard);
    REC(getrlimit, 906, SYS(getrlimit, 99, &limit, 0, 0, 0, 0));
    long child = last_fork(0);
    if (child == 0) {
        const struct last_limit low = {50, 50}, high = {51, 51};
        struct last_limit now = {0, 0};
        const long set = SYS(setrlimit, 7, &low, 0, 0, 0, 0);
        const long read_back = SYS(getrlimit, 7, &now, 0, 0, 0, 0);
        const long raised = SYS(setrlimit, 7, d13_negative ? &low : &high, 0, 0, 0, 0);
        REC(setrlimit, 900, set == 0 && read_back == 0 && now.soft == 50 && now.hard == 50);
        finish(raised == -1 ? 51 : 52);
    }
    REC(setrlimit, 901, last_wait(child));
    /* A mode bit goes to the child's child, and not back to this process. */
    const long mode = SYS(personality, 0xffffffffU, 0, 0, 0, 0, 0);
    child = last_fork(0);
    if (child == 0) {
        if (SYS(personality, mode | 0x4000000, 0, 0, 0, 0, 0) != mode) finish(55);
        const long below = last_fork(0);
        if (below == 0) finish(SYS(personality, 0xffffffffU, 0, 0, 0, 0, 0) == (mode | 0x4000000) ? 53 : 54);
        finish(last_wait(below) >> 8);
    }
    REC(personality, 900, last_wait(child));
    REC(personality, 901, SYS(personality, 0xffffffffU, 0, 0, 0, 0, 0) == mode);
}

struct last_sched { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period; };
_Static_assert(sizeof(struct last_sched) == 48, "first sched_attr");

static void last_scheduler_queries(void) {
    REC(sched_get_priority_max, 900, SYS(sched_get_priority_max, d13_negative ? 0 : 99, 0, 0, 0, 0, 0));
    REC(sched_get_priority_min, 900, SYS(sched_get_priority_min, 99, 0, 0, 0, 0, 0));
    static struct last_sched attr;
    REC(sched_getattr, 900, SYS(sched_getattr, 0, &attr, sizeof(attr), 0, 0, 0));
    REC(sched_getattr, 901, attr.size == sizeof(attr) && attr.policy == SYS(sched_getscheduler, 0, 0, 0, 0, 0, 0) && attr.priority == 0);
    REC(sched_getattr, 902, 20 - attr.nice == SYS(getpriority, 0, 0, 0, 0, 0, 0));
    REC(sched_getattr, 903, SYS(sched_getattr, 0, &attr, 8, 0, 0, 0));
    struct __kernel_timespec slice = {-1, -1};
    REC(sched_rr_get_interval, 900, SYS(sched_rr_get_interval, 0, &slice, 0, 0, 0, 0));
    REC(sched_rr_get_interval, 901, slice.tv_sec == 0 && slice.tv_nsec >= 0 && slice.tv_nsec < 1000000000);
    REC(sched_rr_get_interval, 902, SYS(sched_rr_get_interval, -1, &slice, 0, 0, 0, 0));
    static unsigned long all[128], one[128], back[128];
    REC(sched_getaffinity, 900, SYS(sched_getaffinity, 0, sizeof(all) - 4, all, 0, 0, 0));
    const long bytes = SYS(sched_getaffinity, 0, sizeof(all), all, 0, 0, 0);
    if (bytes <= 0) finish(220);
    unsigned cpu = 0, now = UINT32_MAX;
    for (unsigned i = 0; i < 8 * sizeof(all); ++i)
        if (all[i / 64] >> (i % 64) & 1) cpu = i;
    one[cpu / 64] = 1UL << (cpu % 64);
    REC(sched_setaffinity, 900, SYS(sched_setaffinity, 0, bytes, one, 0, 0, 0));
    last_done(SYS(sched_getaffinity, 0, sizeof(back), back, 0, 0, 0) != bytes);
    unsigned wrong = 0;
    for (unsigned i = 0; i < 128; ++i) wrong += back[i] != one[i];
    REC(sched_setaffinity, 901, wrong);
    last_done(SYS(getcpu, &now, 0, 0, 0, 0, 0));
    REC(sched_setaffinity, 902, now == cpu);
    last_done(SYS(sched_setaffinity, 0, bytes, all, 0, 0, 0));
}

static void last_getcpu(void) {
    unsigned cpu = UINT32_MAX, node = UINT32_MAX, again = UINT32_MAX;
    static unsigned long own[128];
    last_done(SYS(sched_getaffinity, 0, sizeof(own), own, 0, 0, 0) <= 0);
    REC(getcpu, 900, SYS(getcpu, 0, 0, 0, 0, 0, 0));
    REC(getcpu, 901, SYS(getcpu, 0, &node, 0, 0, 0, 0));
    REC(getcpu, 902, node);
    REC(getcpu, 903, SYS(getcpu, &cpu, &again, 0, 0, 0, 0));
    REC(getcpu, 904, cpu < 1024 && (own[cpu / 64] >> (cpu % 64) & 1));
    REC(getcpu, 905, again);
    REC(getcpu, 906, SYS(getcpu, d13_negative ? (long)&cpu : BADPTR, &node, 0, 0, 0, 0));
    REC(getcpu, 907, SYS(getcpu, &cpu, BADPTR, 0, 0, 0, 0));
    REC(getcpu, 908, SYS(getcpu, &cpu, &node, BADPTR, 0, 0, 0));
}

struct last_timer { struct __kernel_timespec interval, value; };
struct last_itimer { int64_t interval_s, interval_us, value_s, value_us; };
struct last_sigevent { uint64_t value; int signum, notify; unsigned char pad[48]; };
_Static_assert(sizeof(struct last_sigevent) == 64, "sigevent");

static uint64_t last_ns(const struct __kernel_timespec *t) {
    return (uint64_t)t->tv_sec * 1000000000 + (uint64_t)t->tv_nsec;
}
static struct __kernel_timespec last_after(uint64_t ns) {
    const uint64_t at = b8_monotonic_ns() + ns;
    return (struct __kernel_timespec){(long long)(at / 1000000000), (long long)(at % 1000000000)};
}

static void last_clock_forms(void) {
    struct __kernel_timespec t = {-1, -1};
    REC(clock_getres, 900, SYS(clock_getres, d13_negative ? 1 : 99, &t, 0, 0, 0, 0));
    REC(clock_getres, 901, SYS(clock_getres, 11, &t, 0, 0, 0, 0));
    REC(clock_getres, 902, last_ns(&t));
    /* These clocks exist where the machine has a clock that can wake it. */
    t = (struct __kernel_timespec){-1, -1};
    REC(clock_gettime, 900, SYS(clock_gettime, 8, &t, 0, 0, 0, 0));
    REC(clock_gettime, 901, t.tv_sec);
    t = (struct __kernel_timespec){-1, -1};
    REC(clock_gettime, 902, SYS(clock_gettime, 9, &t, 0, 0, 0, 0));
    REC(clock_gettime, 903, t.tv_sec);
    /* The number of a clock can name a descriptor. A regular file has no clock. */
    long fd = open_file();
    REC(clock_gettime, 904, SYS(clock_gettime, (int)(~(unsigned)fd << 3 | 3), &t, 0, 0, 0, 0));
    close_fd(fd);
    /* Two ways to read the same clock, across the end of a second. */
    struct { int64_t sec, usec; } wall = {0, 0};
    struct __kernel_timespec before = {0, 0}, after = {0, 0};
    unsigned wrong = 0, crossed = 0;
    const uint64_t start = b8_monotonic_ns();
    int64_t first = 0;
    for (unsigned i = 0; !crossed && b8_monotonic_ns() - start < UINT64_C(20000000000); ++i) {
        last_done(SYS(clock_gettime, 0, &before, 0, 0, 0, 0));
        last_done(SYS(gettimeofday, &wall, 0, 0, 0, 0, 0));
        last_done(SYS(clock_gettime, 0, &after, 0, 0, 0, 0));
        const uint64_t us = (uint64_t)wall.sec * 1000000 + (uint64_t)wall.usec;
        wrong += wall.usec < 0 || wall.usec >= 1000000 || us < last_ns(&before) / 1000 || us > last_ns(&after) / 1000;
        if (!i) first = wall.sec;
        crossed = wall.sec > first;
    }
    REC(gettimeofday, 900, crossed);
    REC(gettimeofday, 901, wrong);
}

static void last_clock_bad_output(void) {
    struct __kernel_timespec t;
    REC(clock_gettime, 900, SYS(clock_gettime, 1, d13_negative ? (long)&t : BADPTR, 0, 0, 0, 0));
}

static void last_sleeps(void) {
    struct __kernel_timespec until = last_after(20000000), rest = {-1, -1};
    REC(clock_nanosleep, 900, SYS(clock_nanosleep, 1, 1, &until, &rest, 0, 0));
    REC(clock_nanosleep, 901, b8_monotonic_ns() >= last_ns(&until));
    REC(clock_nanosleep, 902, SYS(clock_nanosleep, 1, 1, &until, 0, 0, 0));
    until.tv_nsec = 1000000000;
    REC(clock_nanosleep, 903, SYS(clock_nanosleep, 1, 1, &until, 0, 0, 0));
    /* A timer that keeps coming back ends the long sleep. */
    clear_mask();
    install_b3_action(SIGALRM, (uintptr_t)d13_saw_signal, SA_SIGINFO, 0);
    const struct last_itimer often = {0, 20000, 0, 20000}, off = {0, 0, 0, 0};
    const struct __kernel_timespec whole = {d13_negative ? 0 : 60, 0};
    last_done(SYS(setitimer, 0, &often, 0, 0, 0, 0));
    REC(nanosleep, 900, SYS(nanosleep, &whole, &rest, 0, 0, 0, 0));
    last_done(SYS(setitimer, 0, &off, 0, 0, 0, 0));
    REC(nanosleep, 901, rest.tv_sec >= 0 && rest.tv_nsec >= 0 && rest.tv_nsec < 1000000000 && last_ns(&rest) > 0 && last_ns(&rest) < 60000000000);
    REC(nanosleep, 902, d13_sigcount > 0);
}

static void last_timers(void) {
    const uint64_t bit = B3_USR1;
    const struct __kernel_timespec limit = {20, 0}, none = {0, 0};
    static struct last_timer set, got;
    last_done(SYS(rt_sigprocmask, SIG_BLOCK, &bit, 0, 8, 0, 0));
    int cpu = -1, first = -1, second = -1;
    REC(timer_create, 900, SYS(timer_create, 2, 0, &cpu, 0, 0, 0));
    REC(timer_create, 901, SYS(timer_gettime, cpu, &got, 0, 0, 0, 0));
    REC(timer_create, 902, last_ns(&got.value) + last_ns(&got.interval));
    struct last_sigevent event = {0x1234567890, SIGUSR1, 0, {0}};
    last_done(SYS(timer_create, 1, &event, &first, 0, 0, 0));
    last_done(SYS(timer_create, 1, &event, &second, 0, 0, 0));
    REC(timer_delete, 900, SYS(timer_delete, second, 0, 0, 0, 0, 0));
    REC(timer_delete, 901, SYS(timer_gettime, second, &got, 0, 0, 0, 0));
    REC(timer_delete, 902, SYS(timer_gettime, first, &got, 0, 0, 0, 0));
    set.value = (struct __kernel_timespec){100, 0};
    set.interval = (struct __kernel_timespec){7, 5};
    last_done(SYS(timer_settime, first, 0, &set, 0, 0, 0));
    REC(timer_gettime, 900, SYS(timer_gettime, first, &got, 0, 0, 0, 0));
    REC(timer_gettime, 901, last_ns(&got.interval));
    REC(timer_gettime, 902, last_ns(&got.value) > 0 && last_ns(&got.value) <= UINT64_C(100000000000));
    /* At a point in time, once. The signal carries the timer's own value. */
    siginfo_t info = {0};
    set.value = last_after(d13_negative ? UINT64_C(3600000000000) : 20000000);
    set.interval = none;
    REC(timer_settime, 900, SYS(timer_settime, first, 1, &set, &got, 0, 0));
    REC(timer_settime, 901, SYS(rt_sigtimedwait, &bit, &info, d13_negative ? &none : &limit, 8, 0, 0));
    REC(timer_settime, 902, info.si_code == -2 && info.si_value.sival_ptr == (void *)0x1234567890);
    REC(timer_settime, 903, b8_monotonic_ns() >= last_ns(&set.value));
    REC(timer_settime, 904, last_ns(&got.interval));
    /* Every millisecond, and nobody takes the signal for at least 30 of them. */
    set.value = set.interval = (struct __kernel_timespec){0, 1000000};
    last_done(SYS(timer_settime, first, 0, &set, 0, 0, 0));
    const struct __kernel_timespec wait = last_after(30000000);
    while (SYS(clock_nanosleep, 1, 1, &wait, 0, 0, 0) != 0) {}
    REC(timer_getoverrun, 900, SYS(rt_sigtimedwait, &bit, &info, &limit, 8, 0, 0));
    const long missed = SYS(timer_getoverrun, first, 0, 0, 0, 0, 0);
    REC(timer_getoverrun, 901, missed >= 25 && info.si_overrun >= 25);
    last_done(SYS(timer_delete, first, 0, 0, 0, 0, 0));
    last_done(SYS(timer_delete, cpu, 0, 0, 0, 0, 0));
}

static void last_interval_timers(void) {
    struct last_itimer now = {-1, -1, -1, -1}, set = {3, 250000, 100, 0};
    REC(getitimer, 900, SYS(getitimer, 1, &now, 0, 0, 0, 0));
    REC(getitimer, 901, now.interval_s | now.interval_us | now.value_s | now.value_us);
    if (d13_negative) set.value_s = 0;
    REC(setitimer, 900, SYS(setitimer, 1, &set, 0, 0, 0, 0));
    last_done(SYS(getitimer, 1, &now, 0, 0, 0, 0));
    REC(setitimer, 901, now.value_s >= 1 && now.value_s <= 100);
    REC(setitimer, 902, now.interval_s * 1000000 + now.interval_us);
    set.value_s = 0;
    REC(setitimer, 903, SYS(setitimer, 1, &set, &now, 0, 0, 0));
    REC(setitimer, 904, SYS(setitimer, 9, &set, 0, 0, 0, 0));
}

static void last_timer_descriptors(void) {
    static struct last_timer set, got;
    uint64_t count = 0;
    long wall = SYS(timerfd_create, 0, 0, 0, 0, 0, 0);
    REC(timerfd_create, 900, wall >= 0 ? 1 : wall);
    REC(timerfd_create, 901, SYS(fcntl, wall, F_GETFD, 0, 0, 0, 0));
    REC(timerfd_create, 902, flags_of(wall) & O_NONBLOCK);
    REC(timerfd_create, 903, SYS(timerfd_create, 2, 0, 0, 0, 0, 0));
    long fd = SYS(timerfd_create, 1, 0, 0, 0, 0, 0);
    if (!d13_negative) set.value.tv_sec = 100;
    set.interval.tv_nsec = 9;
    last_done(SYS(timerfd_settime, fd, 0, &set, 0, 0, 0));
    REC(timerfd_gettime, 900, SYS(timerfd_gettime, fd, &got, 0, 0, 0, 0));
    REC(timerfd_gettime, 901, last_ns(&got.value) > 0 && last_ns(&got.value) <= UINT64_C(100000000000));
    REC(timerfd_gettime, 902, last_ns(&got.interval));
    REC(timerfd_gettime, 903, SYS(timerfd_gettime, 1, &got, 0, 0, 0, 0));
    set.value = last_after(20000000);
    set.interval.tv_nsec = 0;
    REC(timerfd_settime, 900, SYS(timerfd_settime, fd, 1, &set, 0, 0, 0));
    REC(timerfd_settime, 901, SYS(read, fd, &count, 8, 0, 0, 0));
    REC(timerfd_settime, 902, count);
    REC(timerfd_settime, 903, b8_monotonic_ns() >= last_ns(&set.value));
    REC(timerfd_settime, 904, SYS(timerfd_settime, fd, 8, &set, 0, 0, 0));
    close_fd(fd);
    close_fd(wall);
}

static void last_signal_permissions(void) {
    /* Signal 0 only asks. Process 1 belongs to somebody else. */
    REC(kill, 900, SYS(kill, -1, 0, 0, 0, 0, 0));
    REC(kill, 901, SYS(kill, d13_negative ? 0 : 1, 0, 0, 0, 0, 0));
    REC(tgkill, 900, SYS(tgkill, 1, 1, 0, 0, 0, 0));
    REC(tkill, 900, SYS(tkill, SYS(gettid, 0, 0, 0, 0, 0, 0), 0, 0, 0, 0, 0));
    REC(tkill, 901, SYS(tkill, INT32_MAX, 0, 0, 0, 0, 0));
    REC(tkill, 902, SYS(tkill, 0, 0, 0, 0, 0, 0));
}

static void last_robust_list(void) {
    static struct robust_list_head head;
    struct robust_list_head *back = 0;
    unsigned long length = 0;
    head.list.next = &head.list;
    REC(set_robust_list, 900, SYS(set_robust_list, &head, sizeof(head) - 8, 0, 0, 0, 0));
    if (!d13_negative) last_done(SYS(set_robust_list, &head, sizeof(head), 0, 0, 0, 0));
    REC(get_robust_list, 900, SYS(get_robust_list, SYS(gettid, 0, 0, 0, 0, 0, 0), &back, &length, 0, 0, 0));
    REC(get_robust_list, 901, back == &head);
    REC(get_robust_list, 902, length);
    /* Two words. The second one already has another value. */
    static uint32_t words[2] = {5, 6};
    static struct futex_waitv both[2];
    for (unsigned i = 0; i < 2; ++i) {
        both[i].uaddr = (uintptr_t)&words[i];
        both[i].val = 5;
        both[i].flags = 2 | 128;
    }
    struct __kernel_timespec limit = last_after(UINT64_C(5000000000));
    REC(futex_waitv, 900, SYS(futex_waitv, both, 2, 0, &limit, 1, 0));
    REC(futex_waitv, 901, SYS(futex_waitv, both, 2, 1, &limit, 1, 0));
}

static void last_futex_bad_pointer(void) {
    static uint32_t word = 5;
    REC(futex, 900, SYS(futex, d13_negative ? (long)&word : 4096, FUTEX_WAIT, 6, 0, 0, 0));
}

static void last_seccomp_queries(void) {
    /* Questions about the kernel. Nothing is installed. */
    uint32_t action = 0x7fff0000;  /* SECCOMP_RET_ALLOW */
    REC(seccomp, 900, SYS(seccomp, 2, 0, &action, 0, 0, 0));
    if (!d13_negative) action = 0x12340000;
    REC(seccomp, 901, SYS(seccomp, 2, 0, &action, 0, 0, 0));
    uint16_t sizes[4] = {0, 0, 0, 77};
    REC(seccomp, 902, SYS(seccomp, 3, 0, sizes, 0, 0, 0));
    REC(seccomp, 903, sizes[0] >= 80 && sizes[1] >= 24 && sizes[2] >= 64);
    REC(seccomp, 904, sizes[3]);
    REC(seccomp, 905, SYS(seccomp, 99, 0, 0, 0, 0, 0));
}
