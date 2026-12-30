/* SPDX-License-Identifier: Apache-2.0 */
/* A freestanding Linux/AArch64 ELF; no libc startup or host-native implementation. */
#include <asm/unistd.h>
#include <asm/stat.h>
#include <asm/signal.h>
#include <linux/eventpoll.h>
#include <linux/fcntl.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <linux/time_types.h>
#include <stdint.h>

#if !defined(__aarch64__)
#error Build this same guest binary on the AArch64 reference runner.
#endif

#define SYS(n, a, b, c, d, e, f) call(__NR_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define REC(n, i, v) record(__NR_##n, (i), (v))
#define REC_T(n, i, t, r, v) record_tagged(__NR_##n, (i), (t), (r), (v))
#define MAGIC UINT64_C(0xbadc0ffee1eeab1e)
#define EXIT_STATUS 37

extern long call(long nr, long a, long b, long c, long d, long e, long f);

static int warm_requested;
static void warm_call(long nr, long a, long b, long c, long d, long e, long f) {
    if (!warm_requested) return;
    for (unsigned i = 0; i < 524288; ++i) call(nr, a, b, c, d, e, f);
    char marker = 'W', reply = 0;
    if (SYS(write, 1, &marker, 1, 0, 0, 0) != 1 ||
        SYS(read, 0, &reply, 1, 0, 0, 0) != 1 || reply != 'K') {
        SYS(exit_group, 119, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
}

struct result {
    uint32_t syscall_nr, case_nr;
    int64_t value;
    uint32_t thread, round;
};
_Static_assert(sizeof(struct result) == 24, "binary result format");
/* Real initialized writable load segment, verified by the buffer canaries. */
static volatile uint64_t guard_seed = MAGIC;
static __attribute__((noreturn)) void finish(int status) {
    SYS(exit_group, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void record_tagged(unsigned nr, unsigned id, unsigned thread, unsigned round, int64_t value) {
    /* Each raw observation is a single write immediately, even in a real
     * concurrent worker or if a later operation terminates the process. */
    struct result row = {nr, id, value, thread, round};
    if (SYS(write, 1, &row, sizeof(row), 0, 0, 0) != (long)sizeof(row))
        finish(111);
}

static void record(unsigned nr, unsigned id, int64_t value) {
    record_tagged(nr, id, 0, 0, value);
}

static uint64_t little_value(const unsigned char *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static struct guarded_stat {
    uint64_t before;
    struct stat value;
    uint64_t after;
} st, pathst;
static struct guarded_event {
    uint64_t before;
    struct epoll_event value;
    uint64_t after;
} received;
static struct epoll_event registration;
static unsigned char data[8], pipe_data[8];
static const unsigned char payload[8] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', '!'};
static int pipefds[2];


static long open_file(void) {
    long fd = SYS(openat, AT_FDCWD, "fixture", O_RDONLY | O_CLOEXEC, 0, 0, 0);
    if (fd < 0)
        finish(113);
    return fd;
}

static void open_pipe(void) {
    if (SYS(pipe2, pipefds, O_CLOEXEC | O_NONBLOCK, 0, 0, 0, 0) != 0)
        finish(114);
}

static long open_epoll(void) {
    long ep = SYS(epoll_create1, EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
    if (ep < 0)
        finish(115);
    return ep;
}

static void close_fd(long fd) {
    SYS(close, fd, 0, 0, 0, 0, 0);
}

static long flags_of(long fd) {
    return SYS(fcntl, fd, F_GETFL, 0, 0, 0, 0);
}

static void prepare_event(void) {
    registration.events = EPOLLIN;
    registration.data = UINT64_C(0x0123456789abcdef);
}


#define EXTRA(n, v) (1000 + __NR_##n * 10 + (v))
#define BADPTR 1L
#define LOCK_START INT64_C(0x100000005)
#define LOCK_LEN 17L
static struct flock lock_arg;
static struct epoll_event array[4];
_Static_assert(sizeof(struct epoll_event) == 16, "guest epoll event ABI");
static int other_pipe[2];
static volatile unsigned handled;
static struct sigaction action;
static uint64_t blocked_mask, empty_mask, observed_mask;

static void handler(int signum) {
    if (signum == SIGUSR1) ++handled;
}

static void stat_fields(unsigned nr, const struct stat *p) {
    record(nr, 20, p->st_dev); record(nr, 21, p->st_ino);
    record(nr, 22, p->st_mode); record(nr, 23, p->st_nlink);
    record(nr, 24, p->st_uid); record(nr, 25, p->st_gid);
    record(nr, 26, p->st_rdev); record(nr, 27, p->st_size);
    record(nr, 28, p->st_blksize); record(nr, 29, p->st_blocks);
    record(nr, 30, p->st_atime); record(nr, 31, p->st_atime_nsec);
    record(nr, 32, p->st_mtime); record(nr, 33, p->st_mtime_nsec);
    record(nr, 34, p->st_ctime); record(nr, 35, p->st_ctime_nsec);
}

static long get_rw_file(void) {
    long fd = SYS(openat, AT_FDCWD, "fixture", O_RDWR, 0, 0, 0);
    if (fd < 0) finish(113);
    return fd;
}

static void set_lock(short type, long start, long len) {
    lock_arg.l_type = type;
    lock_arg.l_whence = 0;
    lock_arg.l_start = start;
    lock_arg.l_len = len;
    lock_arg.l_pid = 0;
}

static void fill_events(void) {
    volatile unsigned char *p = (volatile unsigned char *)array;
    /* Distinct bytes: an erroneous packed-host slot copy cannot preserve the sentinel. */
    for (unsigned i = 0; i < sizeof(array); ++i) p[i] = (unsigned char)(0x40 + i);
}

static uint64_t event_word(unsigned slot, unsigned half) {
    return little_value((const unsigned char *)&array[slot] + 8 * half, 8);
}

static void add_event(long ep, int fd, uint64_t value) {
    registration.events = EPOLLIN;
    registration.data = value;
    if (SYS(epoll_ctl, ep, EPOLL_CTL_ADD, fd, &registration, 0, 0) != 0) finish(118);
}

static void flag_case(unsigned id, const char *path, long flags) {
    long fd = SYS(openat, AT_FDCWD, path, flags, 0, 0, 0);
    REC(fcntl, id, fd >= 0 ? 1 : fd);
    REC(fcntl, id + 1, flags_of(fd));
    if (fd >= 0) close_fd(fd);
}

/* B2 cases are names, not syscall-number switches. The legacy selectors remain
 * valid for the already-reviewed 184 observations. Only actual returned values
 * and independently checked process exits appear in the coverage declarations. */
extern long spawn_thread(long flags, void *stack, int *parent_tid, long tls, int *child_tid);
static unsigned char worker_stack[64 * 1024] __attribute__((aligned(16)));
static int parent_tid_word, child_tid_word, worker_ready, worker_release;

static int same_string(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void yield_guest(void) {
    (void)SYS(sched_yield, 0, 0, 0, 0, 0, 0);
}

/* This runs on the distinct runtime-created thread, not a synthetic tag in
 * the parent. Publish observations atomically via the shared output FD. */
void b2_worker(void) {
    REC_T(clone, 3, 1, 0, __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE));
    for (unsigned round = 0; round < 2; ++round) {
        REC_T(getpid, 1, 1, round, SYS(getpid, 0, 0, 0, 0, 0, 0));
        REC_T(gettid, 1, 1, round, SYS(gettid, 0, 0, 0, 0, 0, 0));
    }
    __atomic_store_n(&worker_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&worker_release, __ATOMIC_ACQUIRE)) yield_guest();
    /* The assembly trampoline exits this thread specifically. */
}

static void check_thread_lifecycle(void) {
    parent_tid_word = -77;
    child_tid_word = -88;
    worker_ready = worker_release = 0;
    REC(getpid, 1, SYS(getpid, 0, 0, 0, 0, 0, 0));
    REC(gettid, 1, SYS(gettid, 0, 0, 0, 0, 0, 0));
    const long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                       CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    long tid = spawn_thread(flags, worker_stack + sizeof(worker_stack),
                            &parent_tid_word, 0, &child_tid_word);
    REC(clone, 1, tid);
    REC(clone, 2, __atomic_load_n(&parent_tid_word, __ATOMIC_ACQUIRE));
    if (tid <= 0) finish(124);
    while (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)) yield_guest();
    REC(clone, 4, __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE));
    __atomic_store_n(&worker_release, 1, __ATOMIC_RELEASE);
    /* A real kernel clear-child-tid wake can race with the first FUTEX_WAIT.
     * Its oracle admits wake or the clear race (EAGAIN), not EINTR: no signal is sent. */
    long wait_result = SYS(futex, &child_tid_word, FUTEX_WAIT, tid, 0, 0, 0);
    REC(futex, 1, wait_result);
    int current;
    while ((current = __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE)) != 0) {
        (void)SYS(futex, &child_tid_word, FUTEX_WAIT, current, 0, 0, 0);
    }
    REC(clone, 5, __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE));
    REC(exit, 1, __atomic_load_n(&child_tid_word, __ATOMIC_ACQUIRE));
    finish(EXIT_STATUS);
}

#include "b3_signal_cases.h"
static void b7_worker(unsigned index);
#include "b4_cases.h"
#include "b5_cases.h"
#include "b6_cases.h"
#include "b6_process_cases.h"
#include "b7_exec_names.h"
#include "b6_signal_cases.h"
#include "b7_cases.h"
#include "b8_cases.h"
#include "d13_cases.h"
#include "s2_cases.h"
#include "smc_cases.h"
#include "last_cases.h"

static void named_case(const char *arg) {
    b3_named_case(arg);
    b4_named_case(arg);
    b5_named_case(arg);
    b6_named_case(arg);
    b6_process_named_case(arg);
    b6_signal_named_case(arg);
    b7_named_case(arg);
    b8_named_case(arg);
    d13_named_case(arg);
    s2_named_case(arg);
    smc_named_case(arg);
    last_named_case(arg);
    if (same_string(arg, "identity-main")) {
        REC(getpid, 1, SYS(getpid, 0, 0, 0, 0, 0, 0));
        REC(gettid, 1, SYS(gettid, 0, 0, 0, 0, 0, 0));
        REC(getppid, 1, SYS(getppid, 0, 0, 0, 0, 0, 0));
        finish(EXIT_STATUS);
    }
    if (same_string(arg, "monotonic-clock")) {
        for (unsigned round = 0; round < 2; ++round) {
            struct __kernel_timespec ts = {-1, -1};
            long rc = SYS(clock_gettime, 1 /* CLOCK_MONOTONIC */, &ts, 0, 0, 0, 0);
            REC_T(clock_gettime, 1, 0, round, rc);
            REC_T(clock_gettime, 2, 0, round, ts.tv_sec);
            REC_T(clock_gettime, 3, 0, round, ts.tv_nsec);
            REC_T(clock_gettime, 4, 0, round,
                  (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec);
        }
        finish(EXIT_STATUS);
    }
    if (same_string(arg, "allowed-cpu")) {
        unsigned cpu = UINT32_MAX;
        REC(getcpu, 1, SYS(getcpu, &cpu, 0, 0, 0, 0, 0));
        REC(getcpu, 2, cpu);
        finish(EXIT_STATUS);
    }
    if (same_string(arg, "exit-zero")) finish(0);
    if (same_string(arg, "exit-77")) finish(77);
    if (same_string(arg, "self-signal")) {
        /* The runner creates a new session/process group for every case.
         * Use literal 0 (this group), not an unchecked translated PID that
         * could name an unrelated process if the translator returned garbage. */
        REC(kill, 1, SYS(kill, 0, 0, 0, 0, 0, 0));
        REC(kill, 2, SYS(kill, 0, -1, 0, 0, 0, 0));
        /* Expect real SIGTERM termination of this isolated group, not a
         * fabricated status integer. Permit asynchronous signal safe points. */
        if (SYS(kill, 0, SIGTERM, 0, 0, 0, 0) != 0) finish(123);
        for (;;) yield_guest();
    }
    if (same_string(arg, "clone-tid-lifecycle")) check_thread_lifecycle();
    if (same_string(arg, "exec-host-fixture") || same_string(arg, "exec-missing-file")) {
        char *const av[] = {"./exec-target", "B2EXEC!!", 0};
        char *const ev[] = {"B2_MARKER=from-guest", 0};
        if (same_string(arg, "exec-missing-file")) {
            REC(execve, 2, SYS(execve, "./missing-executable", av, ev, 0, 0, 0));
            finish(EXIT_STATUS);
        }
        /* Successful exec never returns. The neutral host shell fixture
         * actually writes the argv value and exits 52 under both host ISAs. */
        long rc = SYS(execve, "./exec-target", av, ev, 0, 0, 0);
        REC(execve, 1, rc);
        finish(126);
    }
}

/* One independent syscall family per invocation. Setup calls are not claimed
 * as additional coverage. The orchestrator preserves the other families if a
 * single one fails, including on signals, a timeout or a bad process exit. */
void program_main(const char *arg, int warm, const uintptr_t *initial) __attribute__((noreturn));
void program_main(const char *arg, int warm, const uintptr_t *initial) {
    warm_requested = warm;
    s2_initial = initial;
    b6_exec_replacement(arg, initial);
    last_exec_replacement(arg, initial);
    b7_exec_names(arg, initial);
    named_case(arg);
    unsigned nr = 0, digits = 0;
    for (; *arg; ++arg) {
        if (*arg < '0' || *arg > '9' || ++digits > 4)
            finish(116);
        nr = 10 * nr + (unsigned)(*arg - '0');
    }
    if (!digits)
        finish(116);

    long fd, ep, rc;
    switch (nr) {
      case __NR_openat:
        fd = SYS(openat, AT_FDCWD, "fixture", O_RDONLY | O_CLOEXEC, 0, 0, 0);
        REC(openat, 1, fd >= 0 ? 1 : fd);
        REC(openat, 2, SYS(openat, AT_FDCWD, "not-created", O_RDONLY, 0, 0, 0));
        REC(openat, 3, SYS(openat, AT_FDCWD, "fixture", O_RDONLY | O_DIRECTORY, 0, 0, 0));
        if (fd >= 0)
            close_fd(fd);
        break;

      case __NR_fcntl:
        fd = open_file();
        warm_call(__NR_fcntl, fd, F_GETFL, 0, 0, 0, 0);
        REC(fcntl, 1, SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0));
        REC(fcntl, 2, flags_of(fd));
        REC(fcntl, 3, SYS(fcntl, fd, F_SETFL, O_NONBLOCK, 0, 0, 0));
        REC(fcntl, 4, flags_of(fd));
        REC(fcntl, 5, SYS(fcntl, -1, F_GETFD, 0, 0, 0, 0));
        close_fd(fd);
        open_pipe();
        REC(fcntl, 6, SYS(fcntl, pipefds[0], F_GETFD, 0, 0, 0, 0));
        REC(fcntl, 7, SYS(fcntl, pipefds[1], F_GETFD, 0, 0, 0, 0));
        REC(fcntl, 8, flags_of(pipefds[0]));
        REC(fcntl, 9, flags_of(pipefds[1]));
        close_fd(pipefds[0]);
        close_fd(pipefds[1]);
        ep = open_epoll();
        REC(fcntl, 10, SYS(fcntl, ep, F_GETFD, 0, 0, 0, 0));
        close_fd(ep);
        break;

      case __NR_fstat:
        fd = open_file();
        warm_call(__NR_fstat, fd, (long)&st.value, 0, 0, 0, 0);
        st.before = st.after = guard_seed;
        REC(fstat, 1, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
        REC(fstat, 2, st.value.st_mode);
        REC(fstat, 3, st.value.st_size);
        REC(fstat, 4, st.value.st_nlink);
        REC(fstat, 5, st.value.st_ino != 0);
        REC(fstat, 6, st.before == MAGIC && st.after == MAGIC);
        stat_fields(__NR_fstat, &st.value);
        REC(fstat, 7, SYS(fstat, -1, &st.value, 0, 0, 0, 0));
        close_fd(fd);
        break;

      case __NR_newfstatat:
        fd = open_file();
        if (SYS(fstat, fd, &st.value, 0, 0, 0, 0) != 0)
            finish(117);
        pathst.before = pathst.after = guard_seed;
        REC(newfstatat, 1, SYS(newfstatat, AT_FDCWD, "fixture", &pathst.value, 0, 0, 0));
        REC(newfstatat, 2, pathst.value.st_mode);
        REC(newfstatat, 3, pathst.value.st_size);
        REC(newfstatat, 4, pathst.value.st_dev == st.value.st_dev &&
            pathst.value.st_ino == st.value.st_ino && pathst.value.st_uid == st.value.st_uid &&
            pathst.value.st_gid == st.value.st_gid && pathst.value.st_nlink == st.value.st_nlink);
        REC(newfstatat, 5, SYS(newfstatat, AT_FDCWD, "not-created", &pathst.value, 0, 0, 0));
        REC(newfstatat, 6, pathst.before == MAGIC && pathst.after == MAGIC);
        stat_fields(__NR_newfstatat, &pathst.value);
        close_fd(fd);
        break;

      case __NR_read:
        fd = open_file();
        REC(read, 1, SYS(read, fd, data, sizeof(data), 0, 0, 0));
        REC(read, 2, little_value(data, sizeof(data)));
        REC(read, 3, SYS(read, fd, data, 1, 0, 0, 0));
        SYS(lseek, fd, 3, 0, 0, 0, 0);
        REC(read, 4, SYS(read, fd, data, 2, 0, 0, 0));
        REC(read, 5, little_value(data, 2));
        REC(read, 6, SYS(read, -1, data, 1, 0, 0, 0));
        close_fd(fd);
        open_pipe();
        REC(read, 7, SYS(read, pipefds[0], data, 1, 0, 0, 0));
        SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0);
        REC(read, 8, SYS(read, pipefds[0], pipe_data, sizeof(pipe_data), 0, 0, 0));
        REC(read, 9, little_value(pipe_data, sizeof(pipe_data)));
        close_fd(pipefds[0]);
        close_fd(pipefds[1]);
        break;

      case __NR_lseek:
        fd = open_file();
        warm_call(__NR_lseek, fd, 0, 1, 0, 0, 0);
        REC(lseek, 1, SYS(lseek, fd, 3, 0, 0, 0, 0));
        REC(lseek, 2, SYS(lseek, fd, 0, 99, 0, 0, 0));
        close_fd(fd);
        break;

      case __NR_close:
        warm_call(__NR_close, -1, 0, 0, 0, 0, 0);
        REC(close, 6, SYS(close, -1, 0, 0, 0, 0, 0));
        fd = open_file();
        REC(close, 1, SYS(close, fd, 0, 0, 0, 0, 0));
        REC(close, 2, SYS(close, fd, 0, 0, 0, 0, 0));
        open_pipe();
        REC(close, 3, SYS(close, pipefds[0], 0, 0, 0, 0, 0));
        REC(close, 4, SYS(close, pipefds[1], 0, 0, 0, 0, 0));
        ep = open_epoll();
        REC(close, 5, SYS(close, ep, 0, 0, 0, 0, 0));
        break;

      case __NR_pipe2:
        REC(pipe2, 4, SYS(pipe2, pipefds, 1, 0, 0, 0, 0));
        rc = SYS(pipe2, pipefds, O_CLOEXEC | O_NONBLOCK, 0, 0, 0, 0);
        REC(pipe2, 1, rc);
        if (rc == 0) {
            REC(pipe2, 2, pipefds[0] != pipefds[1]);
            REC(pipe2, 3, pipefds[0] >= 0 && pipefds[1] >= 0);
            close_fd(pipefds[0]);
            close_fd(pipefds[1]);
        }
        break;

      case __NR_epoll_create1:
        ep = SYS(epoll_create1, EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
        REC(epoll_create1, 1, ep >= 0 ? 1 : ep);
        REC(epoll_create1, 2, SYS(epoll_create1, 1, 0, 0, 0, 0, 0));
        if (ep >= 0)
            close_fd(ep);
        break;

      case __NR_epoll_ctl:
        open_pipe();
        ep = open_epoll();
        prepare_event();
        REC(epoll_ctl, 1, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], &registration, 0, 0));
        REC(epoll_ctl, 2, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], &registration, 0, 0));
        REC(epoll_ctl, 3, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], 0, 0, 0));
        REC(epoll_ctl, 4, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], 0, 0, 0));
        close_fd(pipefds[0]);
        close_fd(pipefds[1]);
        close_fd(ep);
        break;

      case __NR_epoll_pwait:
        open_pipe();
        ep = open_epoll();
        prepare_event();
        if (SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], &registration, 0, 0) != 0)
            finish(118);
        received.before = received.after = guard_seed;
        REC(epoll_pwait, 1, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
        SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0);
        REC(epoll_pwait, 2, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
        REC(epoll_pwait, 3, received.value.events);
        REC(epoll_pwait, 4, received.value.data);
        REC(epoll_pwait, 5, received.before == MAGIC && received.after == MAGIC);
        REC(epoll_pwait, 6, SYS(epoll_pwait, ep, &received.value, 0, 0, 0, 8));
        SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], 0, 0, 0);
        REC(epoll_pwait, 7, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
        close_fd(pipefds[0]);
        close_fd(pipefds[1]);
        close_fd(ep);
        break;

      case __NR_write:
        open_pipe();
        REC(write, 1, SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0));
        REC(write, 2, SYS(write, -1, payload, 1, 0, 0, 0));
        REC(write, 3, SYS(read, pipefds[0], data, sizeof(data), 0, 0, 0));
        REC(write, 4, little_value(data, sizeof(data)));
        close_fd(pipefds[0]);
        close_fd(pipefds[1]);
        break;


      case EXTRA(openat, 1):
        rc = SYS(openat, AT_FDCWD, "link", O_RDONLY | O_NOFOLLOW, 0, 0, 0);
        REC(openat, 10, rc >= 0 ? 1 : rc);
        if (rc >= 0) close_fd(rc);
        long oldmask = SYS(umask, 0, 0, 0, 0, 0, 0);
        fd = SYS(openat, AT_FDCWD, "new-file", O_CREAT | O_EXCL | O_RDWR, 0642, 0, 0);
        SYS(umask, oldmask, 0, 0, 0, 0, 0);
        REC(openat, 11, fd >= 0 ? 1 : fd);
        if (fd >= 0) {
            SYS(fstat, fd, &st.value, 0, 0, 0, 0);
            REC(openat, 12, st.value.st_mode);
            REC(openat, 13, st.value.st_size);
            close_fd(fd);
        }
        ep = SYS(openat, AT_FDCWD, "subdir", O_RDONLY | O_DIRECTORY, 0, 0, 0);
        REC(openat, 14, ep >= 0 ? 1 : ep);
        fd = SYS(openat, ep, "entry", O_RDONLY, 0, 0, 0);
        REC(openat, 15, fd >= 0 ? 1 : fd);
        REC(openat, 16, SYS(read, fd, data, sizeof(data), 0, 0, 0));
        REC(openat, 17, little_value(data, sizeof(data)));
        if (fd >= 0) close_fd(fd);
        if (ep >= 0) close_fd(ep);
        fd = SYS(openat, AT_FDCWD, "fixture", O_RDONLY | O_DIRECT, 0, 0, 0);
        REC(openat, 18, fd >= 0 ? 1 : fd);
        if (fd >= 0) close_fd(fd);
        break;

      case EXTRA(openat, 2):
        REC(openat, 90, SYS(openat, AT_FDCWD, BADPTR, O_RDONLY, 0, 0, 0));
        break;

      case EXTRA(lseek, 1):
        fd = open_file();
        REC(lseek, 10, SYS(lseek, fd, LOCK_START, 0, 0, 0, 0));
        REC(lseek, 11, SYS(lseek, fd, 7, 1, 0, 0, 0));
        REC(lseek, 12, SYS(lseek, fd, -2, 2, 0, 0, 0));
        REC(lseek, 13, SYS(lseek, fd, -1, 0, 0, 0, 0));
        REC(lseek, 14, SYS(lseek, fd, 0, 2, 0, 0, 0));
        close_fd(fd);
        break;

      case EXTRA(fstat, 1):
        fd = SYS(openat, AT_FDCWD, "/dev/null", O_RDONLY, 0, 0, 0);
        REC(fstat, 40, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
        REC(fstat, 41, st.value.st_rdev);
        REC(fstat, 42, st.value.st_mode);
        if (fd >= 0) close_fd(fd);
        break;
      case EXTRA(fstat, 2):
        fd = open_file();
        REC(fstat, 90, SYS(fstat, fd, BADPTR, 0, 0, 0, 0));
        close_fd(fd);
        break;

      case EXTRA(newfstatat, 1):
        REC(newfstatat, 40, SYS(newfstatat, AT_FDCWD, "/dev/null", &st.value, 0, 0, 0));
        REC(newfstatat, 41, st.value.st_rdev);
        REC(newfstatat, 42, st.value.st_mode);
        break;
      case EXTRA(newfstatat, 2):
        REC(newfstatat, 90, SYS(newfstatat, AT_FDCWD, "fixture", BADPTR, 0, 0, 0));
        break;
      case EXTRA(newfstatat, 3):
        REC(newfstatat, 91, SYS(newfstatat, AT_FDCWD, BADPTR, &st.value, 0, 0, 0));
        break;

      case EXTRA(pipe2, 1):
        rc = SYS(pipe2, pipefds, O_DIRECT, 0, 0, 0, 0);
        REC(pipe2, 10, rc);
        if (rc == 0) { close_fd(pipefds[0]); close_fd(pipefds[1]); }
        break;

      case EXTRA(fcntl, 1):
        flag_case(20, "fixture", O_RDONLY | O_DIRECT);
        flag_case(22, "subdir", O_RDONLY | O_DIRECTORY);
        flag_case(24, "fixture", O_RDONLY | O_NOFOLLOW);
        flag_case(26, "fixture", O_RDONLY | O_LARGEFILE);
        break;

      case EXTRA(fcntl, 2):
        fd = get_rw_file();
        set_lock(F_WRLCK, LOCK_START, LOCK_LEN);
        REC(fcntl, 40, SYS(fcntl, fd, F_GETLK, &lock_arg, 0, 0, 0));
        REC(fcntl, 41, lock_arg.l_type); REC(fcntl, 42, lock_arg.l_whence);
        REC(fcntl, 43, lock_arg.l_start); REC(fcntl, 44, lock_arg.l_len);
        REC(fcntl, 45, lock_arg.l_pid);
        set_lock(F_WRLCK, LOCK_START, LOCK_LEN);
        REC(fcntl, 46, SYS(fcntl, fd, F_SETLK, &lock_arg, 0, 0, 0));
        set_lock(F_WRLCK, LOCK_START + 64, LOCK_LEN);
        REC(fcntl, 47, SYS(fcntl, fd, F_SETLK, &lock_arg, 0, 0, 0));
        set_lock(F_WRLCK, LOCK_START + 64, LOCK_LEN);
        REC(fcntl, 48, SYS(fcntl, fd, F_GETLK, &lock_arg, 0, 0, 0));
        REC(fcntl, 49, lock_arg.l_type);
        set_lock(F_UNLCK, LOCK_START + 64, LOCK_LEN);
        REC(fcntl, 50, SYS(fcntl, fd, F_SETLK, &lock_arg, 0, 0, 0));
        close_fd(fd);
        break;

      case EXTRA(fcntl, 3):
        fd = get_rw_file();
        set_lock(F_WRLCK, LOCK_START, LOCK_LEN);
        REC(fcntl, 60, SYS(fcntl, fd, F_OFD_GETLK, &lock_arg, 0, 0, 0));
        set_lock(F_WRLCK, LOCK_START + 64, LOCK_LEN);
        REC(fcntl, 61, SYS(fcntl, fd, F_OFD_SETLK, &lock_arg, 0, 0, 0));
        set_lock(F_WRLCK, LOCK_START + 128, LOCK_LEN);
        REC(fcntl, 62, SYS(fcntl, fd, F_OFD_SETLKW, &lock_arg, 0, 0, 0));
        set_lock(F_UNLCK, LOCK_START + 64, 128);
        REC(fcntl, 63, SYS(fcntl, fd, F_OFD_SETLK, &lock_arg, 0, 0, 0));
        close_fd(fd);
        break;

      case EXTRA(fcntl, 4):
        fd = open_file();
        ep = SYS(fcntl, fd, F_DUPFD_CLOEXEC, 50, 0, 0, 0);
        REC(fcntl, 70, ep >= 50 ? 1 : ep);
        REC(fcntl, 71, SYS(fcntl, ep, F_GETFD, 0, 0, 0, 0));
        if (ep >= 0) close_fd(ep);
        close_fd(fd);
        open_pipe();
        REC(fcntl, 72, SYS(fcntl, pipefds[0], F_GETPIPE_SZ, 0, 0, 0, 0));
        REC(fcntl, 73, SYS(fcntl, pipefds[0], F_SETPIPE_SZ, 4096, 0, 0, 0));
        REC(fcntl, 74, SYS(fcntl, pipefds[0], F_GETPIPE_SZ, 0, 0, 0, 0));
        close_fd(pipefds[0]); close_fd(pipefds[1]);
        break;
      case EXTRA(fcntl, 5):
        fd = open_file();
        REC(fcntl, 90, SYS(fcntl, fd, F_GETLK, BADPTR, 0, 0, 0));
        close_fd(fd);
        break;
      case EXTRA(fcntl, 6):
        fd = get_rw_file();
        REC(fcntl, 91, SYS(fcntl, fd, F_SETLK, BADPTR, 0, 0, 0));
        close_fd(fd);
        break;

      case EXTRA(epoll_ctl, 1):
        open_pipe(); ep = open_epoll();
        add_event(ep, pipefds[0], UINT64_C(0x1111222233334444));
        registration.events = EPOLLIN | EPOLLET;
        registration.data = UINT64_C(0x5555666677778888);
        REC(epoll_ctl, 10, SYS(epoll_ctl, ep, EPOLL_CTL_MOD, pipefds[0], &registration, 0, 0));
        SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0);
        REC(epoll_ctl, 11, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
        REC(epoll_ctl, 12, received.value.events);
        REC(epoll_ctl, 13, received.value.data);
        close_fd(pipefds[0]); close_fd(pipefds[1]); close_fd(ep);
        break;
      case EXTRA(epoll_ctl, 2):
        open_pipe(); ep = open_epoll();
        REC(epoll_ctl, 90, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], BADPTR, 0, 0));
        close_fd(pipefds[0]); close_fd(pipefds[1]); close_fd(ep);
        break;

      case EXTRA(epoll_pwait, 1):
        open_pipe(); ep = open_epoll();
        if (SYS(pipe2, other_pipe, O_NONBLOCK, 0, 0, 0, 0) != 0) finish(114);
        add_event(ep, pipefds[0], UINT64_C(0x1111222233334444));
        add_event(ep, other_pipe[0], UINT64_C(0x5555666677778888));
        fill_events();
        REC(epoll_pwait, 31, SYS(epoll_pwait, ep, array, 4, 0, 0, 8));
        for (unsigned i = 0; i < 4; ++i) {
            REC(epoll_pwait, 32 + 2 * i, event_word(i, 0));
            REC(epoll_pwait, 33 + 2 * i, event_word(i, 1));
        }
        SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0);
        fill_events();
        REC(epoll_pwait, 20, SYS(epoll_pwait, ep, array, 4, 0, 0, 8));
        REC(epoll_pwait, 21, array[0].events);
        REC(epoll_pwait, 22, array[0].data);
        REC(epoll_pwait, 23, event_word(1, 0));
        REC(epoll_pwait, 50, event_word(1, 1));
        REC(epoll_pwait, 24, event_word(2, 0));
        REC(epoll_pwait, 51, event_word(2, 1));
        REC(epoll_pwait, 25, event_word(3, 0));
        REC(epoll_pwait, 52, event_word(3, 1));
        SYS(write, other_pipe[1], payload, sizeof(payload), 0, 0, 0);
        fill_events();
        REC(epoll_pwait, 26, SYS(epoll_pwait, ep, array, 4, 0, 0, 8));
        REC(epoll_pwait, 27, array[0].events == EPOLLIN && array[1].events == EPOLLIN);
        REC(epoll_pwait, 28, (array[0].data == UINT64_C(0x1111222233334444) &&
                             array[1].data == UINT64_C(0x5555666677778888)) ||
                            (array[1].data == UINT64_C(0x1111222233334444) &&
                             array[0].data == UINT64_C(0x5555666677778888)));
        REC(epoll_pwait, 29, event_word(2, 0));
        REC(epoll_pwait, 53, event_word(2, 1));
        REC(epoll_pwait, 30, event_word(3, 0));
        REC(epoll_pwait, 54, event_word(3, 1));
        close_fd(pipefds[0]); close_fd(pipefds[1]); close_fd(other_pipe[0]);
        close_fd(other_pipe[1]); close_fd(ep);
        break;

      case EXTRA(epoll_pwait, 2):
        ep = open_epoll();
        action.sa_handler = handler;
        if (SYS(rt_sigaction, SIGUSR1, &action, 0, 8, 0, 0) != 0) finish(120);
        blocked_mask = UINT64_C(1) << (SIGUSR1 - 1);
        if (SYS(rt_sigprocmask, SIG_BLOCK, &blocked_mask, 0, 8, 0, 0) != 0) finish(121);
        if (SYS(kill, SYS(getpid, 0, 0, 0, 0, 0, 0), SIGUSR1, 0, 0, 0, 0) != 0) finish(122);
        REC(epoll_pwait, 40, SYS(epoll_pwait, ep, array, 1, 0, &blocked_mask, 8));
        REC(epoll_pwait, 41, handled);
        SYS(rt_sigpending, &observed_mask, 8, 0, 0, 0, 0);
        REC(epoll_pwait, 42, !!(observed_mask & blocked_mask));
        REC(epoll_pwait, 43, SYS(epoll_pwait, ep, array, 1, 200, &empty_mask, 8));
        REC(epoll_pwait, 44, handled);
        SYS(rt_sigprocmask, SIG_BLOCK, 0, &observed_mask, 8, 0, 0);
        REC(epoll_pwait, 45, !!(observed_mask & blocked_mask));
        SYS(rt_sigpending, &observed_mask, 8, 0, 0, 0, 0);
        REC(epoll_pwait, 46, !!(observed_mask & blocked_mask));
        close_fd(ep);
        break;

      case EXTRA(epoll_pwait, 3):
        open_pipe(); ep = open_epoll();
        add_event(ep, pipefds[0], 1);
        SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0);
        REC(epoll_pwait, 90, SYS(epoll_pwait, ep, BADPTR, 1, 0, 0, 8));
        close_fd(pipefds[0]); close_fd(pipefds[1]); close_fd(ep);
        break;
      case EXTRA(epoll_pwait, 4):
        ep = open_epoll();
        REC(epoll_pwait, 91, SYS(epoll_pwait, ep, array, 1, 0, BADPTR, 8));
        close_fd(ep);
        break;
      case EXTRA(epoll_pwait, 5):
        ep = open_epoll();
        REC(epoll_pwait, 92, SYS(epoll_pwait, ep, array, 1, 0, &empty_mask, 1));
        close_fd(ep);
        break;

      case EXTRA(read, 1):
        fd = open_file();
        REC(read, 90, SYS(read, fd, BADPTR, 1, 0, 0, 0));
        close_fd(fd);
        break;
      case EXTRA(write, 1):
        open_pipe();
        REC(write, 90, SYS(write, pipefds[1], BADPTR, 1, 0, 0, 0));
        close_fd(pipefds[0]); close_fd(pipefds[1]);
        break;

      case __NR_exit_group:
        break;

      default:
        finish(116);
    }
    finish(EXIT_STATUS);
}
