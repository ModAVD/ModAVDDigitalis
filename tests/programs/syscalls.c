/* SPDX-License-Identifier: Apache-2.0 */
/* A freestanding Linux/AArch64 ELF; no libc startup or host-native implementation. */
#include <asm/unistd.h>
#include <asm/stat.h>
#include <linux/eventpoll.h>
#include <linux/fcntl.h>
#include <stdint.h>

#if !defined(__aarch64__)
#error Build this same guest binary on the AArch64 reference runner.
#endif

#define SYS(n, a, b, c, d, e, f) call(__NR_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define REC(n, i, v) record(__NR_##n, (i), (v))
#define MAGIC UINT64_C(0xbadc0ffee1eeab1e)
#define EXIT_STATUS 37

static long call(long nr, long a, long b, long c, long d, long e, long f) {
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    register long x8 __asm__("x8") = nr;
    __asm__ volatile ("svc #0" : "+r"(x0) :
                      "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory", "cc");
    return x0;
}

struct result {
    uint32_t syscall_nr, case_nr;
    int64_t value;
};
_Static_assert(sizeof(struct result) == 16, "binary result format");
/* Real initialized writable load segment, verified by the buffer canaries. */
static volatile uint64_t guard_seed = MAGIC;
static __attribute__((noreturn)) void finish(int status) {
    SYS(exit_group, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void record(unsigned nr, unsigned id, int64_t value) {
    /* Preserve preceding observations even if a later syscall traps. */
    struct result row = {nr, id, value};
    if (SYS(write, 1, &row, sizeof(row), 0, 0, 0) != (long)sizeof(row))
        finish(111);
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
    long flags = SYS(fcntl, fd, F_GETFL, 0, 0, 0, 0);
    return flags < 0 ? flags : (flags & (O_ACCMODE | O_NONBLOCK));
}

static void prepare_event(void) {
    registration.events = EPOLLIN;
    registration.data = UINT64_C(0x0123456789abcdef);
}

/* One independent syscall family per invocation. Setup calls are not claimed
 * as additional coverage. The orchestrator preserves the other families if a
 * single one fails, including on signals, a timeout or a bad process exit. */
void program_main(const char *arg) __attribute__((noreturn));
void program_main(const char *arg) {
    unsigned nr = 0, digits = 0;
    for (; *arg; ++arg) {
        if (*arg < '0' || *arg > '9' || ++digits > 3)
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
        st.before = st.after = guard_seed;
        REC(fstat, 1, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
        REC(fstat, 2, st.value.st_mode);
        REC(fstat, 3, st.value.st_size);
        REC(fstat, 4, st.value.st_nlink);
        REC(fstat, 5, st.value.st_ino != 0);
        REC(fstat, 6, st.before == MAGIC && st.after == MAGIC);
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
        REC(lseek, 1, SYS(lseek, fd, 3, 0, 0, 0, 0));
        REC(lseek, 2, SYS(lseek, fd, 0, 99, 0, 0, 0));
        close_fd(fd);
        break;

      case __NR_close:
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

      case __NR_exit_group:
        break;

      default:
        finish(116);
    }
    finish(EXIT_STATUS);
}
