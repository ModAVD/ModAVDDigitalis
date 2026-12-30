/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary descriptor calls: reading and writing, pipes, waiting
 * for readiness, notifications, limits and fcntl commands. */

/* The next descriptor number is the lowest free one, so a soft limit of exactly
 * that number leaves none. */
struct last_limit { uint64_t soft, hard; };
static struct last_limit last_nofile;
static void last_no_free_descriptor(void) {
    long next = SYS(dup, 1, 0, 0, 0, 0, 0);
    if (next < 0) finish(206);
    close_fd(next);
    last_done(SYS(getrlimit, 7, &last_nofile, 0, 0, 0, 0));
    const struct last_limit full = {(uint64_t)next, last_nofile.hard};
    last_done(SYS(setrlimit, 7, &full, 0, 0, 0, 0));
}
static void last_free_descriptors(void) {
    last_done(SYS(setrlimit, 7, &last_nofile, 0, 0, 0, 0));
}

static void last_positioned_io(void) {
    unsigned char a[4] = {0}, b[16] = {0};
    long fd = get_rw_file();
    REC(pread64, 900, SYS(pread64, fd, b, 8, 5, 0, 0));
    REC(pread64, 901, little_value(b, 3));
    REC(pread64, 902, SYS(pread64, fd, b, 8, 100, 0, 0));
    struct last_iovec two[2] = {{a, 1}, {b, 8}};
    REC(preadv, 900, SYS(preadv, fd, two, 2, 4, 0, 0));
    REC(preadv, 901, a[0] + 256 * little_value(b, 3));
    last_done(SYS(lseek, fd, 2, 0, 0, 0, 0) != 2);
    REC(preadv2, 900, SYS(preadv2, fd, two, 2, -1, 0, 0));
    REC(preadv2, 901, a[0]);
    REC(preadv2, 902, SYS(lseek, fd, 0, 1, 0, 0, 0));
    last_done(SYS(lseek, fd, 3, 0, 0, 0, 0) != 3);
    struct last_iovec three[3] = {{a, 1}, {a + 1, 3}, {b, 16}};
    REC(readv, 900, SYS(readv, fd, three, 3, 0, 0, 0));
    REC(readv, 901, little_value(a, 4) + ((uint64_t)b[0] << 32));
    REC(pwrite64, 900, SYS(pwrite64, fd, "WXYZ", 4, 6, 0, 0));
    REC(pwrite64, 901, last_file_word(fd, 4));
    struct last_iovec out[2] = {{(void *)"1", 1}, {(void *)"23456", 5}};
    REC(pwritev, 900, SYS(pwritev, fd, out, 2, 9, 0, 0));
    REC(pwritev, 901, last_file_word(fd, 8));
    out[1].length = 2;
    REC(pwritev2, 900, SYS(pwritev2, fd, out, 2, 0, 0, d13_negative ? 0 : 0x10));
    REC(pwritev2, 901, last_stat_of(AT_FDCWD, "fixture", 0)->st_size);
    REC(pwritev2, 902, last_file_word(fd, 0) & 255);
    REC(lseek, 900, SYS(lseek, fd, 1000, 0, 0, 0, 0));
    REC(lseek, 901, SYS(lseek, fd, INT64_MAX, 1, 0, 0, 0));
    REC(lseek, 902, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(ftruncate, 900, SYS(ftruncate, fd, 3, 0, 0, 0, 0));
    REC(ftruncate, 901, SYS(ftruncate, fd, 6, 0, 0, 0, 0));
    REC(ftruncate, 902, last_file_word(fd, 0));
    REC(ftruncate, 903, last_stat_of(AT_FDCWD, "fixture", 0)->st_size);
    REC(truncate, 900, SYS(truncate, "fixture", 5000, 0, 0, 0, 0));
    REC(truncate, 901, last_file_word(fd, 4) | last_file_word(fd, 4992));
    REC(truncate, 902, last_stat_of(AT_FDCWD, "fixture", 0)->st_size);
    close_fd(fd);
}

static unsigned char last_page[2 * 65536] __attribute__((aligned(65536)));

static void last_file_ranges(void) {
    const unsigned long page = b4_pagesize();
    long fd = last_new_file("three-pages", 0600);
    for (unsigned long i = 0; i < page; ++i) ((volatile unsigned char *)last_page)[i] = 90;
    for (unsigned i = 0; i < 3; ++i)
        if (SYS(write, fd, last_page, page, 0, 0, 0) != (long)page) finish(207);
    REC(fallocate, 900, SYS(fallocate, fd, 3, d13_negative ? 0 : page, page, 0, 0));
    REC(fallocate, 901, last_file_word(fd, page - 8) >> 56);
    REC(fallocate, 902, last_file_word(fd, page) & 255);
    REC(fallocate, 903, last_file_word(fd, 2 * page - 8) >> 56);
    REC(fallocate, 904, last_file_word(fd, 2 * page) & 255);
    REC(fallocate, 905, last_stat_of(AT_FDCWD, "three-pages", 0)->st_size == (long)(3 * page));
    REC(fallocate, 906, SYS(fallocate, fd, 0, 0, 0, 0, 0));
    REC(fadvise64, 900, SYS(fadvise64, fd, 0, 0, 99, 0, 0));
    REC(fadvise64, 901, SYS(fadvise64, fd, 0, -1, 0, 0, 0));
    REC(fadvise64, 902, SYS(fadvise64, fd, -4096, 0, 0, 0, 0));
    REC(readahead, 900, SYS(readahead, fd, 0, page, 0, 0, 0));
    REC(readahead, 901, SYS(readahead, -1, 0, page, 0, 0, 0));
    open_pipe();
    REC(readahead, 902, SYS(readahead, pipefds[0], 0, page, 0, 0, 0));
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
    REC(sync_file_range, 900, SYS(sync_file_range, fd, 0, 2 * page, 7, 0, 0));
    REC(sync_file_range, 901, SYS(sync_file_range, fd, 0, page, 8, 0, 0));
    long sub = last_dir("subdir");
    REC(fsync, 900, SYS(fsync, sub, 0, 0, 0, 0, 0));
    close_fd(sub);
    close_fd(fd);
    fd = open_file();
    REC(fdatasync, 900, SYS(fdatasync, fd, 0, 0, 0, 0, 0));
    REC(fdatasync, 901, SYS(fdatasync, -1, 0, 0, 0, 0, 0));
    close_fd(fd);
}

static void last_whole_sync(void) {
    /* The harness has just written everything out itself. */
    long memory = SYS(openat, AT_FDCWD, "/dev/shm", O_RDONLY | O_DIRECTORY, 0, 0, 0);
    if (memory < 0) finish(208);
    REC(syncfs, 900, SYS(syncfs, d13_negative ? -1 : memory, 0, 0, 0, 0, 0));
    REC(syncfs, 901, SYS(syncfs, -1, 0, 0, 0, 0, 0));
    REC(sync, 900, SYS(sync, 0, 0, 0, 0, 0, 0));
    close_fd(memory);
}

static void last_device_errors(void) {
    unsigned char bytes[8];
    long fd = SYS(openat, AT_FDCWD, d13_negative ? "/dev/null" : "/dev/full", O_WRONLY, 0, 0, 0);
    REC(write, 900, SYS(write, fd, "x", 1, 0, 0, 0));
    close_fd(fd);
    /* The own memory as a file: nothing is mapped at this address. */
    fd = SYS(openat, AT_FDCWD, "/proc/self/mem", O_RDONLY, 0, 0, 0);
    if (SYS(lseek, fd, 16, 0, 0, 0, 0) != 16) finish(209);
    REC(read, 900, SYS(read, fd, bytes, sizeof(bytes), 0, 0, 0));
    close_fd(fd);
    fd = SYS(openat, AT_FDCWD, "direct", O_RDWR | O_DIRECT, 0, 0, 0);
    if (fd < 0) finish(210);
    REC(read, 901, SYS(pread64, fd, last_page, 4096, 4096, 0, 0));
    REC(read, 902, last_page[0]);
    REC(read, 903, SYS(pread64, fd, last_page, 4096, 1, 0, 0));
    REC(read, 904, SYS(pread64, fd, last_page, 100, 0, 0, 0));
    REC(write, 901, SYS(pwrite64, fd, last_page, 4096, 0, 0, 0));
    REC(write, 902, SYS(pwrite64, fd, last_page, 4096, 1, 0, 0));
    REC(write, 903, SYS(pwrite64, fd, last_page, 100, 0, 0, 0));
    close_fd(fd);
}

static void last_close_forms(void) {
    unsigned char byte = 0;
    long sub = last_dir("subdir");
    REC(close, 900, SYS(close, sub, 0, 0, 0, 0, 0));
    REC(close, 901, SYS(fcntl, sub, F_GETFD, 0, 0, 0, 0));
    int pair[2] = {-1, -1};
    last_done(SYS(socketpair, 1, 1, 0, pair, 0, 0));
    if (d13_negative) (void)SYS(sendto, pair[0], "x", 1, 0, 0, 0);
    REC(close, 902, SYS(close, pair[0], 0, 0, 0, 0, 0));
    REC(close, 903, SYS(recvfrom, pair[1], &byte, 1, 0, 0, 0) == 0);
    REC(close, 904, SYS(sendto, pair[1], "x", 1, 0x4000, 0, 0));
    close_fd(pair[1]);
    /* Closed while a mapping still uses the file. */
    const unsigned long page = b4_pagesize();
    long fd = open_file();
    const unsigned char *p = b4_mapping(SYS(mmap, 0, page, PROT_READ, MAP_PRIVATE, fd, 0));
    REC(close, 905, SYS(close, fd, 0, 0, 0, 0, 0));
    REC(close, 906, little_value(p, 8));
    last_done(SYS(munmap, p, page, 0, 0, 0, 0));
    /* Each process has a descriptor of its own after fork. */
    fd = open_file();
    int status = -1;
    long child = SYS(clone, SIGCHLD, 0, 0, 0, 0, 0);
    if (child == 0) finish(SYS(close, fd, 0, 0, 0, 0, 0) == 0 && SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0) == -9 ? 71 : 72);
    if (child < 0 || SYS(wait4, child, &status, 0, 0, 0, 0) != child) finish(211);
    REC(close, 907, status);
    REC(close, 908, SYS(read, fd, &byte, 1, 0, 0, 0));
    REC(close, 909, SYS(close, fd, 0, 0, 0, 0, 0));
}

static void last_descriptor_limits(void) {
    long fd = open_file();
    REC(dup3, 900, SYS(dup3, fd, fd, 0, 0, 0, 0));
    REC(dup3, 901, SYS(dup3, fd, 60, O_NONBLOCK, 0, 0, 0));
    REC(close_range, 900, SYS(dup3, fd, 60, 0, 0, 0, 0));
    last_done(SYS(dup3, fd, 62, 0, 0, 0, 0) != 62);
    REC(close_range, 901, SYS(close_range, 60, 61, 4, 0, 0, 0));
    REC(close_range, 902, SYS(fcntl, 60, F_GETFD, 0, 0, 0, 0));
    REC(close_range, 903, SYS(fcntl, 62, F_GETFD, 0, 0, 0, 0));
    REC(close_range, 904, SYS(close_range, 61, 60, 0, 0, 0, 0));
    const long free_one = SYS(dup, fd, 0, 0, 0, 0, 0);
    REC(dup, 900, free_one > fd ? 1 : free_one);
    close_fd(free_one);
    if (!d13_negative) last_no_free_descriptor();
    REC(dup, 901, last_opened(SYS(dup, fd, 0, 0, 0, 0, 0)));
    REC(epoll_create1, 900, last_opened(SYS(epoll_create1, 0, 0, 0, 0, 0, 0)));
    /* There is none left for the own list of mappings either. */
    REC(openat, 900, last_opened(SYS(openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0, 0, 0)));
    if (!d13_negative) last_free_descriptors();
    long ep = SYS(epoll_create1, 0, 0, 0, 0, 0, 0);
    REC(epoll_create1, 901, ep >= 0 ? 1 : ep);
    REC(epoll_create1, 902, SYS(fcntl, ep, F_GETFD, 0, 0, 0, 0));
    close_fd(ep);
    close_fd(fd);
}

static void last_memory_files(void) {
    long fd = SYS(memfd_create, "", d13_negative ? 0 : 1, 0, 0, 0, 0);
    REC(memfd_create, 900, fd >= 0 ? 1 : fd);
    REC(memfd_create, 901, SYS(write, fd, "memory", 6, 0, 0, 0));
    REC(memfd_create, 902, last_file_word(fd, 0));
    REC(memfd_create, 903, SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0));
    REC(memfd_create, 904, SYS(memfd_create, "", 0x8000, 0, 0, 0, 0));
    /* Without offsets the files' own positions are used and moved. */
    long source = open_file(), copy = last_new_file("copied", 0600);
    last_done(SYS(lseek, source, 2, 0, 0, 0, 0) != 2);
    REC(copy_file_range, 900, SYS(copy_file_range, source, 0, copy, 0, 4, 0));
    REC(copy_file_range, 901, SYS(lseek, source, 0, 1, 0, 0, 0));
    REC(copy_file_range, 902, SYS(lseek, copy, 0, 1, 0, 0, 0));
    REC(copy_file_range, 903, last_file_word(copy, 0));
    close_fd(copy);
    /* Two open file descriptions of one file do not share a lock. */
    long other = open_file();
    REC(flock, 900, SYS(flock, source, 2 | 4, 0, 0, 0, 0));
    REC(flock, 901, SYS(flock, other, 1 | 4, 0, 0, 0, 0));
    REC(flock, 902, SYS(flock, source, 8, 0, 0, 0, 0));
    REC(flock, 903, SYS(flock, other, 1 | 4, 0, 0, 0, 0));
    close_fd(other);
    close_fd(source);
    close_fd(fd);
}

static struct epoll_event last_event;
static long last_epoll(long ep, long op, long fd, unsigned events, uint64_t value) {
    last_event.events = events;
    last_event.data = value;
    return SYS(epoll_ctl, ep, op, fd, &last_event, 0, 0);
}

static void last_epoll_control(void) {
    long ep = open_epoll();
    open_pipe();
    REC(epoll_ctl, 900, last_epoll(ep, EPOLL_CTL_ADD, pipefds[0], EPOLLIN | EPOLLWAKEUP, 41));
    REC(epoll_ctl, 901, last_epoll(ep, EPOLL_CTL_ADD, ep, EPOLLIN, 1));
    REC(epoll_ctl, 902, last_epoll(ep, d13_negative ? EPOLL_CTL_ADD : 99, pipefds[0], EPOLLIN, 1));
    REC(epoll_ctl, 903, SYS(epoll_ctl, ep, EPOLL_CTL_ADD, pipefds[1], 0, 0, 0));
    REC(epoll_ctl, 904, SYS(epoll_ctl, ep, EPOLL_CTL_MOD, pipefds[0], 0, 0, 0));
    if (SYS(write, pipefds[1], "w", 1, 0, 0, 0) != 1) finish(212);
    struct epoll_event got = {0, 0};
    REC(epoll_pwait, 900, SYS(epoll_pwait, ep, &got, 1, 0, 0, 8));
    REC(epoll_pwait, 901, got.events);
    REC(epoll_pwait, 902, got.data);
    REC(epoll_ctl, 905, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], BADPTR, 0, 0));
    REC(epoll_ctl, 906, SYS(epoll_ctl, ep, EPOLL_CTL_DEL, pipefds[0], BADPTR, 0, 0));
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
    close_fd(ep);
}

static int last_events_untouched(void) {
    const volatile unsigned char *p = (const volatile unsigned char *)array;
    unsigned changed = 0;
    for (unsigned i = 0; i < sizeof(array); ++i) changed += p[i] != (unsigned char)(0x40 + i);
    return changed == 0;
}

static void last_epoll_output(void) {
    long ep = open_epoll();
    open_pipe();
    last_done(last_epoll(ep, EPOLL_CTL_ADD, pipefds[0], EPOLLIN, 43));
    fill_events();
    if (d13_negative && SYS(write, pipefds[1], "w", 1, 0, 0, 0) != 1) finish(212);
    REC(epoll_pwait, 902, SYS(epoll_pwait, ep, array, 1, 0, 0, 8));
    REC(epoll_pwait, 903, last_events_untouched());
    fill_events();
    REC(epoll_pwait, 904, SYS(epoll_pwait, ep, array, -1, 0, 0, 8));
    REC(epoll_pwait, 905, SYS(epoll_pwait, pipefds[0], array, 4, 0, 0, 8));
    REC(epoll_pwait, 906, SYS(epoll_pwait, 9999, array, 4, 0, 0, 8));
    REC(epoll_pwait, 907, last_events_untouched());
    REC(epoll_pwait, 908, SYS(epoll_pwait, ep, array, INT32_MAX, 0, 0, 8));
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
    close_fd(ep);
}

static void last_epoll_null_idle(void) {
    long ep = open_epoll();
    open_pipe();
    last_done(last_epoll(ep, EPOLL_CTL_ADD, pipefds[0], EPOLLIN, 1));
    if (d13_negative && SYS(write, pipefds[1], "w", 1, 0, 0, 0) != 1) finish(212);
    REC(epoll_pwait, 900, SYS(epoll_pwait, ep, 0, 1, 0, 0, 8));
}

static void last_epoll_null_ready(void) {
    long ep = open_epoll();
    open_pipe();
    last_done(last_epoll(ep, EPOLL_CTL_ADD, pipefds[0], EPOLLIN, 1));
    if (SYS(write, pipefds[1], "w", 1, 0, 0, 0) != 1) finish(212);
    REC(epoll_pwait, 900, SYS(epoll_pwait, ep, d13_negative ? array : 0, 1, 0, 0, 8));
}

struct last_pollfd { int fd; short events, revents; };

static void last_readiness(void) {
    int second[2];
    open_pipe();
    last_done(SYS(pipe2, second, O_CLOEXEC, 0, 0, 0, 0));
    if (SYS(write, pipefds[1], "1", 1, 0, 0, 0) != 1 ||
        (!d13_negative && SYS(write, second[1], "2", 1, 0, 0, 0) != 1)) finish(212);
    struct last_pollfd both[3] = {{pipefds[0], 1, 0}, {-1, 1, 99}, {second[0], 1, 0}};
    const struct __kernel_timespec none = {0, 0};
    REC(ppoll, 900, SYS(ppoll, both, 3, &none, 0, 8, 0));
    REC(ppoll, 901, both[0].revents + 16 * both[1].revents + 256 * both[2].revents);
    /* Reading and writing sets with different contents, and a signal mask that is
     * only valid during the call. */
    static unsigned long reads[16], writes[16];
    reads[pipefds[0] / 64] |= 1UL << (pipefds[0] % 64);
    reads[second[0] / 64] |= 1UL << (second[0] % 64);
    writes[second[1] / 64] |= 1UL << (second[1] % 64);
    clear_mask();
    const uint64_t during = B3_USR2;
    const struct { const uint64_t *mask; unsigned long size; } mask = {&during, 8};
    REC(pselect6, 900, SYS(pselect6, 1024, reads, writes, 0, &none, &mask));
    REC(pselect6, 901, (reads[second[0] / 64] >> (second[0] % 64)) & 1);
    REC(pselect6, 902, (writes[second[1] / 64] >> (second[1] % 64)) & 1);
    REC(pselect6, 903, current_mask());
    REC(pselect6, 904, SYS(pselect6, -1, reads, 0, 0, &none, 0));
    /* Nothing to read any more: both sets come back empty. */
    unsigned char byte;
    last_done(SYS(read, pipefds[0], &byte, 1, 0, 0, 0) != 1);
    if (!d13_negative) last_done(SYS(read, second[0], &byte, 1, 0, 0, 0) != 1);
    REC(pselect6, 905, SYS(pselect6, 1024, reads, 0, 0, &none, &mask));
    REC(pselect6, 906, reads[0] | reads[1]);
}

static void last_counters_and_notices(void) {
    uint64_t value = 5;
    long fd = SYS(eventfd2, 0, O_NONBLOCK | (d13_negative ? 0 : 1), 0, 0, 0, 0);
    REC(eventfd2, 900, fd >= 0 ? 1 : fd);
    REC(eventfd2, 901, SYS(write, fd, &value, 8, 0, 0, 0));
    last_done(SYS(read, fd, &value, 8, 0, 0, 0) != 8);
    REC(eventfd2, 902, value);
    REC(eventfd2, 903, SYS(eventfd2, 0, 0x2000, 0, 0, 0, 0));
    close_fd(fd);
    open_pipe();
    int waiting = -1;
    REC(ioctl, 900, SYS(ioctl, pipefds[0], 0x541b, &waiting, 0, 0, 0));
    REC(ioctl, 901, waiting);
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);

    struct { int wd; uint32_t mask, cookie, len; char name[16]; } notice;
    _Static_assert(sizeof(notice) == 32, "inotify event with a name of up to 15 bytes");
    long blocking = SYS(inotify_init1, 0, 0, 0, 0, 0, 0);
    REC(inotify_init1, 900, SYS(fcntl, blocking, F_GETFD, 0, 0, 0, 0));
    REC(inotify_init1, 901, flags_of(blocking) & O_NONBLOCK);
    const long watch = SYS(inotify_add_watch, blocking, "subdir", 0x100, 0, 0, 0);
    REC(inotify_add_watch, 900, watch > 0 ? 1 : watch);
    last_done(SYS(mkdirat, AT_FDCWD, "subdir/made", 0700, 0, 0, 0));
    REC(inotify_add_watch, 901, SYS(read, blocking, &notice, sizeof(notice), 0, 0, 0));
    REC(inotify_add_watch, 902, notice.mask);
    REC(inotify_add_watch, 903, notice.wd == watch && same_string(notice.name, "made"));
    /* Removing one watch leaves the other one. */
    const long file = SYS(inotify_add_watch, blocking, "fixture", 0x20, 0, 0, 0);
    last_done(file <= 0 || file == watch);
    REC(inotify_rm_watch, 900, SYS(inotify_rm_watch, blocking, watch, 0, 0, 0, 0));
    REC(inotify_rm_watch, 901, SYS(read, blocking, &notice, sizeof(notice), 0, 0, 0));
    REC(inotify_rm_watch, 902, notice.wd == watch && notice.mask == 0x8000);
    close_fd(open_file());
    REC(inotify_rm_watch, 903, SYS(read, blocking, &notice, sizeof(notice), 0, 0, 0));
    REC(inotify_rm_watch, 904, notice.wd == file && notice.mask == 0x20);
    REC(inotify_rm_watch, 905, SYS(inotify_rm_watch, blocking, watch, 0, 0, 0, 0));
    close_fd(blocking);
}

static void last_pipe_forms(void) {
    unsigned char bytes[8] = {0};
    const long before = SYS(dup, 1, 0, 0, 0, 0, 0);
    close_fd(before);
    REC(pipe2, 900, SYS(pipe2, BADPTR, 0, 0, 0, 0, 0));
    const long after = SYS(dup, 1, 0, 0, 0, 0, 0);
    REC(pipe2, 901, after == before);
    close_fd(after);
    int packets[2];
    last_done(SYS(pipe2, packets, O_NONBLOCK | (d13_negative ? 0 : O_DIRECT), 0, 0, 0, 0));
    REC(pipe2, 902, flags_of(packets[1]) & O_DIRECT);
    if (SYS(write, packets[1], "abc", 3, 0, 0, 0) != 3 || SYS(write, packets[1], "de", 2, 0, 0, 0) != 2) finish(212);
    REC(pipe2, 903, SYS(read, packets[0], bytes, 8, 0, 0, 0));
    REC(pipe2, 904, SYS(read, packets[0], bytes, 1, 0, 0, 0));
    REC(pipe2, 905, bytes[0]);
    REC(pipe2, 906, SYS(read, packets[0], bytes, 8, 0, 0, 0));
    close_fd(packets[0]);
    close_fd(packets[1]);
    open_pipe();
    const unsigned long page = b4_pagesize();
    /* One page of room: the write ends in the middle of its second part. */
    REC(writev, 900, SYS(fcntl, pipefds[1], F_SETPIPE_SZ, page, 0, 0, 0) == (long)page);
    volatile unsigned char *data = last_page;
    for (unsigned long i = 0; i < 2 * page; ++i) data[i] = (unsigned char)(i * 7);
    struct last_iovec parts[2] = {{last_page, page - 100}, {last_page + page, 300}};
    REC(writev, 901, SYS(writev, pipefds[1], parts, 2, 0, 0, 0) == (long)page);
    REC(writev, 902, SYS(writev, pipefds[1], parts, 2, 0, 0, 0));
    static unsigned char back[65536];
    REC(writev, 903, SYS(read, pipefds[0], back, page, 0, 0, 0) == (long)page);
    unsigned wrong = 0;
    for (unsigned long i = 0; i < page; ++i)
        wrong += back[i] != (unsigned char)((i < page - 100 ? i : i + 100) * 7);
    REC(writev, 904, wrong);
    REC(fcntl, 900, SYS(fcntl, pipefds[1], F_SETPIPE_SZ, UINT32_C(0x80000001), 0, 0, 0));
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
}

static void last_moving_data(void) {
    unsigned char bytes[8] = {0};
    int copy[2];
    long fd = open_file();
    open_pipe();
    last_done(SYS(pipe2, copy, O_NONBLOCK, 0, 0, 0, 0));
    int64_t offset = d13_negative ? 0 : 2;
    REC(splice, 900, SYS(splice, fd, &offset, pipefds[1], 0, 2, 0));
    REC(tee, 900, SYS(tee, pipefds[0], copy[1], 8, 0, 0, 0));
    last_done(SYS(read, pipefds[0], bytes, 8, 0, 0, 0) != 2);
    REC(splice, 901, little_value(bytes, 2));
    REC(splice, 902, offset);
    REC(splice, 903, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(tee, 901, SYS(read, copy[0], bytes + 4, 4, 0, 0, 0));
    REC(tee, 902, bytes[4] == bytes[0] && bytes[5] == bytes[1]);
    REC(tee, 903, SYS(tee, pipefds[0], copy[1], 8, 2, 0, 0));
    struct last_iovec parts[2] = {{(void *)"mn", 2}, {(void *)"opq", 3}};
    REC(vmsplice, 900, SYS(vmsplice, pipefds[1], parts, 2, 0, 0, 0));
    last_done(SYS(read, pipefds[0], bytes, 8, 0, 0, 0) != 5);
    REC(vmsplice, 901, little_value(bytes, 5));
    REC(vmsplice, 902, SYS(vmsplice, fd, parts, 1, 0, 0, 0));
    offset = 3;
    REC(sendfile, 900, SYS(sendfile, pipefds[1], fd, &offset, 4, 0, 0));
    REC(sendfile, 901, offset);
    REC(sendfile, 902, SYS(lseek, fd, 0, 1, 0, 0, 0));
    last_done(SYS(read, pipefds[0], bytes, 4, 0, 0, 0) != 4);
    REC(sendfile, 903, little_value(bytes, 4));
    close_fd(copy[0]);
    close_fd(copy[1]);
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
    close_fd(fd);
}

static void last_fcntl_leases(void) {
    enum { set_lease = 1024, get_lease = 1025, notify = 1026 };
    long fd = open_file();
    REC(fcntl, 900, SYS(fcntl, fd, get_lease, 0, 0, 0, 0));
    REC(fcntl, 901, SYS(fcntl, fd, set_lease, 7, 0, 0, 0));
    REC(fcntl, 902, SYS(fcntl, fd, set_lease, d13_negative ? 5 : 0, 0, 0, 0));
    REC(fcntl, 903, SYS(fcntl, fd, get_lease, 0, 0, 0, 0));
    REC(fcntl, 904, SYS(fcntl, fd, set_lease, 2, 0, 0, 0));
    REC(fcntl, 905, SYS(fcntl, fd, notify, 1, 0, 0, 0));
    close_fd(fd);
    /* One notice when something is created in the directory. */
    clear_mask();
    install_b3_action(SIGIO, (uintptr_t)d13_saw_signal, SA_SIGINFO, 0);
    long sub = last_dir("subdir");
    REC(fcntl, 906, SYS(fcntl, sub, notify, 4, 0, 0, 0));
    close_fd(last_new_file("subdir/noticed", 0600));
    REC(fcntl, 907, d13_sigseen);
    REC(fcntl, 908, d13_sigcount);
    close_fd(sub);
}

static void last_fcntl_queries(void) {
    /* Newer commands, by number: older headers do not name them all. */
    enum { same_description = 1027, was_created = 1028, cancel_lock = 1029, get_hint = 1035,
           set_hint = 1036, get_file_hint = 1037, set_file_hint = 1038, no_such_command = 9999 };
    uint64_t hint = 77;
    long fd = get_rw_file(), twin = SYS(dup, fd, 0, 0, 0, 0, 0), other = open_file();
    REC(fcntl, 900, SYS(fcntl, fd, same_description, d13_negative ? other : twin, 0, 0, 0));
    REC(fcntl, 901, SYS(fcntl, fd, same_description, other, 0, 0, 0));
    REC(fcntl, 902, SYS(fcntl, fd, was_created, 0, 0, 0, 0));
    long made = last_new_file("created", 0600);
    REC(fcntl, 903, SYS(fcntl, made, was_created, 0, 0, 0, 0));
    REC(fcntl, 904, SYS(fcntl, fd, get_hint, &hint, 0, 0, 0));
    REC(fcntl, 905, hint);
    hint = 2;
    REC(fcntl, 906, SYS(fcntl, fd, set_hint, &hint, 0, 0, 0));
    hint = 77;
    (void)SYS(fcntl, fd, get_hint, &hint, 0, 0, 0);
    REC(fcntl, 907, hint);
    /* Commands that current kernels refuse. */
    REC(fcntl, 908, SYS(fcntl, fd, get_file_hint, &hint, 0, 0, 0));
    REC(fcntl, 909, SYS(fcntl, fd, set_file_hint, &hint, 0, 0, 0));
    REC(fcntl, 910, SYS(fcntl, fd, cancel_lock, 0, 0, 0, 0));
    REC(fcntl, 911, SYS(fcntl, fd, no_such_command, 0, 0, 0, 0));
    close_fd(made);
    close_fd(other);
    close_fd(twin);
    close_fd(fd);
}
