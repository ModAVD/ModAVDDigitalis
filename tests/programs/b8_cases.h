/* SPDX-License-Identifier: Apache-2.0 */
/* Ordinary owned functional probes. No executable mappings, process
 * protection changes, raw signal-frame reads or instruction-point targeting. */

#define B8_SIGNAL_ROUNDS 100u
#define B8_CLOCK_COUNT 5u
#define B8_GROUP_SLOTS 32u
#define B8_CHUNK_ITERATIONS 512u

static const int b8_clock_ids[B8_CLOCK_COUNT] = {0, 4, 5, 6, 7};
static uint64_t b8_ns(const struct __kernel_timespec *t) {
    return (uint64_t)t->tv_sec * UINT64_C(1000000000) + (uint64_t)t->tv_nsec;
}

static uint64_t b8_monotonic_ns(void) {
    struct __kernel_timespec t = {0, 0};
    if (SYS(clock_gettime, 1, &t, 0, 0, 0, 0) != 0) finish(170);
    return b8_ns(&t);
}

static void b8_clock_queries(void) {
    for (unsigned i = 0; i < B8_CLOCK_COUNT; ++i) {
        struct { uint64_t before; struct __kernel_timespec time; uint64_t after; } t;
        t.before = MAGIC;
        t.time.tv_sec = -1;
        t.time.tv_nsec = -1;
        t.after = MAGIC;
        long rc = SYS(clock_gettime, b8_clock_ids[i], &t.time, 0, 0, 0, 0);
        REC(clock_gettime, 700 + i * 6, rc);
        REC(clock_gettime, 701 + i * 6, t.time.tv_sec);
        REC(clock_gettime, 702 + i * 6, t.time.tv_nsec);
        REC(clock_gettime, 703 + i * 6, b8_ns(&t.time));
        REC(clock_gettime, 704 + i * 6, t.before);
        REC(clock_gettime, 705 + i * 6, t.after);
    }
    for (unsigned i = 0; i < B8_CLOCK_COUNT; ++i) {
        struct __kernel_timespec t = {-1, -1};
        REC(clock_getres, 700 + i * 3, SYS(clock_getres, b8_clock_ids[i], &t, 0, 0, 0, 0));
        REC(clock_getres, 701 + i * 3, t.tv_sec);
        REC(clock_getres, 702 + i * 3, t.tv_nsec);
    }
    struct { long seconds, microseconds; } tv = {-1, -1};
    REC(gettimeofday, 700, SYS(gettimeofday, &tv, 0, 0, 0, 0, 0));
    REC(gettimeofday, 701, tv.seconds);
    REC(gettimeofday, 702, tv.microseconds);
    REC(gettimeofday, 703, (uint64_t)tv.seconds * UINT64_C(1000000) + (uint64_t)tv.microseconds);
}

static void b8_identity_queries(void) {
    uint32_t ids[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    REC(getresuid, 700, SYS(getresuid, &ids[0], &ids[1], &ids[2], 0, 0, 0));
    for (unsigned i = 0; i < 3; ++i) REC(getresuid, 701 + i, ids[i]);
    for (unsigned i = 0; i < 3; ++i) ids[i] = UINT32_MAX;
    REC(getresgid, 700, SYS(getresgid, &ids[0], &ids[1], &ids[2], 0, 0, 0));
    for (unsigned i = 0; i < 3; ++i) REC(getresgid, 701 + i, ids[i]);
    REC(getgroups, 700, SYS(getgroups, 0, 0, 0, 0, 0, 0));
    uint32_t groups[B8_GROUP_SLOTS];
    volatile uint32_t *init = groups;
    for (unsigned i = 0; i < B8_GROUP_SLOTS; ++i) init[i] = UINT32_MAX;
    REC(getgroups, 701, SYS(getgroups, B8_GROUP_SLOTS, groups, 0, 0, 0, 0));
    for (unsigned i = 0; i < B8_GROUP_SLOTS; ++i) REC(getgroups, 702 + i, groups[i]);
}

static void b8_limits_and_scheduler(void) {
    /* Read current process limits and scheduling parameters only. Neither
     * scheduling policy nor credentials nor any resource limit is modified. */
    const int limits[2] = {7, 3}; /* RLIMIT_NOFILE, RLIMIT_STACK */
    for (unsigned i = 0; i < 2; ++i) {
        struct { uint64_t soft, hard; } limit = {0, 0};
        REC(getrlimit, 700 + i * 3, SYS(getrlimit, limits[i], &limit, 0, 0, 0, 0));
        REC(getrlimit, 701 + i * 3, limit.soft);
        REC(getrlimit, 702 + i * 3, limit.hard);
        limit.soft = limit.hard = 0;
        REC(prlimit64, 700 + i * 3, SYS(prlimit64, 0, limits[i], 0, &limit, 0, 0));
        REC(prlimit64, 701 + i * 3, limit.soft);
        REC(prlimit64, 702 + i * 3, limit.hard);
    }
    int priority = -1;
    REC(getpriority, 700, SYS(getpriority, 0, 0, 0, 0, 0, 0));
    REC(sched_getscheduler, 700, SYS(sched_getscheduler, 0, 0, 0, 0, 0, 0));
    REC(sched_getparam, 700, SYS(sched_getparam, 0, &priority, 0, 0, 0, 0));
    REC(sched_getparam, 701, priority);
    for (unsigned i = 0; i < 3; ++i) {
        REC(sched_get_priority_min, 700 + i, SYS(sched_get_priority_min, i, 0, 0, 0, 0, 0));
        REC(sched_get_priority_max, 700 + i, SYS(sched_get_priority_max, i, 0, 0, 0, 0, 0));
    }
    volatile uint64_t stable = UINT64_C(0x123456789ab);
    REC(sched_yield, 700, SYS(sched_yield, 0, 0, 0, 0, 0, 0));
    REC(sched_yield, 701, stable);
}

static void b8_readiness(void) {
    open_pipe();
    int fd = pipefds[0];
    if (fd < 0 || fd >= 1024) finish(171);
    struct { int fd; short events, revents; } event = {fd, 1, -1}; /* POLLIN */
    unsigned long reads[16];
    volatile unsigned long *zero = reads;
    for (unsigned phase = 0; phase < 3; ++phase) {
        if (phase == 1) {
            REC(write, 700, SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0));
        } else if (phase == 2) {
            unsigned char bytes[8] = {0};
            REC(read, 700, SYS(read, pipefds[0], bytes, sizeof(bytes), 0, 0, 0));
            REC(read, 701, little_value(bytes, sizeof(bytes)));
        }
        struct __kernel_timespec zero_time = {0, 0};
        event.revents = -1;
        REC(ppoll, 700 + phase * 2, SYS(ppoll, &event, 1, &zero_time, 0, 8, 0));
        REC(ppoll, 701 + phase * 2, event.revents);
        for (unsigned i = 0; i < 16; ++i) zero[i] = 0;
        reads[(unsigned)fd / 64] = 1UL << ((unsigned)fd % 64);
        zero_time.tv_sec = zero_time.tv_nsec = 0;
        REC(pselect6, 700 + phase * 2, SYS(pselect6, fd + 1, reads, 0, 0, &zero_time, 0));
        REC(pselect6, 701 + phase * 2,
            !!(reads[(unsigned)fd / 64] & (1UL << ((unsigned)fd % 64))));
    }
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
}

static void b8_local_socket_and_advice(void) {
    int pair[2] = {-1, -1};
    if (SYS(socketpair, 1, 1 | O_CLOEXEC, 0, pair, 0, 0) != 0) finish(172);
    /* Ordinary local socket type/error options; no bind or network target. */
    int result = -1;
    unsigned len = sizeof(result);
    REC(getsockopt, 700, SYS(getsockopt, pair[0], 1, 3, &result, &len, 0));
    REC(getsockopt, 701, result);
    REC(getsockopt, 702, len);
    result = -1;
    len = sizeof(result);
    REC(getsockopt, 703, SYS(getsockopt, pair[0], 1, 4, &result, &len, 0));
    REC(getsockopt, 704, result);
    REC(getsockopt, 705, len);
    close_fd(pair[0]);
    close_fd(pair[1]);

    long fd = open_file();
    REC(fadvise64, 700, SYS(fadvise64, fd, 0, 8, 0, 0, 0)); /* NORMAL */
    REC(fadvise64, 701, SYS(fadvise64, fd, 0, 8, 2, 0, 0)); /* SEQUENTIAL */
    unsigned char bytes[8] = {0};
    REC(fadvise64, 702, SYS(read, fd, bytes, sizeof(bytes), 0, 0, 0));
    REC(fadvise64, 703, little_value(bytes, sizeof(bytes)));
    close_fd(fd);
}

static void b8_timer_disarmed(void) {
    long fd = SYS(timerfd_create, 1, O_CLOEXEC | O_NONBLOCK, 0, 0, 0, 0);
    REC(timerfd_create, 700, fd >= 0);
    if (fd < 0) finish(173);
    REC(timerfd_create, 701, SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0));
    REC(timerfd_create, 702, !!(SYS(fcntl, fd, F_GETFL, 0, 0, 0, 0) & O_NONBLOCK));
    struct { struct __kernel_timespec interval, value; } timer = {{-1, -1}, {-1, -1}};
    REC(timerfd_gettime, 700, SYS(timerfd_gettime, fd, &timer, 0, 0, 0, 0));
    REC(timerfd_gettime, 701, timer.interval.tv_sec);
    REC(timerfd_gettime, 702, timer.interval.tv_nsec);
    REC(timerfd_gettime, 703, timer.value.tv_sec);
    REC(timerfd_gettime, 704, timer.value.tv_nsec);
    const struct { struct __kernel_timespec interval, value; } zero = {{0, 0}, {0, 0}};
    timer.interval.tv_sec = timer.interval.tv_nsec = timer.value.tv_sec = timer.value.tv_nsec = -1;
    REC(timerfd_settime, 700, SYS(timerfd_settime, fd, 0, &zero, &timer, 0, 0));
    REC(timerfd_settime, 701, timer.interval.tv_sec);
    REC(timerfd_settime, 702, timer.interval.tv_nsec);
    REC(timerfd_settime, 703, timer.value.tv_sec);
    REC(timerfd_settime, 704, timer.value.tv_nsec);
    uint64_t expirations = MAGIC;
    REC(timerfd_gettime, 705, SYS(read, fd, &expirations, sizeof(expirations), 0, 0, 0));
    REC(timerfd_gettime, 706, expirations);
    close_fd(fd);
}

/* One ordinary signal sender in the same process, one signal in flight per
 * epoch. It observes public progress, never an instruction address or saved
 * signal context. The handler records only the ordinary signal number,
 * recipient ID and phase/progress. All computations are on private data. */
extern long spawn_b8_signal_sender(long, void *, int *, long, int *);
static _Alignas(16) unsigned char b8_sender_stack[65536];
static int b8_sender_ptid, b8_sender_ctid;
static volatile unsigned b8_epoch, b8_progress, b8_ack;
static volatile unsigned b8_phase, b8_handler_phase, b8_handler_progress;
static volatile unsigned b8_received, b8_signum;
static volatile long b8_handler_tid;
static long b8_pid, b8_main_tid;

static void b8_signal_handler(int sig) {
    b8_signum = (unsigned)sig;
    b8_handler_tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    b8_handler_phase = b8_phase;
    b8_handler_progress = __atomic_load_n(&b8_progress, __ATOMIC_ACQUIRE);
    ++b8_received;
    __atomic_store_n(&b8_ack, __atomic_load_n(&b8_epoch, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

void b8_signal_sender(void) {
    const struct __kernel_timespec pause = {0, 100000};
    REC_T(gettid, 700, 1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
    for (unsigned round = 1; round <= B8_SIGNAL_ROUNDS; ++round) {
        while (__atomic_load_n(&b8_epoch, __ATOMIC_ACQUIRE) != round ||
               __atomic_load_n(&b8_progress, __ATOMIC_ACQUIRE) == 0)
            (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
        REC_T(tgkill, 700, 1, round, SYS(tgkill, b8_pid, b8_main_tid, SIGUSR1, 0, 0, 0));
    }
}

static uint64_t b8_compute(unsigned kind) {
    if (kind == 0) {
        volatile uint64_t sum = 0;
        for (unsigned i = 1; i <= B8_CHUNK_ITERATIONS; ++i) sum += i;
        return sum;
    }
    if (kind == 1) {
        volatile uint64_t data[128];
        uint64_t sum = 0;
        for (unsigned i = 0; i < 128; ++i) data[i] = i + 3;
        for (unsigned i = 0; i < 128; ++i) sum += data[i];
        return sum;
    }
    if (kind == 2) {
        _Alignas(4) uint32_t count = 0;
        for (unsigned i = 0; i < B8_CHUNK_ITERATIONS; ++i) {
            uint32_t value, status;
            /* Ordinary atomic increment on this stack word. A lost
             * exclusive reservation is transparently retried. */
            __asm__ volatile ("1: ldxr %w0, [%2]\n"
                              "add %w0, %w0, #1\n"
                              "stxr %w1, %w0, [%2]\n"
                              "cbnz %w1, 1b"
                              : "=&r"(value), "=&r"(status)
                              : "r"(&count) : "memory");
        }
        return count;
    }
    if (kind == 3) {
        volatile double sum = 0;
        for (unsigned i = 0; i < B8_CHUNK_ITERATIONS; ++i) sum += 0.5;
        return (uint64_t)sum;
    }
    uint64_t matched = 0;
    for (unsigned i = 0; i < 128; ++i)
        matched += SYS(getpid, 0, 0, 0, 0, 0, 0) == b8_pid;
    return matched;
}

static void b8_signal_computation(void) {
    const uint64_t expected[5] = {131328, 8512, 512, 256, 128};
    b8_pid = SYS(getpid, 0, 0, 0, 0, 0, 0);
    b8_main_tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    REC(getpid, 700, b8_pid);
    REC(gettid, 700, b8_main_tid);
    action.sa_handler = b8_signal_handler;
    REC(rt_sigaction, 700, SYS(rt_sigaction, SIGUSR1, &action, 0, 8, 0, 0));
    uint64_t mask = UINT64_C(1) << (SIGUSR1 - 1);
    REC(rt_sigprocmask, 700, SYS(rt_sigprocmask, SIG_UNBLOCK, &mask, 0, 8, 0, 0));
    const long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                       CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    b8_sender_ptid = -77;
    b8_sender_ctid = -88;
    long tid = spawn_b8_signal_sender(flags, b8_sender_stack + sizeof(b8_sender_stack),
                                     &b8_sender_ptid, 0, &b8_sender_ctid);
    REC(clone, 700, tid);
    REC(clone, 701, b8_sender_ptid);
    if (tid <= 0) finish(174);
    for (unsigned round = 1; round <= B8_SIGNAL_ROUNDS; ++round) {
        unsigned kind = (round - 1) % 5;
        b8_signum = 0;
        b8_handler_tid = 0;
        b8_handler_phase = b8_handler_progress = 0;
        b8_phase = kind + 1;
        __atomic_store_n(&b8_progress, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&b8_epoch, round, __ATOMIC_RELEASE);
        uint64_t last = 0, bad = 0;
        unsigned chunks = 0;
        const uint64_t start = b8_monotonic_ns();
        do {
            last = b8_compute(kind);
            bad += last != expected[kind];
            ++chunks;
            __atomic_store_n(&b8_progress, chunks, __ATOMIC_RELEASE);
            if ((chunks & 7) == 0) (void)SYS(sched_yield, 0, 0, 0, 0, 0, 0);
            if (b8_monotonic_ns() - start > UINT64_C(10000000000)) break;
        } while (__atomic_load_n(&b8_ack, __ATOMIC_ACQUIRE) != round);
        REC_T(rt_sigaction, 701, 0, round, b8_signum);
        REC_T(rt_sigaction, 702, 0, round, b8_received);
        REC_T(rt_sigaction, 703, 0, round, b8_handler_phase);
        REC_T(gettid, 701, 0, round, b8_handler_tid);
        REC_T(rt_sigaction, 704, 0, round, b8_handler_progress);
        REC_T(rt_sigaction, 705, 0, round, last);
        REC_T(rt_sigaction, 706, 0, round, bad);
        REC_T(rt_sigaction, 707, 0, round, chunks);
        if (__atomic_load_n(&b8_ack, __ATOMIC_ACQUIRE) != round) finish(174);
    }
    const struct __kernel_timespec pause = {0, 1000000};
    const uint64_t start = b8_monotonic_ns();
    int ctid;
    while ((ctid = __atomic_load_n(&b8_sender_ctid, __ATOMIC_ACQUIRE)) != 0 &&
           b8_monotonic_ns() - start < UINT64_C(10000000000))
        (void)SYS(futex, &b8_sender_ctid, FUTEX_WAIT, ctid, &pause, 0, 0);
    REC(clone, 702, ctid);
}

static void b8_named_case(const char *arg) {
    if (same_string(arg, "b8-clock-queries")) b8_clock_queries();
    else if (same_string(arg, "b8-identity-queries")) b8_identity_queries();
    else if (same_string(arg, "b8-limits-scheduler")) b8_limits_and_scheduler();
    else if (same_string(arg, "b8-readiness")) b8_readiness();
    else if (same_string(arg, "b8-local-socket-advice")) b8_local_socket_and_advice();
    else if (same_string(arg, "b8-timer-disarmed")) b8_timer_disarmed();
    else if (same_string(arg, "b8-signal-computation")) b8_signal_computation();
    else return;
    finish(EXIT_STATUS);
}
