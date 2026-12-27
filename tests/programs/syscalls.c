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
/* Give the guest a real file-backed RW PT_LOAD, and check its initialized value
 * through the buffer canaries. A BSS-only LOAD emitted by GNU ld is legitimate
 * on native Linux but is currently rejected before execution by the runner. */
static volatile uint64_t guard_seed = MAGIC;
static struct result results[96];
static unsigned count;

static __attribute__((noreturn)) void finish(int status) {
    long bytes = count * sizeof(results[0]);
    if (SYS(write, 1, results, bytes, 0, 0, 0) != bytes)
        status = 111;
    SYS(exit_group, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void record(unsigned nr, unsigned id, int64_t value) {
    if (count >= sizeof(results) / sizeof(results[0]))
        finish(112);
    results[count].syscall_nr = nr;
    results[count].case_nr = id;
    results[count++].value = value;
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
static unsigned char data[8];
static const unsigned char payload[8] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', '!'};
static int pipefds[2];

void _start(void) __attribute__((noreturn));
void _start(void) {
    const char *path = "fixture";
    const char *missing = "not-created";
    long fd = SYS(openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0, 0, 0);
    REC(openat, 1, fd >= 0 ? 1 : fd);
    REC(openat, 2, SYS(openat, AT_FDCWD, missing, O_RDONLY, 0, 0, 0));
    REC(openat, 3, SYS(openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0, 0, 0));
    if (fd < 0)
        finish(113);

    REC(fcntl, 1, SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0));
    long flags = SYS(fcntl, fd, F_GETFL, 0, 0, 0, 0);
    REC(fcntl, 2, flags < 0 ? flags : (flags & (O_ACCMODE | O_NONBLOCK)));
    REC(fcntl, 3, SYS(fcntl, fd, F_SETFL, O_NONBLOCK, 0, 0, 0));
    flags = SYS(fcntl, fd, F_GETFL, 0, 0, 0, 0);
    REC(fcntl, 4, flags < 0 ? flags : (flags & (O_ACCMODE | O_NONBLOCK)));
    REC(fcntl, 5, SYS(fcntl, -1, F_GETFD, 0, 0, 0, 0));

    st.before = st.after = guard_seed;
    REC(fstat, 1, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
    REC(fstat, 2, st.value.st_mode);
    REC(fstat, 3, st.value.st_size);
    REC(fstat, 4, st.value.st_nlink);
    REC(fstat, 5, st.value.st_ino != 0);
    REC(fstat, 6, st.before == MAGIC && st.after == MAGIC);

    pathst.before = pathst.after = guard_seed;
    REC(newfstatat, 1, SYS(newfstatat, AT_FDCWD, path, &pathst.value, 0, 0, 0));
    REC(newfstatat, 2, pathst.value.st_mode);
    REC(newfstatat, 3, pathst.value.st_size);
    REC(newfstatat, 4, pathst.value.st_dev == st.value.st_dev &&
        pathst.value.st_ino == st.value.st_ino && pathst.value.st_uid == st.value.st_uid &&
        pathst.value.st_gid == st.value.st_gid && pathst.value.st_nlink == st.value.st_nlink);
    REC(fstat, 7, SYS(fstat, -1, &st.value, 0, 0, 0, 0));
    REC(newfstatat, 5, SYS(newfstatat, AT_FDCWD, missing, &pathst.value, 0, 0, 0));
    REC(newfstatat, 6, pathst.before == MAGIC && pathst.after == MAGIC);

    REC(read, 1, SYS(read, fd, data, sizeof(data), 0, 0, 0));
    REC(read, 2, little_value(data, sizeof(data)));
    REC(read, 3, SYS(read, fd, data, 1, 0, 0, 0));
    REC(lseek, 1, SYS(lseek, fd, 3, 0, 0, 0, 0)); /* SEEK_SET */
    REC(read, 4, SYS(read, fd, data, 2, 0, 0, 0));
    REC(read, 5, little_value(data, 2));
    REC(lseek, 2, SYS(lseek, fd, 0, 99, 0, 0, 0));
    REC(read, 6, SYS(read, -1, data, 1, 0, 0, 0));
    REC(close, 1, SYS(close, fd, 0, 0, 0, 0, 0));
    REC(close, 2, SYS(close, fd, 0, 0, 0, 0, 0));

    REC(pipe2, 4, SYS(pipe2, pipefds, 1, 0, 0, 0, 0)); /* invalid flag */
    long pipe_rc = SYS(pipe2, pipefds, O_CLOEXEC | O_NONBLOCK, 0, 0, 0, 0);
    REC(pipe2, 1, pipe_rc);
    if (pipe_rc < 0)
        finish(114);
    REC(pipe2, 2, pipefds[0] != pipefds[1]);
    REC(pipe2, 3, pipefds[0] >= 0 && pipefds[1] >= 0);
    REC(fcntl, 6, SYS(fcntl, pipefds[0], F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 7, SYS(fcntl, pipefds[1], F_GETFD, 0, 0, 0, 0));
    flags = SYS(fcntl, pipefds[0], F_GETFL, 0, 0, 0, 0);
    REC(fcntl, 8, flags < 0 ? flags : (flags & (O_ACCMODE | O_NONBLOCK)));
    flags = SYS(fcntl, pipefds[1], F_GETFL, 0, 0, 0, 0);
    REC(fcntl, 9, flags < 0 ? flags : (flags & (O_ACCMODE | O_NONBLOCK)));
    REC(read, 7, SYS(read, pipefds[0], data, 1, 0, 0, 0));

    long ep = SYS(epoll_create1, EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
    REC(epoll_create1, 1, ep >= 0 ? 1 : ep);
    REC(epoll_create1, 2, SYS(epoll_create1, 1, 0, 0, 0, 0, 0));
    if (ep < 0)
        finish(115);
    REC(fcntl, 10, SYS(fcntl, ep, F_GETFD, 0, 0, 0, 0));
    registration.events = EPOLLIN;
    registration.data = UINT64_C(0x0123456789abcdef);
    REC(epoll_ctl, 1, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], &registration, 0, 0));
    REC(epoll_ctl, 2, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[0], &registration, 0, 0));
    received.before = received.after = guard_seed;
    REC(epoll_pwait, 1, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
    REC(write, 1, SYS(write, pipefds[1], payload, sizeof(payload), 0, 0, 0));
    REC(write, 2, SYS(write, -1, payload, 1, 0, 0, 0));
    REC(epoll_pwait, 2, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
    REC(epoll_pwait, 3, received.value.events);
    REC(epoll_pwait, 4, received.value.data);
    REC(epoll_pwait, 5, received.before == MAGIC && received.after == MAGIC);
    REC(epoll_pwait, 6, SYS(epoll_pwait, ep, &received.value, 0, 0, 0, 8));
    REC(epoll_ctl, 3, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], 0, 0, 0));
    REC(epoll_ctl, 4, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], 0, 0, 0));
    REC(epoll_pwait, 7, SYS(epoll_pwait, ep, &received.value, 1, 0, 0, 8));
    REC(read, 8, SYS(read, pipefds[0], data, sizeof(data), 0, 0, 0));
    REC(read, 9, little_value(data, sizeof(data)));
    REC(close, 3, SYS(close, pipefds[0], 0, 0, 0, 0, 0));
    REC(close, 4, SYS(close, pipefds[1], 0, 0, 0, 0, 0));
    REC(close, 5, SYS(close, ep, 0, 0, 0, 0, 0));

    finish(EXIT_STATUS);
}
