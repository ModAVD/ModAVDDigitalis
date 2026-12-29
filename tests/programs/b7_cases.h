/* SPDX-License-Identifier: Apache-2.0 */
/* Batch 6 remainder: ordinary, disposable process-owned functional probes. */
#define B7_WARM_CALLS 65536
#define B7_LARGE_OFFSET (INT64_C(0x100000000) + 4096)
static void b7_worker(unsigned index);

static void b7_code_gate(uintptr_t address) {
    long fd = SYS(openat, AT_FDCWD, "b7-code-ready.tmp", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    uint64_t marker[2] = {address, 8};
    if (fd < 0 || SYS(write, fd, marker, sizeof(marker), 0, 0, 0) != (long)sizeof(marker))
        finish(160);
    close_fd(fd);
    if (SYS(renameat, AT_FDCWD, "b7-code-ready.tmp", AT_FDCWD, "b7-code-ready", 0, 0) != 0)
        finish(160);
    const struct __kernel_timespec pause = {0, 1000000};
    for (unsigned i = 0; i < 90000; ++i) {
        fd = SYS(openat, AT_FDCWD, "b7-code-go", O_RDONLY, 0, 0, 0);
        if (fd >= 0) {
            unsigned char reply = 0;
            long got = SYS(read, fd, &reply, 1, 0, 0, 0);
            close_fd(fd);
            REC(mprotect, 408, reply);
            if (got != 1 || reply != 'K') finish(160);
            return;
        }
        if (fd != -2) finish(160);
        (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
    }
    finish(160);
}

static void check_b7_code_rewrite(void) {
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(page, PROT_READ | PROT_WRITE));
    REC(mmap, 400, (uintptr_t)p & (page - 1));
    REC(mprotect, 400, (uintptr_t)p);
    b4_make_return(p, 17);
    long rc = SYS(mprotect, p, page, PROT_READ | PROT_EXEC, 0, 0, 0);
    REC(mprotect, 401, rc);
    if (rc) finish(160);
    b4_return_fn f = (b4_return_fn)(uintptr_t)p;
    uint64_t sum = 0, wrong = 0;
    unsigned calls = 0;
    for (; calls < B7_WARM_CALLS; ++calls) {
        unsigned value = f();
        sum += value;
        wrong += value != 17;
    }
    REC(mprotect, 402, calls);
    REC(mprotect, 403, sum);
    REC(mprotect, 404, wrong);
    /* Stand still after executing the ordinary return function; hosted CI
     * proves the actual installed span before releasing the rewrite. */
    b7_code_gate((uintptr_t)p);
    rc = SYS(mprotect, p, page, PROT_READ | PROT_WRITE, 0, 0, 0);
    REC(mprotect, 405, rc);
    if (rc) finish(160);
    b4_make_return(p, 29);
    rc = SYS(mprotect, p, page, PROT_READ | PROT_EXEC, 0, 0, 0);
    REC(mprotect, 406, rc);
    if (rc) finish(160);
    REC(mprotect, 407, f());
    sum = wrong = 0;
    for (unsigned i = 0; i < 128; ++i) {
        unsigned value = f();
        sum += value;
        wrong += value != 29;
    }
    REC(mprotect, 409, sum);
    REC(mprotect, 410, wrong);
    REC(munmap, 400, SYS(munmap, p, page, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}

/* Same owned raw-thread harness as the existing queue tests, for standard
 * correctly paired waits and signals only. Each named case is isolated. */
static volatile unsigned b7_handled, b7_signal_value, b7_churn_round, b7_seen;
static volatile long b7_handler_tid;
static long b7_shared_fd, b7_duplicated_fd, b7_pipe_write_fd;
static void b7_wait_handler(int signal) {
    b7_signal_value = signal;
    b7_handler_tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    ++b7_handled;
}

static void b7_worker(unsigned index) {
    (void)index;
    long tid = SYS(gettid, 0, 0, 0, 0, 0, 0);
    if (b4_worker_kind == 8) {
        const struct __kernel_timespec delay = {B3_WORKER_SECONDS, 0};
        long rc = SYS(futex, &b4_wait_a, FUTEX_WAIT, 3, &delay, 0, 0);
        b4_release(&b4_wait_finished, 1);
        REC_T(futex, 400, 1, 0, rc);
        REC_T(rt_sigaction, 400, 1, 0, b7_handled);
        REC_T(rt_sigaction, 401, 1, 0, b7_signal_value);
        REC_T(gettid, 401, 1, 0, b7_handler_tid);
        REC_T(gettid, 400, 1, 0, tid);
    } else if (b4_worker_kind == 9) {
        struct __kernel_timespec deadline = {0, 0};
        if (SYS(clock_gettime, 1, &deadline, 0, 0, 0, 0) != 0) finish(161);
        deadline.tv_sec += B3_WORKER_SECONDS;
        long rc = SYS(futex, &b4_wait_a, FUTEX_WAIT_REQUEUE_PI, 3, &deadline, &b4_wait_b, 0);
        b4_release(&b4_wait_finished, 1);
        REC_T(futex, 410, 1, 0, rc);
        REC_T(futex, 411, 1, 0, (unsigned)b4_wait_b & FUTEX_TID_MASK);
        REC_T(gettid, 410, 1, 0, tid);
        if (rc != 0 || ((unsigned)b4_wait_b & FUTEX_TID_MASK) != (unsigned)tid)
            finish(161);
        REC_T(futex, 412, 1, 0, SYS(futex, &b4_wait_b, FUTEX_UNLOCK_PI, 0, 0, 0, 0));
    } else if (b4_worker_kind == 10) {
        unsigned round = b7_churn_round;
        REC_T(gettid, 420, 1, round, tid);
        REC_T(clone, 420, 1, round, round);
        ++b7_seen;
    } else if (b4_worker_kind == 11) {
        b7_duplicated_fd = SYS(dup, b7_shared_fd, 0, 0, 0, 0, 0);
        REC_T(dup, 430, 1, 0, b7_duplicated_fd);
        REC_T(chdir, 430, 1, 0, SYS(chdir, "subdir", 0, 0, 0, 0, 0));
        uint64_t mask = B3_USR2;
        REC_T(rt_sigprocmask, 430, 1, 0, SYS(rt_sigprocmask, SIG_BLOCK, &mask, 0, 8, 0, 0));
        REC_T(rt_sigprocmask, 431, 1, 0, current_mask());
        install_b3_action(SIGUSR1, (uintptr_t)b7_wait_handler, 0, 0);
        REC_T(gettid, 430, 1, 0, tid);
    } else if (b4_worker_kind == 12) {
        const unsigned char value='X';
        long rc=SYS(write,b7_pipe_write_fd,&value,1,0,0,0);
        b4_release(&b4_wait_finished,1);
        REC_T(write,1,1,0,rc);
        REC_T(rt_sigaction,1,1,0,b7_handled);
        REC_T(rt_sigaction,2,1,0,b7_signal_value);
        REC_T(gettid,1,1,0,b7_handler_tid);
        REC_T(gettid,2,1,0,tid);
    } else finish(161);
}

static void check_b7_futex_interrupt(void) {
    clear_mask();
    long pid = get_verified_self();
    install_b3_action(SIGUSR1, (uintptr_t)b7_wait_handler, 0, 0);
    b4_worker_kind = 8;
    b4_wait_a = 3;
    long tid = b4_start(0);
    while (!__atomic_load_n(&b4_ready[0], __ATOMIC_ACQUIRE)) yield_guest();
    int state = b4_wait_for_futex_sleep(tid);
    REC(futex, 400, state);
    if (state != 'S') finish(161);
    REC(tgkill, 400, SYS(tgkill, pid, tid, SIGUSR1, 0, 0, 0));
    b4_join(0, tid);
    REC(futex, 401, b4_wait_a);
    finish(EXIT_STATUS);
}

static void check_b7_futex_pi_requeue(void) {
    b4_worker_kind = 9;
    b4_wait_a = 3;
    b4_wait_b = 0;
    long tid = b4_start(0);
    while (!__atomic_load_n(&b4_ready[0], __ATOMIC_ACQUIRE)) yield_guest();
    int state = b4_wait_for_futex_sleep(tid);
    REC(futex, 410, state);
    if (state != 'S') finish(161);
    REC(futex, 411, SYS(futex, &b4_wait_a, FUTEX_CMP_REQUEUE_PI, 1, 1, &b4_wait_b, 3));
    b4_join(0, tid);
    REC(futex, 412, b4_wait_a);
    REC(futex, 413, b4_wait_b);
    finish(EXIT_STATUS);
}

static void check_b7_churn(void) {
    b4_worker_kind = 10;
    for (unsigned n = 1; n <= 16; ++n) {
        b7_churn_round = n;
        long tid = b4_start(0);
        int current;
        while ((current = __atomic_load_n(&b4_ctid[0], __ATOMIC_ACQUIRE)) != 0)
            (void)SYS(futex, &b4_ctid[0], FUTEX_WAIT, current, 0, 0, 0);
        REC_T(clone, 421, 0, n, tid);
        REC_T(clone, 422, 0, n, b4_ptid[0]);
        REC_T(clone, 423, 0, n, current);
        REC_T(clone, 424, 0, n, b7_seen);
    }
    finish(EXIT_STATUS);
}

static void check_b7_shared_thread(void) {
    clear_mask();
    long pid = get_verified_self();
    b4_worker_kind = 11;
    b7_shared_fd = open_file();
    REC(rt_sigprocmask, 430, current_mask());
    long tid = b4_start(0);
    b4_join(0, tid);
    REC(rt_sigprocmask, 431, current_mask());
    if (b7_duplicated_fd < 0) finish(161);
    unsigned char bytes[8] = {0};
    REC(read, 430, SYS(read, b7_duplicated_fd, bytes, 2, 0, 0, 0));
    REC(read, 431, little_value(bytes, 2));
    REC(lseek, 430, SYS(lseek, b7_shared_fd, 0, 1, 0, 0, 0));
    close_fd(b7_duplicated_fd);
    close_fd(b7_shared_fd);
    long fd = SYS(openat, AT_FDCWD, "entry", O_RDONLY, 0, 0, 0);
    REC(openat, 430, fd);
    if (fd < 0) finish(161);
    REC(read, 432, SYS(read, fd, bytes, 8, 0, 0, 0));
    REC(read, 433, little_value(bytes, 8));
    close_fd(fd);
    REC(tgkill, 430, SYS(tgkill, pid, pid, SIGUSR1, 0, 0, 0));
    REC(rt_sigaction, 430, b7_handled);
    REC(rt_sigaction, 431, b7_signal_value);
    REC(gettid, 431, b7_handler_tid);
    finish(EXIT_STATUS);
}



static long b7_fd(long fd) {
    if (fd < 0) finish(162);
    return fd;
}

static void b7_stat_case(const char *which, unsigned variant) {
    long fd = -1, rc;
    st.before = st.after = guard_seed;
    unsigned nr = variant < 3 ? __NR_fstat : __NR_newfstatat;
    if (variant < 3) {
        long flags = variant == 1 ? O_PATH | O_NOFOLLOW :
                     variant == 0 ? O_RDONLY | O_DIRECTORY : O_RDONLY;
        fd = b7_fd(SYS(openat, AT_FDCWD, which, flags, 0, 0, 0));
        rc = SYS(fstat, fd, &st.value, 0, 0, 0, 0);
    } else if (variant == 3) {
        fd = b7_fd(SYS(openat, AT_FDCWD, which, O_RDONLY, 0, 0, 0));
        rc = SYS(newfstatat, fd, "", &st.value, AT_EMPTY_PATH, 0, 0);
    } else if (variant == 6) {
        fd = b7_fd(SYS(openat, AT_FDCWD, "subdir", O_RDONLY | O_DIRECTORY, 0, 0, 0));
        rc = SYS(newfstatat, fd, which, &st.value, 0, 0, 0);
    } else {
        rc = SYS(newfstatat, AT_FDCWD, which, &st.value,
                 variant == 4 ? AT_SYMLINK_NOFOLLOW : AT_NO_AUTOMOUNT, 0, 0);
    }
    record(nr, 1, rc);
    if (rc) finish(162);
    record(nr, 2, st.before);
    record(nr, 3, st.after);
    stat_fields(nr, &st.value);
    if (fd >= 0) close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_open_modes(void) {
    long fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_WRONLY, 0, 0, 0));
    REC(fcntl, 1, flags_of(fd) & O_ACCMODE);
    REC(write, 2, SYS(write, fd, "Z", 1, 0, 0, 0));
    REC(read, 3, SYS(read, fd, data, 1, 0, 0, 0));
    close_fd(fd);
    fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_RDWR, 0, 0, 0));
    REC(fcntl, 4, flags_of(fd) & O_ACCMODE);
    REC(read, 5, SYS(read, fd, data, 1, 0, 0, 0));
    REC(read, 6, data[0]);
    REC(lseek, 7, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(write, 8, SYS(write, fd, "X", 1, 0, 0, 0));
    close_fd(fd);
    fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_WRONLY | O_APPEND, 0, 0, 0));
    REC(fcntl, 9, flags_of(fd) & O_APPEND);
    REC(lseek, 10, SYS(lseek, fd, 0, 0, 0, 0, 0));
    REC(write, 11, SYS(write, fd, "Q", 1, 0, 0, 0));
    REC(lseek, 12, SYS(lseek, fd, 0, 1, 0, 0, 0));
    close_fd(fd);
    fd = open_file();
    REC(read, 13, SYS(read, fd, data, 8, 0, 0, 0));
    REC(read, 14, little_value(data, 8));
    REC(read, 15, SYS(read, fd, data, 1, 0, 0, 0));
    REC(read, 16, data[0]);
    close_fd(fd);
    REC(openat, 17, SYS(openat, AT_FDCWD, "fixture", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0));
    REC(openat, 18, SYS(openat, AT_FDCWD, "missing-directory/value", O_RDONLY, 0, 0, 0));
    fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_WRONLY | O_TRUNC, 0, 0, 0));
    REC(fstat, 19, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
    REC(fstat, 20, st.value.st_size);
    close_fd(fd);
    fd = open_file();
    REC(read, 21, SYS(read, fd, data, 1, 0, 0, 0));
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_open_sync(void) {
    { long fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_RDWR | O_SYNC, 0, 0, 0));
    REC(fcntl, 1, flags_of(fd) & O_SYNC);
    REC(write, 2, SYS(write, fd, "S", 1, 0, 0, 0));
    REC(lseek, 3, SYS(lseek, fd, 0, 0, 0, 0, 0));
    REC(read, 4, SYS(read, fd, data, 1, 0, 0, 0));
    REC(read, 5, data[0]);
    close_fd(fd); }
    { long fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_RDWR | O_DSYNC, 0, 0, 0));
    REC(fcntl, 6, flags_of(fd) & O_DSYNC);
    REC(write, 7, SYS(write, fd, "D", 1, 0, 0, 0));
    REC(lseek, 8, SYS(lseek, fd, 0, 0, 0, 0, 0));
    REC(read, 9, SYS(read, fd, data, 1, 0, 0, 0));
    REC(read, 10, data[0]);
    close_fd(fd); }
    long fd = b7_fd(SYS(openat, AT_FDCWD, "fixture", O_RDONLY | O_NONBLOCK, 0, 0, 0));
    REC(fcntl, 11, flags_of(fd) & O_NONBLOCK);
    REC(fcntl, 12, SYS(fcntl, fd, F_SETFL, 0, 0, 0, 0));
    REC(fcntl, 13, flags_of(fd) & O_NONBLOCK);
    REC(read, 14, SYS(read, fd, data, 1, 0, 0, 0));
    REC(read, 15, data[0]);
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_sparse(void) {
    unsigned char large_buf[16] = {0};
    long fd = b7_fd(SYS(openat, AT_FDCWD, "b7-sparse", O_RDWR, 0, 0, 0));
    REC(lseek, 1, SYS(lseek, fd, B7_LARGE_OFFSET, 0, 0, 0, 0));
    REC(read, 2, SYS(read, fd, large_buf, sizeof(large_buf), 0, 0, 0));
    REC(read, 3, little_value(large_buf, 8));
    REC(lseek, 4, SYS(lseek, fd, -8, 1, 0, 0, 0));
    REC(write, 5, SYS(write, fd, "changed!", 8, 0, 0, 0));
    REC(lseek, 6, SYS(lseek, fd, -8, 1, 0, 0, 0));
    REC(read, 7, SYS(read, fd, data, 8, 0, 0, 0));
    REC(read, 8, little_value(data, 8));
    REC(lseek, 9, SYS(lseek, fd, 4096, 2, 0, 0, 0));
    REC(lseek, 10, SYS(lseek, fd, 0, 3, 0, 0, 0));
    REC(lseek, 11, SYS(lseek, fd, 0, 4, 0, 0, 0));
    close_fd(fd);
    REC(lseek, 12, SYS(lseek, -1, 0, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}
static void check_b7_read_unlinked(void) {
    long fd = open_file(); unsigned char buf[16] = {0};
    REC(unlinkat, 1, SYS(unlinkat, AT_FDCWD, "fixture", 0, 0, 0, 0));
    REC(read, 2, SYS(read, fd, buf, sizeof(buf), 0, 0, 0));
    REC(read, 3, little_value(buf, 8));
    REC(read, 4, little_value(buf+8, 8));
    REC(read, 5, SYS(read, fd, buf, sizeof(buf), 0, 0, 0));
    close_fd(fd);
    REC(openat, 6, SYS(openat, AT_FDCWD, "fixture", O_RDONLY, 0, 0, 0));
    fd = b7_fd(SYS(openat, AT_FDCWD, "subdir", O_RDONLY | O_DIRECTORY, 0, 0, 0));
    REC(read, 7, SYS(read, fd, data, 1, 0, 0, 0));
    close_fd(fd);
    finish(EXIT_STATUS);
}


static void check_b7_pipe_partial(void) {
    int pp[2] = {-1,-1}; unsigned char buf[8] = {0};
    REC(pipe2, 1, SYS(pipe2, pp, 0, 0, 0, 0, 0));
    if (pp[0] < 0 || pp[1] < 0) finish(162);
    REC(fcntl, 2, SYS(fcntl, pp[0], F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 3, SYS(fcntl, pp[1], F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 4, flags_of(pp[0]) & (O_ACCMODE | O_NONBLOCK));
    REC(fcntl, 5, flags_of(pp[1]) & (O_ACCMODE | O_NONBLOCK));
    REC(write, 6, SYS(write, pp[1], "pipe!", 5, 0, 0, 0));
    REC(read, 7, SYS(read, pp[0], buf, sizeof(buf), 0, 0, 0));
    REC(read, 8, little_value(buf, 8));
    REC(write, 9, SYS(write, pp[1], "zero", 0, 0, 0, 0));
    close_fd(pp[1]);
    REC(read, 10, SYS(read, pp[0], buf, sizeof(buf), 0, 0, 0));
    REC(lseek, 11, SYS(lseek, pp[0], 0, 1, 0, 0, 0));
    close_fd(pp[0]);
    long fd = open_file(); buf[0] = 123;
    REC(read, 12, SYS(read, fd, buf, 0, 0, 0, 0));
    REC(read, 13, buf[0]);
    REC(lseek, 14, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(read, 15, SYS(read, fd, buf, 1, 0, 0, 0));
    REC(read, 16, buf[0]);
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_pipe_full(void) {
    int pp[2]; unsigned char buf[512]; for (unsigned i=0; i<sizeof(buf); ++i) buf[i] = 0x5a;
    if (SYS(pipe2, pp, O_NONBLOCK, 0, 0, 0, 0) != 0) finish(162);
    long capacity = SYS(fcntl, pp[1], F_GETPIPE_SZ, 0, 0, 0, 0);
    REC(fcntl, 1, capacity);
    if (capacity < 4096 || capacity > 1048576 || capacity % sizeof(buf)) finish(162);
    long total = 0, rc = 0;
    for (unsigned i=0; i<2049; ++i) { rc=SYS(write, pp[1], buf, sizeof(buf), 0, 0, 0); if (rc <= 0) break; total += rc; }
    REC(write, 2, total);
    REC(write, 3, rc);
    long got=0, wrong=0;
    while (got < capacity) { rc=SYS(read, pp[0], buf, sizeof(buf), 0, 0, 0); if (rc <= 0 || rc > (long)sizeof(buf)) finish(162); for(long i=0;i<rc;++i) wrong += buf[i] != 0x5a; got += rc; }
    REC(read, 4, got);
    REC(read, 5, wrong);
    REC(read, 6, SYS(read, pp[0], buf, 1, 0, 0, 0));
    close_fd(pp[0]); clear_mask(); uint64_t mask=UINT64_C(1)<<(SIGPIPE-1), pending=0;
    REC(rt_sigprocmask, 7, SYS(rt_sigprocmask, SIG_BLOCK, &mask, 0, 8, 0, 0));
    REC(write, 8, SYS(write, pp[1], buf, 1, 0, 0, 0));
    REC(rt_sigpending, 9, SYS(rt_sigpending, &pending, 8, 0, 0, 0, 0));
    REC(rt_sigpending, 10, pending);
    close_fd(pp[1]);
    finish(EXIT_STATUS);
}
static void check_b7_socket(void) {
    int pp[2] = {-1,-1}; unsigned char buf[8]={0};
    REC(socketpair, 1, SYS(socketpair, 1, 1, 0, pp, 0, 0));
    if (pp[0]<0 || pp[1]<0) finish(162);
    REC(socketpair, 2, pp[0]);
    REC(socketpair, 3, pp[1]);
    REC(write, 4, SYS(write, pp[0], "abc", 3, 0, 0, 0));
    REC(read, 5, SYS(read, pp[1], buf, sizeof(buf), 0, 0, 0));
    REC(read, 6, little_value(buf, 8));
    REC(write, 7, SYS(write, pp[1], "backward", 8, 0, 0, 0));
    REC(read, 8, SYS(read, pp[0], buf, sizeof(buf), 0, 0, 0));
    REC(read, 9, little_value(buf, 8));
    close_fd(pp[0]); close_fd(pp[1]);
    finish(EXIT_STATUS);
}
static void check_b7_descriptor_flags(void) {
    long fd = get_rw_file(); unsigned char buf[8]={0};
    long duplicate = SYS(fcntl, fd, F_DUPFD, 40, 0, 0, 0);
    REC(fcntl, 1, duplicate);
    if (duplicate < 0) finish(162);
    REC(fcntl, 2, SYS(fcntl, duplicate, F_GETFD, 0, 0, 0, 0));
    REC(read, 3, SYS(read, duplicate, buf, 2, 0, 0, 0));
    REC(read, 4, little_value(buf, 2));
    REC(lseek, 5, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(fcntl, 6, SYS(fcntl, duplicate, F_SETFD, FD_CLOEXEC, 0, 0, 0));
    REC(fcntl, 7, SYS(fcntl, duplicate, F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 8, SYS(fcntl, duplicate, F_SETFD, 0, 0, 0, 0));
    REC(fcntl, 9, SYS(fcntl, duplicate, F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 10, SYS(fcntl, fd, F_DUPFD_CLOEXEC, -1, 0, 0, 0));
    REC(dup3, 11, SYS(dup3, fd, duplicate, O_CLOEXEC, 0, 0, 0));
    REC(fcntl, 12, SYS(fcntl, duplicate, F_GETFD, 0, 0, 0, 0));
    REC(read, 13, SYS(read, duplicate, buf, 2, 0, 0, 0));
    REC(read, 14, little_value(buf, 2));
    REC(lseek, 15, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(fcntl, 16, SYS(fcntl, fd, F_SETFL, O_APPEND, 0, 0, 0));
    REC(fcntl, 17, flags_of(duplicate) & O_APPEND);
    REC(write, 18, SYS(write, duplicate, "Q", 1, 0, 0, 0));
    REC(lseek, 19, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(lseek, 20, SYS(lseek, fd, 8, 0, 0, 0, 0));
    REC(read, 21, SYS(read, fd, buf, 1, 0, 0, 0));
    REC(read, 22, buf[0]);
    REC(fcntl, 23, SYS(fcntl, fd, F_GETPIPE_SZ, 0, 0, 0, 0));
    REC(fcntl, 24, SYS(fcntl, -1, F_GETFL, 0, 0, 0, 0));
    close_fd(duplicate); close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_owner_notify(void) {
    long pid = get_verified_self(); int pp[2]; if (SYS(pipe2, pp, 0, 0, 0, 0, 0) != 0) finish(162);
    REC(fcntl, 1, SYS(fcntl, pp[0], F_SETOWN, pid, 0, 0, 0));
    REC(fcntl, 2, SYS(fcntl, pp[0], F_GETOWN, 0, 0, 0, 0));
    struct { int type, pid; } owner={1,(int)pid}, got={-1,-1};
    REC(fcntl, 3, SYS(fcntl, pp[0], F_SETOWN_EX, &owner, 0, 0, 0));
    REC(fcntl, 4, SYS(fcntl, pp[0], F_GETOWN_EX, &got, 0, 0, 0));
    REC(fcntl, 5, got.type);
    REC(fcntl, 6, got.pid);
    REC(fcntl, 7, SYS(fcntl, pp[0], F_SETSIG, SIGUSR1, 0, 0, 0));
    REC(fcntl, 8, SYS(fcntl, pp[0], F_GETSIG, 0, 0, 0, 0));
    REC(fcntl, 9, SYS(fcntl, pp[0], F_SETSIG, 0, 0, 0, 0));
    REC(fcntl, 10, SYS(fcntl, pp[0], F_GETSIG, 0, 0, 0, 0));
    close_fd(pp[0]); close_fd(pp[1]);
    finish(EXIT_STATUS);
}
static void check_b7_vector(void) {
    struct b7_iovec { void *base; unsigned long len; };
    long fd = get_rw_file(); unsigned char a[4]={0}, b[4]={0}; struct b7_iovec vec[2]={{a,3},{b,4}};
    REC(readv, 1, SYS(readv, fd, vec, 2, 0, 0, 0));
    REC(readv, 2, little_value(a, 4));
    REC(readv, 3, little_value(b, 4));
    REC(lseek, 4, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pread64, 5, SYS(pread64, fd, data, 3, 2, 0, 0));
    REC(pread64, 6, little_value(data, 3));
    REC(lseek, 7, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pwrite64, 8, SYS(pwrite64, fd, "XY", 2, 1, 0, 0));
    REC(lseek, 9, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pread64, 10, SYS(pread64, fd, data, 8, 0, 0, 0));
    REC(pread64, 11, little_value(data, 8));
    a[0]='1';a[1]='2';a[2]='3';b[0]='4';b[1]='5';b[2]='6';b[3]='7';
    REC(lseek, 12, SYS(lseek, fd, 0, 0, 0, 0, 0));
    REC(writev, 13, SYS(writev, fd, vec, 2, 0, 0, 0));
    REC(lseek, 14, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pread64, 15, SYS(pread64, fd, data, 8, 0, 0, 0));
    REC(pread64, 16, little_value(data, 8));
    vec[0].len=2; vec[1].len=2; for(unsigned i=0;i<4;++i) a[i]=b[i]=0;
    REC(preadv, 17, SYS(preadv, fd, vec, 2, 2, 0, 0));
    REC(preadv, 18, little_value(a, 4));
    REC(preadv, 19, little_value(b, 4));
    REC(lseek, 20, SYS(lseek, fd, 0, 1, 0, 0, 0));
    a[0]='A';a[1]='B';b[0]='C';b[1]='D';
    REC(pwritev, 21, SYS(pwritev, fd, vec, 2, 0, 0, 0));
    REC(lseek, 22, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pread64, 23, SYS(pread64, fd, data, 8, 0, 0, 0));
    REC(pread64, 24, little_value(data, 8));
    for(unsigned i=0;i<4;++i) a[i]=b[i]=0;
    REC(preadv2, 25, SYS(preadv2, fd, vec, 2, 0, 0, 0));
    REC(preadv2, 26, little_value(a, 4));
    REC(preadv2, 27, little_value(b, 4));
    REC(lseek, 28, SYS(lseek, fd, 0, 1, 0, 0, 0));
    a[0]='p';a[1]='q';b[0]='r';b[1]='s';
    REC(pwritev2, 29, SYS(pwritev2, fd, vec, 2, 2, 0, 0));
    REC(lseek, 30, SYS(lseek, fd, 0, 1, 0, 0, 0));
    REC(pread64, 31, SYS(pread64, fd, data, 8, 0, 0, 0));
    REC(pread64, 32, little_value(data, 8));
    close_fd(fd);
    finish(EXIT_STATUS);
}


static void check_b7_cwd(void) {
    unsigned char path[256] = {0};
    REC(getcwd, 1, SYS(getcwd, path, sizeof(path), 0, 0, 0, 0));
    REC(getcwd, 2, little_value(path+0, 8));
    REC(getcwd, 3, little_value(path+8, 8));
    REC(getcwd, 4, little_value(path+16, 8));
    REC(getcwd, 5, little_value(path+24, 8));
    REC(getcwd, 6, little_value(path+32, 8));
    REC(getcwd, 7, little_value(path+40, 8));
    REC(getcwd, 8, little_value(path+48, 8));
    REC(getcwd, 9, little_value(path+56, 8));
    REC(getcwd, 10, little_value(path+64, 8));
    REC(getcwd, 11, little_value(path+72, 8));
    REC(getcwd, 12, little_value(path+80, 8));
    REC(getcwd, 13, little_value(path+88, 8));
    REC(getcwd, 14, little_value(path+96, 8));
    REC(getcwd, 15, little_value(path+104, 8));
    REC(getcwd, 16, little_value(path+112, 8));
    REC(getcwd, 17, little_value(path+120, 8));
    REC(getcwd, 18, little_value(path+128, 8));
    REC(getcwd, 19, little_value(path+136, 8));
    REC(getcwd, 20, little_value(path+144, 8));
    REC(getcwd, 21, little_value(path+152, 8));
    REC(getcwd, 22, little_value(path+160, 8));
    REC(getcwd, 23, little_value(path+168, 8));
    REC(getcwd, 24, little_value(path+176, 8));
    REC(getcwd, 25, little_value(path+184, 8));
    REC(getcwd, 26, little_value(path+192, 8));
    REC(getcwd, 27, little_value(path+200, 8));
    REC(getcwd, 28, little_value(path+208, 8));
    REC(getcwd, 29, little_value(path+216, 8));
    REC(getcwd, 30, little_value(path+224, 8));
    REC(getcwd, 31, little_value(path+232, 8));
    REC(getcwd, 32, little_value(path+240, 8));
    REC(getcwd, 33, little_value(path+248, 8));
    long root=b7_fd(SYS(openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0, 0, 0));
    REC(chdir, 34, SYS(chdir, "subdir", 0, 0, 0, 0, 0));
    for(unsigned i=0;i<sizeof(path);++i) path[i]=0;
    REC(getcwd, 35, SYS(getcwd, path, sizeof(path), 0, 0, 0, 0));
    REC(getcwd, 36, little_value(path+0, 8));
    REC(getcwd, 37, little_value(path+8, 8));
    REC(getcwd, 38, little_value(path+16, 8));
    REC(getcwd, 39, little_value(path+24, 8));
    REC(getcwd, 40, little_value(path+32, 8));
    REC(getcwd, 41, little_value(path+40, 8));
    REC(getcwd, 42, little_value(path+48, 8));
    REC(getcwd, 43, little_value(path+56, 8));
    REC(getcwd, 44, little_value(path+64, 8));
    REC(getcwd, 45, little_value(path+72, 8));
    REC(getcwd, 46, little_value(path+80, 8));
    REC(getcwd, 47, little_value(path+88, 8));
    REC(getcwd, 48, little_value(path+96, 8));
    REC(getcwd, 49, little_value(path+104, 8));
    REC(getcwd, 50, little_value(path+112, 8));
    REC(getcwd, 51, little_value(path+120, 8));
    REC(getcwd, 52, little_value(path+128, 8));
    REC(getcwd, 53, little_value(path+136, 8));
    REC(getcwd, 54, little_value(path+144, 8));
    REC(getcwd, 55, little_value(path+152, 8));
    REC(getcwd, 56, little_value(path+160, 8));
    REC(getcwd, 57, little_value(path+168, 8));
    REC(getcwd, 58, little_value(path+176, 8));
    REC(getcwd, 59, little_value(path+184, 8));
    REC(getcwd, 60, little_value(path+192, 8));
    REC(getcwd, 61, little_value(path+200, 8));
    REC(getcwd, 62, little_value(path+208, 8));
    REC(getcwd, 63, little_value(path+216, 8));
    REC(getcwd, 64, little_value(path+224, 8));
    REC(getcwd, 65, little_value(path+232, 8));
    REC(getcwd, 66, little_value(path+240, 8));
    REC(getcwd, 67, little_value(path+248, 8));
    long fd=b7_fd(SYS(openat, AT_FDCWD, "entry", O_RDONLY, 0, 0, 0));
    REC(read, 68, SYS(read, fd, data, 8, 0, 0, 0));
    REC(read, 69, little_value(data,8));
    close_fd(fd);
    REC(fchdir, 70, SYS(fchdir, root, 0, 0, 0, 0, 0));
    close_fd(root); for(unsigned i=0;i<sizeof(path);++i) path[i]=0;
    REC(getcwd, 71, SYS(getcwd, path, sizeof(path), 0, 0, 0, 0));
    REC(getcwd, 72, little_value(path+0, 8));
    REC(getcwd, 73, little_value(path+8, 8));
    REC(getcwd, 74, little_value(path+16, 8));
    REC(getcwd, 75, little_value(path+24, 8));
    REC(getcwd, 76, little_value(path+32, 8));
    REC(getcwd, 77, little_value(path+40, 8));
    REC(getcwd, 78, little_value(path+48, 8));
    REC(getcwd, 79, little_value(path+56, 8));
    REC(getcwd, 80, little_value(path+64, 8));
    REC(getcwd, 81, little_value(path+72, 8));
    REC(getcwd, 82, little_value(path+80, 8));
    REC(getcwd, 83, little_value(path+88, 8));
    REC(getcwd, 84, little_value(path+96, 8));
    REC(getcwd, 85, little_value(path+104, 8));
    REC(getcwd, 86, little_value(path+112, 8));
    REC(getcwd, 87, little_value(path+120, 8));
    REC(getcwd, 88, little_value(path+128, 8));
    REC(getcwd, 89, little_value(path+136, 8));
    REC(getcwd, 90, little_value(path+144, 8));
    REC(getcwd, 91, little_value(path+152, 8));
    REC(getcwd, 92, little_value(path+160, 8));
    REC(getcwd, 93, little_value(path+168, 8));
    REC(getcwd, 94, little_value(path+176, 8));
    REC(getcwd, 95, little_value(path+184, 8));
    REC(getcwd, 96, little_value(path+192, 8));
    REC(getcwd, 97, little_value(path+200, 8));
    REC(getcwd, 98, little_value(path+208, 8));
    REC(getcwd, 99, little_value(path+216, 8));
    REC(getcwd, 100, little_value(path+224, 8));
    REC(getcwd, 101, little_value(path+232, 8));
    REC(getcwd, 102, little_value(path+240, 8));
    REC(getcwd, 103, little_value(path+248, 8));
    finish(EXIT_STATUS);
}
static void check_b7_dents(void) {
    unsigned char buf[512];
    /* Preserve initialization without a compiler-generated libc memset in
     * this freestanding, -nostdlib probe. Volatile stores stay bytewise. */
    volatile unsigned char *clear = buf;
    for (unsigned i=0; i<sizeof(buf); ++i) clear[i]=0;
    long fd=b7_fd(SYS(openat, AT_FDCWD, "subdir", O_RDONLY|O_DIRECTORY, 0, 0, 0));
    long size = SYS(getdents64, fd, buf, sizeof(buf), 0, 0, 0);
    REC(getdents64, 1, size);
    if (size <= 0 || size > (long)sizeof(buf)) finish(162);
    unsigned pos=0, count=0;
    while(pos < (unsigned)size) { if ((unsigned)size-pos<20 || count>=3) finish(162);
        unsigned char *p=buf+pos; unsigned reclen=(unsigned)little_value(p+16,2);
        if(reclen<20 || reclen>(unsigned)size-pos) finish(162);
        unsigned len=0; while (len<reclen-19 && p[19+len]) ++len;
        if (len>=reclen-19 || len>8) finish(162);
        REC_T(getdents64, 20, 0, count+1, little_value(p,8));
        REC_T(getdents64, 21, 0, count+1, little_value(p+8,8));
        REC_T(getdents64, 22, 0, count+1, reclen);
        REC_T(getdents64, 23, 0, count+1, p[18]);
        REC_T(getdents64, 24, 0, count+1, len);
        REC_T(getdents64, 25, 0, count+1, little_value(p+19,len));
        pos+=reclen; ++count; }
    REC(getdents64, 2, count);
    REC(getdents64, 3, pos);
    REC(getdents64, 4, SYS(getdents64, fd, buf, sizeof(buf), 0, 0, 0));
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_paths(void) {
    long root=b7_fd(SYS(openat, AT_FDCWD, ".", O_RDONLY|O_DIRECTORY,0,0,0)); unsigned char target[8]={0};
    REC(mkdirat, 1, SYS(mkdirat, root, "created", 0750, 0, 0, 0));
    REC(newfstatat, 2, SYS(newfstatat, root, "created", &st.value, 0, 0, 0));
    REC(newfstatat, 3, st.value.st_mode & 0170777);
    REC(mkdirat, 4, SYS(mkdirat, root, "created", 0750, 0, 0, 0));
    REC(linkat, 5, SYS(linkat, root, "fixture", root, "hardlink", 0, 0));
    REC(newfstatat, 6, SYS(newfstatat, root, "fixture", &st.value, 0, 0, 0));
    REC(newfstatat, 7, SYS(newfstatat, root, "hardlink", &pathst.value, 0, 0, 0));
    REC(newfstatat, 8, st.value.st_ino);
    REC(newfstatat, 9, pathst.value.st_ino);
    REC(newfstatat, 10, st.value.st_nlink);
    REC(newfstatat, 11, pathst.value.st_nlink);
    REC(symlinkat, 12, SYS(symlinkat, "fixture", root, "newlink", 0, 0, 0));
    REC(readlinkat, 13, SYS(readlinkat, root, "newlink", target, sizeof(target), 0, 0));
    REC(readlinkat, 14, little_value(target, 8));
    REC(newfstatat, 15, SYS(newfstatat, root, "newlink", &pathst.value, 0, 0, 0));
    REC(newfstatat, 16, pathst.value.st_ino);
    REC(renameat, 17, SYS(renameat, root, "hardlink", root, "moved", 0, 0));
    REC(newfstatat, 18, SYS(newfstatat, root, "hardlink", &pathst.value, 0, 0, 0));
    REC(newfstatat, 19, SYS(newfstatat, root, "moved", &pathst.value, 0, 0, 0));
    REC(newfstatat, 20, pathst.value.st_ino);
    REC(renameat2, 21, SYS(renameat2, root, "moved", root, "fixture", 1, 0));
    REC(newfstatat, 22, SYS(newfstatat, root, "moved", &pathst.value, 0, 0, 0));
    REC(newfstatat, 23, pathst.value.st_ino);
    REC(renameat2, 24, SYS(renameat2, root, "moved", root, "final", 0, 0));
    REC(newfstatat, 25, SYS(newfstatat, root, "moved", &pathst.value, 0, 0, 0));
    REC(newfstatat, 26, SYS(newfstatat, root, "final", &pathst.value, 0, 0, 0));
    REC(newfstatat, 27, pathst.value.st_ino);
    long fd=b7_fd(SYS(openat, root, "final", O_RDONLY,0,0,0));
    REC(fchmod, 28, SYS(fchmod, fd, 0644, 0, 0, 0, 0));
    REC(fstat, 29, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
    REC(fstat, 30, st.value.st_mode & 0777);
    REC(fchmodat, 31, SYS(fchmodat, root, "final", 0600, 0, 0, 0));
    REC(fstat, 32, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
    REC(fstat, 33, st.value.st_mode & 0777);
    REC(faccessat, 34, SYS(faccessat, root, "final", 4, 0, 0, 0));
    REC(faccessat, 35, SYS(faccessat, root, "absent", 0, 0, 0, 0));
    REC(faccessat2, 36, SYS(faccessat2, root, "final", 6, 0, 0, 0));
    REC(faccessat2, 37, SYS(faccessat2, root, "absent", 0, 0, 0, 0));
    REC(unlinkat, 38, SYS(unlinkat, root, "final", 0, 0, 0, 0));
    REC(fstat, 39, SYS(fstat, fd, &st.value, 0, 0, 0, 0));
    REC(fstat, 40, st.value.st_nlink);
    close_fd(fd);
    REC(unlinkat, 41, SYS(unlinkat, root, "created", AT_REMOVEDIR, 0, 0, 0));
    REC(newfstatat, 42, SYS(newfstatat, root, "created", &pathst.value, 0, 0, 0));
    close_fd(root);
    finish(EXIT_STATUS);
}
static void check_b7_size(void) {
    long fd=get_rw_file(); unsigned char buf[8]={0};
    REC(ftruncate, 1, SYS(ftruncate, fd, 32, 0, 0, 0, 0));
    REC(fstat, 2, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 3, st.value.st_size);
    REC(pread64, 4, SYS(pread64, fd, buf, 8, 24, 0, 0));
    REC(pread64, 5, little_value(buf,8));
    REC(ftruncate, 6, SYS(ftruncate, fd, 4, 0, 0, 0, 0));
    REC(fstat, 7, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 8, st.value.st_size);
    REC(pread64, 9, SYS(pread64, fd, buf, 8, 0, 0, 0));
    REC(pread64, 10, little_value(buf,4));
    REC(truncate, 11, SYS(truncate, "fixture", 12, 0, 0, 0, 0));
    REC(fstat, 12, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 13, st.value.st_size);
    REC(pread64, 14, SYS(pread64,fd,buf,8,4,0,0));
    REC(pread64, 15, little_value(buf,8));
    REC(fallocate, 16, SYS(fallocate, fd, 0, 0, 8192, 0, 0));
    REC(fstat, 17, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 18, st.value.st_size);
    REC(pread64, 19, SYS(pread64, fd, buf, 8, 8184, 0, 0));
    REC(pread64, 20, little_value(buf,8));
    REC(pwrite64, 21, SYS(pwrite64, fd, "SYNC", 4, 0, 0, 0));
    REC(fsync, 22, SYS(fsync, fd, 0, 0, 0, 0, 0));
    REC(pread64, 23, SYS(pread64, fd, buf, 4, 0, 0, 0));
    REC(pread64, 24, little_value(buf,4));
    REC(pwrite64, 25, SYS(pwrite64, fd, "DATA", 4, 4, 0, 0));
    REC(fdatasync, 26, SYS(fdatasync, fd, 0, 0, 0, 0, 0));
    REC(pread64, 27, SYS(pread64, fd, buf, 8, 0, 0, 0));
    REC(pread64, 28, little_value(buf,8));
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_memfd(void) {
    long fd=SYS(memfd_create, "ordinary-fixture", 3, 0, 0, 0, 0);
    REC(memfd_create, 1, fd);
    if(fd<0) finish(162);
    REC(fcntl, 2, SYS(fcntl, fd, F_GETFD, 0, 0, 0, 0));
    REC(fcntl, 3, SYS(fcntl, fd, F_GET_SEALS, 0, 0, 0, 0));
    REC(write, 4, SYS(write, fd, "memory!!", 8, 0, 0, 0));
    REC(fcntl, 5, SYS(fcntl, fd, F_ADD_SEALS, F_SEAL_SHRINK|F_SEAL_GROW, 0, 0, 0));
    REC(fcntl, 6, SYS(fcntl, fd, F_GET_SEALS, 0, 0, 0, 0));
    REC(fstat, 7, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 8, st.value.st_size);
    REC(pread64, 9, SYS(pread64,fd,data,8,0,0,0));
    REC(pread64, 10, little_value(data,8));
    REC(ftruncate, 11, SYS(ftruncate, fd, 4,0,0,0,0));
    REC(ftruncate, 12, SYS(ftruncate, fd, 16,0,0,0,0));
    REC(fstat, 13, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 14, st.value.st_size);
    close_fd(fd);
    finish(EXIT_STATUS);
}


static void check_b7_file_mmap(void) {
    unsigned long page=b4_pagesize(); long fd=b7_fd(SYS(openat,AT_FDCWD,"b7-pages",O_RDWR,0,0,0));
    long addr=SYS(mmap,0,page,PROT_READ,MAP_PRIVATE,fd,page);
    REC(mmap, 1, addr);
    unsigned char *p=b4_mapping(addr);
    REC(mmap, 2, (uintptr_t)p & (page-1));
    REC(mmap, 3, little_value(p,8));
    REC(mmap, 4, little_value(p+page-8,8));
    REC(munmap, 5, SYS(munmap,p,page,0,0,0,0));
    REC(mmap, 6, SYS(mmap,0,page,PROT_READ,MAP_PRIVATE,fd,1));
    close_fd(fd);
    REC(mmap, 7, SYS(mmap,0,page,PROT_READ,MAP_PRIVATE,-1,0));
    finish(EXIT_STATUS);
}
static void check_b7_msync(void) {
    unsigned long page=b4_pagesize(); long fd=b7_fd(SYS(openat,AT_FDCWD,"b7-pages",O_RDWR,0,0,0));
    unsigned char *p=b4_mapping(SYS(mmap,0,page,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0));
    REC(mmap, 1, little_value(p,8));
    const unsigned char value[8]={'m','s','y','n','c','!','!','!'}; for(unsigned i=0;i<8;++i) ((volatile unsigned char*)p)[i]=value[i];
    REC(msync, 2, SYS(msync,p,page,MS_SYNC,0,0,0));
    REC(pread64, 3, SYS(pread64,fd,data,8,0,0,0));
    REC(pread64, 4, little_value(data,8));
    REC(munmap, 5, SYS(munmap,p,page,0,0,0,0));
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_unmap(void) {
    unsigned long page=b4_pagesize(); unsigned char *p=b4_mapping(b4_anon(3*page,PROT_READ|PROT_WRITE)); unsigned char vec[3]={0};
    *(volatile uint64_t*)p=17; *(volatile uint64_t*)(p+page)=29; *(volatile uint64_t*)(p+2*page)=41;
    REC(mincore, 1, SYS(mincore,p,3*page,vec,0,0,0));
    REC(mincore, 2, vec[0] & 1);
    REC(mincore, 3, vec[1] & 1);
    REC(mincore, 4, vec[2] & 1);
    REC(munmap, 5, SYS(munmap,p+page,1,0,0,0,0));
    REC(mincore, 6, SYS(mincore,p+page,page,vec,0,0,0));
    REC(munmap, 7, *(volatile uint64_t*)p);
    REC(munmap, 8, *(volatile uint64_t*)(p+2*page));
    REC(munmap, 9, SYS(munmap,p+page,page,0,0,0,0));
    REC(mincore, 10, SYS(mincore,p+page,page,vec,0,0,0));
    REC(munmap, 11, SYS(munmap,p+1,page,0,0,0,0));
    REC(munmap, 12, *(volatile uint64_t*)p);
    REC(munmap, 13, SYS(munmap,p,page,0,0,0,0));
    REC(munmap, 14, SYS(munmap,p+2*page,page,0,0,0,0));
    finish(EXIT_STATUS);
}
static void check_b7_remap(void) {
    unsigned long page=b4_pagesize(); unsigned char *p=b4_mapping(b4_anon(2*page,PROT_READ|PROT_WRITE)); *(volatile uint64_t*)p=0x12345678;
    REC(munmap, 1, SYS(munmap,p+page,page,0,0,0,0));
    REC(mremap, 2, (uintptr_t)p);
    long q=SYS(mremap,p,page,2*page,0,0,0);
    REC(mremap, 3, q);
    if(q!=(long)(uintptr_t)p) finish(162);
    REC(mremap, 4, *(volatile uint64_t*)p);
    REC(mremap, 5, *(volatile uint64_t*)(p+page));
    *(volatile uint64_t*)(p+page)=0x76543210;
    REC(mremap, 6, *(volatile uint64_t*)(p+page));
    REC(munmap, 7, SYS(munmap,p,2*page,0,0,0,0));
    finish(EXIT_STATUS);
}
static void check_b7_advice(void) {
    unsigned long page=b4_pagesize(); unsigned char *p=b4_mapping(b4_anon(2*page,PROT_READ|PROT_WRITE)); *(volatile uint64_t*)p=0x10203040; *(volatile uint64_t*)(p+page)=0x50607080;
    REC(madvise, 1, SYS(madvise,p,2*page,MADV_WILLNEED,0,0,0));
    REC(madvise, 2, *(volatile uint64_t*)p);
    REC(madvise, 3, *(volatile uint64_t*)(p+page));
    REC(madvise, 4, SYS(madvise,p,2*page,MADV_DONTDUMP,0,0,0));
    REC(madvise, 5, *(volatile uint64_t*)p);
    REC(madvise, 6, *(volatile uint64_t*)(p+page));
    REC(madvise, 7, SYS(madvise,p,2*page,MADV_DODUMP,0,0,0));
    REC(madvise, 8, *(volatile uint64_t*)p);
    REC(madvise, 9, *(volatile uint64_t*)(p+page));
    REC(madvise, 10, SYS(madvise,p,2*page,MADV_HUGEPAGE,0,0,0));
    REC(madvise, 11, *(volatile uint64_t*)p);
    REC(madvise, 12, *(volatile uint64_t*)(p+page));
    REC(madvise, 13, SYS(madvise,p,2*page,MADV_NOHUGEPAGE,0,0,0));
    REC(madvise, 14, *(volatile uint64_t*)p);
    REC(madvise, 15, *(volatile uint64_t*)(p+page));
    REC(madvise, 16, SYS(madvise,p,2*page,MADV_MERGEABLE,0,0,0));
    REC(madvise, 17, *(volatile uint64_t*)p);
    REC(madvise, 18, *(volatile uint64_t*)(p+page));
    REC(madvise, 19, SYS(madvise,p,2*page,MADV_UNMERGEABLE,0,0,0));
    REC(madvise, 20, *(volatile uint64_t*)p);
    REC(madvise, 21, *(volatile uint64_t*)(p+page));
    REC(madvise, 22, SYS(madvise,p,2*page,MADV_POPULATE_READ,0,0,0));
    REC(madvise, 23, *(volatile uint64_t*)p);
    REC(madvise, 24, *(volatile uint64_t*)(p+page));
    REC(madvise, 25, SYS(madvise,p,2*page,MADV_POPULATE_WRITE,0,0,0));
    REC(madvise, 26, *(volatile uint64_t*)p);
    REC(madvise, 27, *(volatile uint64_t*)(p+page));
    REC(madvise, 28, SYS(madvise,p,2*page,MADV_COLD,0,0,0));
    REC(madvise, 29, *(volatile uint64_t*)p);
    REC(madvise, 30, *(volatile uint64_t*)(p+page));
    REC(madvise, 31, SYS(madvise,p,2*page,MADV_PAGEOUT,0,0,0));
    REC(madvise, 32, *(volatile uint64_t*)p);
    REC(madvise, 33, *(volatile uint64_t*)(p+page));
    REC(madvise, 34, SYS(madvise,p,2*page,MADV_FREE,0,0,0));
    REC(madvise, 35, *(volatile uint64_t*)p);
    REC(madvise, 36, *(volatile uint64_t*)(p+page));
    *(volatile uint64_t*)p=0x3344; *(volatile uint64_t*)(p+page)=0x7788;
    REC(madvise, 37, *(volatile uint64_t*)p);
    REC(madvise, 38, *(volatile uint64_t*)(p+page));
    if(SYS(munmap,p,2*page,0,0,0,0)!=0) finish(162);
    finish(EXIT_STATUS);
}

static void b7_inheritance(unsigned variant) {
    unsigned long page=b4_pagesize();
    unsigned char *p;
    if (variant==4) p=b4_mapping(SYS(mmap,0,page,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0));
    else p=b4_mapping(b4_anon(page,PROT_READ|PROT_WRITE));
    *(volatile uint64_t*)p=0x23456789;
    if (variant==1 || variant==2) {
        REC(madvise, 1, SYS(madvise,p,page,MADV_DONTFORK,0,0,0));
        if (variant==2) REC(madvise, 2, SYS(madvise,p,page,MADV_DOFORK,0,0,0));
    } else if (variant==3 || variant==5) {
        REC(madvise, 1, SYS(madvise,p,page,MADV_WIPEONFORK,0,0,0));
        if (variant==5) REC(madvise, 2, SYS(madvise,p,page,MADV_KEEPONFORK,0,0,0));
    }
    long child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if (child==0) {
        unsigned char vec=0;
        REC_T(clone,1,1,0,child);
        REC_T(getpid,1,1,0,SYS(getpid,0,0,0,0,0,0));
        long rc=SYS(mincore,p,page,&vec,0,0,0);
        REC_T(mincore,1,1,0,rc);
        if (variant!=1) {
            if (rc!=0) finish(163);
            REC_T(mmap,1,1,0,*(volatile uint64_t*)p);
            if (variant==4) *(volatile uint64_t*)p=0x11223344;
            REC_T(mmap,2,1,0,*(volatile uint64_t*)p);
        }
        finish(42);
    }
    REC(clone,1,child); if(child<0) finish(163);
    int status=-1;
    REC(wait4,1,SYS(wait4,child,&status,0,0,0,0));
    REC(wait4,2,status);
    REC(mmap,1,*(volatile uint64_t*)p);
    REC(munmap,1,SYS(munmap,p,page,0,0,0,0));
    finish(EXIT_STATUS);
}
static void check_b7_eventfd(void) {
    uint64_t value=0; long fd=SYS(eventfd2,2,O_NONBLOCK|O_CLOEXEC,0,0,0,0);
    REC(eventfd2, 1, fd);
    if(fd<0) finish(162);
    REC(fcntl, 2, SYS(fcntl,fd,F_GETFD,0,0,0,0));
    REC(fcntl, 3, flags_of(fd)&O_NONBLOCK);
    REC(read, 4, SYS(read,fd,&value,8,0,0,0));
    REC(read, 5, value);
    REC(read, 6, SYS(read,fd,&value,8,0,0,0));
    value=5;
    REC(write, 7, SYS(write,fd,&value,8,0,0,0));
    value=0;
    REC(read, 8, SYS(read,fd,&value,8,0,0,0));
    REC(read, 9, value);
    close_fd(fd);
    fd=SYS(eventfd2,2,O_NONBLOCK|1,0,0,0,0);
    REC(eventfd2, 10, fd);
    if(fd<0) finish(162);
    REC(read, 11, SYS(read,fd,&value,8,0,0,0));
    REC(read, 12, value);
    REC(read, 13, SYS(read,fd,&value,8,0,0,0));
    REC(read, 14, value);
    REC(read, 15, SYS(read,fd,&value,8,0,0,0));
    close_fd(fd);
    finish(EXIT_STATUS);
}


static void check_b7_noatime(void) {
    long fd=b7_fd(SYS(openat,AT_FDCWD,"fixture",O_RDONLY|O_NOATIME,0,0,0));
    REC(fcntl, 1, flags_of(fd)&O_NOATIME);
    REC(read, 2, SYS(read,fd,data,8,0,0,0));
    REC(read, 3, little_value(data,8));
    REC(fstat, 4, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 5, st.value.st_atime);
    REC(fstat, 6, st.value.st_atime_nsec);
    close_fd(fd);
    fd=open_file();
    REC(fcntl, 7, SYS(fcntl,fd,F_SETFL,O_NOATIME,0,0,0));
    REC(fcntl, 8, flags_of(fd)&O_NOATIME);
    REC(read, 9, SYS(read,fd,data,8,0,0,0));
    REC(read, 10, little_value(data,8));
    REC(fstat, 11, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 12, st.value.st_atime);
    REC(fstat, 13, st.value.st_atime_nsec);
    close_fd(fd);
    fd=b7_fd(SYS(openat,AT_FDCWD,"fixture",O_PATH,0,0,0));
    REC(fcntl, 14, flags_of(fd)&O_PATH);
    REC(read, 15, SYS(read,fd,data,8,0,0,0));
    REC(fstat, 16, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 17, st.value.st_ino);
    REC(fstat, 18, st.value.st_size);
    close_fd(fd);
    fd=SYS(openat,AT_FDCWD,"subdir",O_TMPFILE|O_RDWR,0600,0,0);
    REC(openat, 19, fd);
    if(fd<0) finish(162);
    REC(fstat, 20, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 21, st.value.st_nlink);
    REC(fstat, 22, st.value.st_mode & 0170777);
    REC(write, 23, SYS(write,fd,"tempdata",8,0,0,0));
    REC(pread64, 24, SYS(pread64,fd,data,8,0,0,0));
    REC(pread64, 25, little_value(data,8));
    close_fd(fd);
    finish(EXIT_STATUS);
}
static void check_b7_path_errors(void) {
    char name[280]; for(unsigned i=0;i<sizeof(name)-1;++i) name[i]='x'; name[sizeof(name)-1]=0;
    REC(openat, 1, SYS(openat,AT_FDCWD,name,O_RDONLY,0,0,0));
    REC(openat, 2, SYS(openat,-1,"fixture",O_RDONLY,0,0,0));
    REC(newfstatat, 3, SYS(newfstatat,AT_FDCWD,"fixture/entry",&st.value,0,0,0));
    long fd=open_file();
    REC(newfstatat, 4, SYS(newfstatat,fd,"entry",&st.value,0,0,0));
    close_fd(fd);
    long old=SYS(umask,027,0,0,0,0,0);
    REC(umask, 5, old);
    fd=b7_fd(SYS(openat,AT_FDCWD,"mask-file",O_CREAT|O_EXCL|O_RDWR,0666,0,0));
    REC(fstat, 6, SYS(fstat,fd,&st.value,0,0,0,0));
    REC(fstat, 7, st.value.st_mode&0777);
    close_fd(fd);
    REC(umask, 8, SYS(umask,old,0,0,0,0,0));
    finish(EXIT_STATUS);
}

static volatile unsigned b7_nodefer_count, b7_nodefer_order;
static long b7_nodefer_pid;
static void b7_nodefer_handler(int sig) {
    unsigned level=++b7_nodefer_count;
    if(level>2) finish(164);
    REC_T(rt_sigaction,1,0,level,sig);
    REC_T(rt_sigprocmask,1,0,level,current_mask());
    if(level==1) {
        b7_nodefer_order=1;
        REC(tgkill,2,SYS(tgkill,b7_nodefer_pid,b7_nodefer_pid,SIGUSR1,0,0,0));
        REC(rt_sigaction,2,b7_nodefer_order);
        b7_nodefer_order=3;
    } else {
        REC(rt_sigaction,3,b7_nodefer_order);
        b7_nodefer_order=2;
    }
}
static void check_b7_nodefer(void) {
    clear_mask();
    b7_nodefer_pid=get_verified_self();
    install_b3_action(SIGUSR1,(uintptr_t)b7_nodefer_handler,SA_NODEFER,0);
    REC(tgkill,1,SYS(tgkill,b7_nodefer_pid,b7_nodefer_pid,SIGUSR1,0,0,0));
    REC(rt_sigaction,4,b7_nodefer_count);
    REC(rt_sigaction,5,b7_nodefer_order);
    REC(rt_sigprocmask,2,current_mask());
    finish(EXIT_STATUS);
}
static void check_b7_resethand(void) {
    clear_mask(); long pid=get_verified_self();
    install_b3_action(SIGUSR1,(uintptr_t)b7_wait_handler,SA_RESETHAND,0);
    REC(rt_sigaction,1,SYS(rt_sigaction,SIGUSR1,0,0,8,0,0));
    struct b3_action action={0};
    REC(rt_sigaction,2,SYS(rt_sigaction,SIGUSR1,0,&action,8,0,0));
    REC(rt_sigaction,3,action.handler==(uintptr_t)b7_wait_handler);
    REC(rt_sigaction,4,action.flags & SA_RESETHAND);
    REC(tgkill,1,SYS(tgkill,pid,pid,SIGUSR1,0,0,0));
    REC(rt_sigaction,5,b7_handled);
    REC(rt_sigaction,6,b7_signal_value);
    REC(rt_sigaction,7,SYS(rt_sigaction,SIGUSR1,0,&action,8,0,0));
    REC(rt_sigaction,8,action.handler);
    REC(rt_sigprocmask,1,current_mask());
    finish(EXIT_STATUS);
}

static volatile unsigned b7_child_seen;
static volatile long b7_child_pid, b7_child_status, b7_child_code;
static void b7_child_handler(int sig,siginfo_t*info,void*context) {
    (void)context;
    b7_signal_value=sig;
    b7_child_pid=info->si_pid; b7_child_status=info->si_status; b7_child_code=info->si_code;
    ++b7_child_seen;
}
static void check_b7_nochildwait(void) {
    clear_mask();
    install_b3_action(SIGCHLD,(uintptr_t)b7_child_handler,SA_SIGINFO|SA_NOCLDWAIT,0);
    long child=SYS(clone,SIGCHLD,0,0,0,0,0);
    if(child==0) finish(42);
    REC(clone,1,child); if(child<0) finish(164);
    int status=-1;
    REC(wait4,1,SYS(wait4,child,&status,0,0,0,0));
    REC(wait4,2,status);
    const struct __kernel_timespec pause={0,1000000};
    for(unsigned n=0;n<1000 && !b7_child_seen;++n) (void)SYS(nanosleep,&pause,0,0,0,0,0);
    REC(rt_sigaction,1,b7_child_seen);
    REC(rt_sigaction,2,b7_signal_value);
    REC(rt_sigaction,3,b7_child_pid);
    REC(rt_sigaction,4,b7_child_status);
    REC(rt_sigaction,5,b7_child_code);
    finish(EXIT_STATUS);
}
static void b7_noalt_handler(int sig) {
    struct b3_stack ss={0};
    REC(sigaltstack,3,SYS(sigaltstack,0,&ss,0,0,0,0));
    REC(sigaltstack,4,(uintptr_t)ss.sp);
    REC(sigaltstack,5,ss.flags);
    REC(sigaltstack,6,ss.size);
    REC(rt_sigaction,1,sig);
    ++b7_handled;
}
static void check_b7_noalt(void) {
    clear_mask(); long pid=get_verified_self();
    struct b3_stack ss={0};
    REC(sigaltstack,1,SYS(sigaltstack,0,&ss,0,0,0,0));
    REC(sigaltstack,2,ss.flags);
    install_b3_action(SIGUSR1,(uintptr_t)b7_noalt_handler,SA_ONSTACK,0);
    REC(tgkill,1,SYS(tgkill,pid,pid,SIGUSR1,0,0,0));
    REC(rt_sigaction,2,b7_handled);
    finish(EXIT_STATUS);
}



static unsigned char b7_pipe_buffer[131072];

static long b7_fill_pipe(int pp[2], unsigned long page) {
    long capacity=SYS(fcntl,pp[1],F_GETPIPE_SZ,0,0,0,0);
    if(capacity<(long)page || capacity>1048576 || capacity%(long)page) finish(165);
    for(unsigned long i=0;i<page;++i) b7_pipe_buffer[i]='A';
    for(long pos=0;pos<capacity;pos+=(long)page)
        if(SYS(write,pp[1],b7_pipe_buffer,page,0,0,0)!=(long)page) finish(165);
    return capacity;
}
static void check_b7_pipe_partial_write(void) {
    unsigned long page=b4_pagesize();
    int pp[2]; if(SYS(pipe2,pp,O_NONBLOCK,0,0,0,0)!=0) finish(165);
    long capacity=b7_fill_pipe(pp,page);
    REC(fcntl,1,capacity);
    REC(read,1,SYS(read,pp[0],b7_pipe_buffer,page,0,0,0));
    unsigned wrong=0;
    for(unsigned long i=0;i<page;++i) wrong+=b7_pipe_buffer[i]!='A';
    REC(read,2,wrong);
    for(unsigned long i=0;i<2*page;++i) b7_pipe_buffer[i]='B';
    REC(write,1,SYS(write,pp[1],b7_pipe_buffer,2*page,0,0,0));
    close_fd(pp[1]);
    long total=0, wrong_data=0, last;
    while ((last=SYS(read,pp[0],b7_pipe_buffer,page,0,0,0))>0) {
        if(last>(long)page || total+last>capacity) finish(165);
        for(long i=0;i<last;++i) wrong_data+=b7_pipe_buffer[i]!=(total+i<capacity-(long)page?'A':'B');
        total+=last;
    }
    REC(read,3,total); REC(read,4,wrong_data); REC(read,5,last);
    close_fd(pp[0]); finish(EXIT_STATUS);
}
static void check_b7_pipe_interrupt(void) {
    unsigned long page=b4_pagesize();
    clear_mask(); long pid=get_verified_self();
    install_b3_action(SIGUSR1,(uintptr_t)b7_wait_handler,0,0);
    int pp[2]; if(SYS(pipe2,pp,O_NONBLOCK,0,0,0,0)!=0) finish(165);
    long capacity=b7_fill_pipe(pp,page);
    REC(fcntl,1,capacity);
    REC(fcntl,2,SYS(fcntl,pp[1],F_SETFL,0,0,0,0));
    REC(fcntl,3,flags_of(pp[1])&O_NONBLOCK);
    b7_pipe_write_fd=pp[1];
    b4_worker_kind=12;
    long tid=b4_start(0);
    while(!__atomic_load_n(&b4_ready[0],__ATOMIC_ACQUIRE)) yield_guest();
    int state=b4_wait_for_sleep(tid,__NR_write,B4_X86_64_WRITE,(uint64_t)b7_pipe_write_fd);
    REC(write,1,state);
    if(state!='S') finish(165);
    REC(tgkill,1,SYS(tgkill,pid,tid,SIGUSR1,0,0,0));
    b4_join(0,tid);
    close_fd(pp[1]);
    long total=0,wrong=0,last;
    while((last=SYS(read,pp[0],b7_pipe_buffer,page,0,0,0))>0) {
        if(last>(long)page || total+last>capacity) finish(165);
        for(long i=0;i<last;++i) wrong+=b7_pipe_buffer[i]!='A';
        total+=last;
    }
    REC(read,1,total); REC(read,2,wrong); REC(read,3,last);
    close_fd(pp[0]); finish(EXIT_STATUS);
}


static void b7_named_case(const char *arg) {
    if (same_string(arg,"memory-code-warmed-rewrite")) check_b7_code_rewrite();
    if (same_string(arg,"futex-interrupted-owned")) check_b7_futex_interrupt();
    if (same_string(arg,"futex-pi-requeue-owned")) check_b7_futex_pi_requeue();
    if (same_string(arg,"process-thread-churn-owned")) check_b7_churn();
    if (same_string(arg,"process-shared-thread-resources")) check_b7_shared_thread();
    if (same_string(arg,"file-stat-directory")) b7_stat_case("subdir",0);
    if (same_string(arg,"file-stat-symlink")) b7_stat_case("link",1);
    if (same_string(arg,"file-stat-sparse")) b7_stat_case("b7-sparse",2);
    if (same_string(arg,"file-stat-empty-path")) b7_stat_case("fixture",3);
    if (same_string(arg,"file-stat-nofollow")) b7_stat_case("link",4);
    if (same_string(arg,"file-stat-noautomount")) b7_stat_case("fixture",5);
    if (same_string(arg,"file-stat-dirfd")) b7_stat_case("entry",6);
    if (same_string(arg,"file-ordinary-open-modes")) check_b7_open_modes();
    if (same_string(arg,"file-open-sync-nonblocking")) check_b7_open_sync();
    if (same_string(arg,"file-sparse-offset-seek")) check_b7_sparse();
    if (same_string(arg,"file-read-unlinked-and-partial")) check_b7_read_unlinked();
    if (same_string(arg,"file-pipe-partial-and-zero")) check_b7_pipe_partial();
    if (same_string(arg,"file-pipe-full-and-closed")) check_b7_pipe_full();
    if (same_string(arg,"file-local-socket-pair")) check_b7_socket();
    if (same_string(arg,"file-ordinary-descriptor-flags")) check_b7_descriptor_flags();
    if (same_string(arg,"file-ordinary-owner-notify")) check_b7_owner_notify();
    if (same_string(arg,"file-positioned-vector-io")) check_b7_vector();
    if (same_string(arg,"file-cwd-relative-directory")) check_b7_cwd();
    if (same_string(arg,"file-dirent-ordinary")) check_b7_dents();
    if (same_string(arg,"file-owned-path-operations")) check_b7_paths();
    if (same_string(arg,"file-size-sync-and-allocate")) check_b7_size();
    if (same_string(arg,"file-memfd-own-data")) check_b7_memfd();
    if (same_string(arg,"memory-owned-file-offset")) check_b7_file_mmap();
    if (same_string(arg,"memory-shared-sync")) check_b7_msync();
    if (same_string(arg,"memory-own-unmap-residency")) check_b7_unmap();
    if (same_string(arg,"memory-own-remap-grow")) check_b7_remap();
    if (same_string(arg,"memory-ordinary-advices")) check_b7_advice();
    if (same_string(arg,"memory-inherit-dontfork")) b7_inheritance(1);
    if (same_string(arg,"memory-inherit-dofork")) b7_inheritance(2);
    if (same_string(arg,"memory-inherit-wipe")) b7_inheritance(3);
    if (same_string(arg,"memory-shared-anonymous")) b7_inheritance(4);
    if (same_string(arg,"memory-inherit-keep")) b7_inheritance(5);
    if (same_string(arg,"file-eventfd-ordinary")) check_b7_eventfd();
    if (same_string(arg,"file-noatime-path-and-temp")) check_b7_noatime();
    if (same_string(arg,"file-ordinary-path-errors-and-umask")) check_b7_path_errors();
    if (same_string(arg,"signal-self-nodefer")) check_b7_nodefer();
    if (same_string(arg,"signal-self-resethand")) check_b7_resethand();
    if (same_string(arg,"signal-child-nocldwait")) check_b7_nochildwait();
    if (same_string(arg,"signal-onstack-with-disabled-alt")) check_b7_noalt();
    if (same_string(arg,"file-pipe-partial-write")) check_b7_pipe_partial_write();
    if (same_string(arg,"file-pipe-interrupted-write")) check_b7_pipe_interrupt();
}
