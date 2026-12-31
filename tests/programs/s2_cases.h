/* SPDX-License-Identifier: Apache-2.0 */
/* The remaining ordinary forms: open flags, thread and process ends, file
 * mappings, leaving a signal handler by a jump, and pointer signatures. Each
 * case has a process of its own. A "neg-" argument changes the real input, as
 * in d13_cases.h. */

static long s2_opened(long fd) {
    if (fd < 0) return fd;
    close_fd(fd);
    return 1;
}

/* O_DIRECTORY and O_NOFOLLOW have other values on AArch64 than on x86-64. The
 * errors are the ones of openat: ENOTDIR and ELOOP. */
struct s2_open_how { uint64_t flags, mode, resolve; };
_Static_assert(sizeof(struct s2_open_how) == 24, "open_how of the first openat2");

static long s2_openat2(long dirfd, const char *path, uint64_t flags) {
    struct s2_open_how how = {flags, 0, 0};
    return SYS(openat2, dirfd, path, &how, sizeof(how), 0, 0);
}

static void check_s2_openat2_flags(void) {
    REC(openat2, 820, s2_opened(s2_openat2(AT_FDCWD, d13_negative ? "subdir" : "fixture",
                                           O_RDONLY | O_DIRECTORY)));
    REC(openat2, 821, s2_opened(s2_openat2(AT_FDCWD, "link", O_RDONLY | O_NOFOLLOW)));
    struct stat s = {0};
    long dir = s2_openat2(AT_FDCWD, "subdir", O_RDONLY | O_DIRECTORY);
    REC(openat2, 822, dir >= 0 ? 1 : dir);
    if (dir >= 0) {
        if (SYS(fstat, dir, &s, 0, 0, 0, 0) != 0) finish(163);
        close_fd(dir);
    }
    REC(openat2, 823, s.st_mode & 0170000);
    dir = SYS(openat, AT_FDCWD, "subdir", O_RDONLY | O_DIRECTORY, 0, 0, 0);
    if (dir < 0) finish(164);
    long fd = s2_openat2(dir, "entry", O_RDONLY);
    unsigned char bytes[8] = {0};
    REC(openat2, 824, fd >= 0 ? 1 : fd);
    REC(openat2, 825, SYS(read, fd, bytes, sizeof(bytes), 0, 0, 0));
    REC(openat2, 826, little_value(bytes, sizeof(bytes)));
    if (fd >= 0) close_fd(fd);
    close_fd(dir);
}

/* How a program asks whether the kernel has filters: a filter mode with no
 * filter is EFAULT, any other unknown mode is EINVAL. Nothing gets installed.
 * One record only, so that a process that dies here is still an exact result. */
static void check_s2_prctl_null_filter(void) {
    enum { set_seccomp = 22, mode_filter = 2, no_such_mode = 99 };
    REC(prctl, 820, SYS(prctl, set_seccomp, d13_negative ? no_such_mode : mode_filter, 0, 0, 0, 0));
}

/* The own executable has a name of its own in proc, a link that the kernel
 * resolves itself. A translator has to answer for it, since the host's link is
 * the translator. So look into the file: a wrong one is not an AArch64 ELF or
 * does not start at our _start. */
extern char _start[];

static long s2_image(const char *path, long flags, int *starts_here) {
    unsigned char head[32];
    *starts_here = 0;
    long fd = SYS(openat, AT_FDCWD, path, flags, 0, 0, 0);
    if (fd < 0) return fd;
    long bytes = SYS(read, fd, head, sizeof(head), 0, 0, 0);
    close_fd(fd);
    if (bytes != (long)sizeof(head)) return -1000;
    *starts_here = little_value(head + 24, 8) == (uintptr_t)_start;  /* e_entry */
    return (long)little_value(head + 18, 2);  /* e_machine */
}

static void s2_own_exe(char *path) {
    const char prefix[] = "/proc/", suffix[] = "/exe";
    char digits[24];
    unsigned count = 0, n = 0;
    unsigned long pid = (unsigned long)SYS(getpid, 0, 0, 0, 0, 0, 0);
    do { digits[count++] = (char)('0' + pid % 10); pid /= 10; } while (pid && count < sizeof(digits));
    for (; prefix[n]; ++n) path[n] = prefix[n];
    while (count) path[n++] = digits[--count];
    for (unsigned i = 0; i < sizeof(suffix); ++i) path[n++] = suffix[i];
}

static void check_s2_self_exe_open(void) {
    static const char self[] = "/proc/self/exe";
    char alias[48];
    int own = 0;
    s2_own_exe(alias);
    REC(openat, 820, s2_image(d13_negative ? "fixture" : self, O_RDONLY, &own));
    REC(openat, 821, own);
    /* A link at the end of the path is not followed: ELOOP, or with O_PATH the
     * link itself. O_NOCTTY has nothing to do with links. */
    REC(openat, 822, s2_opened(SYS(openat, AT_FDCWD, self, O_RDONLY | O_NOFOLLOW, 0, 0, 0)));
    REC(openat, 823, s2_image(self, O_RDONLY | O_NOCTTY, &own));
    REC(openat, 824, own);
    struct stat s = {0};
    long link = SYS(openat, AT_FDCWD, self, O_PATH | O_NOFOLLOW, 0, 0, 0);
    if (link >= 0) {
        if (SYS(fstat, link, &s, 0, 0, 0, 0) != 0) finish(163);
        close_fd(link);
    }
    REC(openat, 825, s.st_mode & 0170000);
    REC(openat, 826, s2_image(alias, O_RDONLY, &own));
    REC(openat, 827, own);
    REC(openat, 828, s2_opened(SYS(openat, AT_FDCWD, alias, O_RDONLY | O_NOFOLLOW, 0, 0, 0)));
}

static void check_s2_self_exe_stat(void) {
    char alias[48];
    struct stat s = {0};
    s2_own_exe(alias);
    REC(newfstatat, 820, SYS(newfstatat, AT_FDCWD, d13_negative ? "subdir" : "/proc/self/exe", &s, 0, 0, 0));
    REC(newfstatat, 821, s.st_ino);
    REC(newfstatat, 822, s.st_size);
    REC(newfstatat, 823, s.st_mode & 0170000);
    s.st_mode = 0;
    REC(newfstatat, 824, SYS(newfstatat, AT_FDCWD, "/proc/self/exe", &s, AT_SYMLINK_NOFOLLOW, 0, 0));
    REC(newfstatat, 825, s.st_mode & 0170000);
    s.st_ino = 0;
    REC(newfstatat, 826, SYS(newfstatat, AT_FDCWD, alias, &s, 0, 0, 0));
    REC(newfstatat, 827, s.st_ino);
}

/* The list of mappings has to be the guest's through an own link too, and
 * O_NOFOLLOW is about that link only, not about the ones before the last name. */
static long s2_maps_has(const char *path, long flags, unsigned long mapping) {
    long fd = SYS(openat, AT_FDCWD, path, flags, 0, 0, 0);
    if (fd < 0) return fd;
    long found = d13_find_mapping(fd, mapping);
    close_fd(fd);
    return found;
}

static void check_s2_self_maps_flags(void) {
    unsigned long page = b4_pagesize();
    long source = d13_negative ? SYS(openat, AT_FDCWD, "subdir/entry", O_RDONLY, 0, 0, 0) : open_file();
    long mapping = SYS(mmap, 0, page, 1, MAP_PRIVATE, source, 0);
    if (mapping < 0) finish(163);
    if (SYS(symlinkat, "/proc/self/maps", AT_FDCWD, "maps-link", 0, 0, 0) != 0) finish(164);
    REC(openat, 820, s2_maps_has("maps-link", O_RDONLY, (unsigned long)mapping));
    REC(openat, 821, s2_opened(SYS(openat, AT_FDCWD, "maps-link", O_RDONLY | O_NOFOLLOW, 0, 0, 0)));
    REC(openat, 822, s2_maps_has("/proc/self/maps", O_RDONLY | O_NOFOLLOW, (unsigned long)mapping));
    if (SYS(munmap, mapping, page, 0, 0, 0, 0) != 0) finish(165);
    close_fd(source);
}

/* How threads and the process end. The main thread is only the first thread:
 * after its exit the others go on, its registered word is cleared and the stack
 * the kernel gave it (argc, argv, environment) stays readable. */
enum { S2_CHURN = 1, S2_MAIN_EXITS, S2_MAIN_EXITS_LAST_THREAD, S2_GROUP_EXIT, S2_SEND_SIGNAL,
       S2_INTERRUPT };
#define S2_THREADS 4
#define S2_CHURN_ROUNDS 500

struct s2_thread {
    unsigned char stack[16384];
    uint64_t slot, round;  /* at the first stack pointer */
    int parent_tid, child_tid;
} __attribute__((aligned(16)));
_Static_assert(__builtin_offsetof(struct s2_thread, slot) % 16 == 0, "aligned first stack pointer");

extern long spawn_s2_worker(long flags, void *stack, int *parent_tid, long tls, int *child_tid);
static const uintptr_t *s2_initial;
static struct s2_thread s2_threads[S2_THREADS];
static volatile uint64_t s2_results[S2_THREADS];
static volatile unsigned s2_finished, s2_spinning;
static volatile unsigned s2_worker_kind;
static volatile long s2_main_tid;
static volatile int s2_sent_signal;
static volatile uintptr_t s2_first_words[2];
static int s2_main_word;

static long s2_start(unsigned slot, unsigned round) {
    struct s2_thread *t = &s2_threads[slot];
    t->slot = slot;
    t->round = round;
    t->parent_tid = -77;
    t->child_tid = -88;
    return spawn_s2_worker(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                           CLONE_SYSVSEM | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                           CLONE_CHILD_CLEARTID, &t->slot, &t->parent_tid, 0, &t->child_tid);
}

static void s2_join(unsigned slot) {
    int *word = &s2_threads[slot].child_tid, current;
    while ((current = __atomic_load_n(word, __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, word, FUTEX_WAIT, current, 0, 0, 0);
}

static uint64_t s2_churn_result(uint64_t slot, uint64_t round) {
    return slot * 1000003 + round * 17 + 5;
}

static uint64_t s2_squares(void) {
    volatile uint64_t sum = 0;
    for (unsigned i = 1; i <= (d13_negative ? 999U : 1000U); ++i) sum += (uint64_t)i * i;
    return sum;
}

/* Copy the words with a system call, which fails where a load would end the
 * process. Something else at that address would not have the same words. */
static int s2_first_words_readable(void) {
    uintptr_t copy[2] = {0, 0};
    open_pipe();
    int same = SYS(write, pipefds[1], s2_initial, sizeof(copy), 0, 0, 0) == (long)sizeof(copy) &&
               SYS(read, pipefds[0], copy, sizeof(copy), 0, 0, 0) == (long)sizeof(copy) &&
               copy[0] == s2_first_words[0] && copy[1] == s2_first_words[1];
    close_fd(pipefds[0]);
    close_fd(pipefds[1]);
    return same;
}

/* Up to 20 seconds, and the harness stops the case after 30. */
#define S2_POLLS 20000
static void s2_pause(void) {
    const struct __kernel_timespec pause = {0, 1000000};
    (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
}

static long s2_after_main(void) {
    int state = b4_worker_state(s2_main_tid);
    for (unsigned i = 0; i < S2_POLLS && state != 'Z'; ++i) {
        s2_pause();
        state = b4_worker_state(s2_main_tid);
    }
    REC_T(exit, 820, 1, 0, state);
    REC_T(exit, 821, 1, 0, s2_squares());
    if (s2_worker_kind == S2_MAIN_EXITS_LAST_THREAD) return 5;
    REC_T(set_tid_address, 820, 1, 0, __atomic_load_n(&s2_main_word, __ATOMIC_ACQUIRE));
    REC_T(exit, 822, 1, 0, SYS(getpid, 0, 0, 0, 0, 0, 0) == s2_main_tid);
    REC_T(exit, 823, 1, 0, s2_first_words_readable());
    finish(23);
}

static void s2_end_group(void) {
    while (!b4_acquire(&s2_spinning)) yield_guest();
    int asleep = 0;
    for (unsigned i = 0; i < S2_POLLS && !asleep; ++i) {
        asleep = b4_worker_blocked_in(s2_main_tid, __NR_futex, B4_X86_64_FUTEX,
                                      (uintptr_t)&s2_main_word) == 1 &&
                 b4_worker_state(s2_main_tid) == 'S';
        if (!asleep) s2_pause();
    }
    REC_T(exit_group, 820, 1, 0, asleep);
    REC_T(exit_group, 821, 1, 0, s2_squares());
    finish(29);
}

static __attribute__((noreturn)) void s2_interrupt(void);

long s2_worker(const uint64_t *own) {
    if (s2_worker_kind == S2_CHURN) {
        s2_results[own[0]] = s2_churn_result(own[0], own[1]);
        b4_add_one(&s2_finished);
        return 0;
    }
    if (s2_worker_kind == S2_SEND_SIGNAL) {
        s2_results[own[0]] = SYS(tgkill, SYS(getpid, 0, 0, 0, 0, 0, 0), s2_main_tid, s2_sent_signal, 0, 0, 0);
        return 0;
    }
    if (s2_worker_kind == S2_INTERRUPT) s2_interrupt();
    if (s2_worker_kind != S2_GROUP_EXIT) return s2_after_main();
    if (own[0] == 0) s2_end_group();
    b4_release(&s2_spinning, 1);
    for (;;) yield_guest();
}

static void check_s2_churn(void) {
    unsigned rounds = d13_negative ? S2_CHURN_ROUNDS - 1 : S2_CHURN_ROUNDS;
    unsigned created = 0, failed = 0, wrong = 0;
    uint64_t sum = 0;
    s2_worker_kind = S2_CHURN;
    for (unsigned round = 0; round < rounds; ++round) {
        for (unsigned slot = 0; slot < S2_THREADS; ++slot) {
            s2_results[slot] = 0;
            if (s2_start(slot, round) > 0) {
                ++created;
            } else {
                ++failed;
                s2_threads[slot].child_tid = 0;
            }
        }
        for (unsigned slot = 0; slot < S2_THREADS; ++slot) {
            s2_join(slot);
            wrong += s2_results[slot] != s2_churn_result(slot, round);
            sum += s2_results[slot];
        }
    }
    REC(clone, 830, created);
    REC(clone, 831, b4_acquire(&s2_finished));
    REC(clone, 832, failed);
    REC(clone, 833, wrong);
    REC(clone, 834, sum);
}

static __attribute__((noreturn)) void check_s2_main_exits(unsigned kind) {
    s2_worker_kind = kind;
    s2_main_tid = SYS(getpid, 0, 0, 0, 0, 0, 0);
    s2_first_words[0] = s2_initial[0];
    s2_first_words[1] = s2_initial[1];
    s2_main_word = 1;
    if (SYS(set_tid_address, &s2_main_word, 0, 0, 0, 0, 0) != s2_main_tid) finish(163);
    if (s2_start(0, 0) <= 0) finish(164);
    SYS(exit, 9, 0, 0, 0, 0, 0);
    finish(165);
}

static __attribute__((noreturn)) void check_s2_group_exit(void) {
    s2_worker_kind = S2_GROUP_EXIT;
    s2_main_tid = SYS(getpid, 0, 0, 0, 0, 0, 0);
    s2_main_word = 1;
    if (s2_start(1, 0) <= 0 || s2_start(0, 0) <= 0) finish(164);
    /* Nobody ever changes the word or wakes this thread. */
    for (;;) (void)SYS(futex, &s2_main_word, FUTEX_WAIT, 1, 0, 0, 0);
}

/* The file page that ends a writable segment of a shared object. mmap gives all
 * of the page as it is in the file; the zeros that follow the segment in memory
 * are the loader's work, here ours. */
static void check_s2_elf_map(unsigned pages_before) {
    enum { bytes_in_file = 0x200 };
    unsigned long page = b4_pagesize();
    volatile unsigned char *p = b4_mapping(b4_anon(2 * page, PROT_READ | PROT_WRITE));
    long fd = SYS(openat, AT_FDCWD, "s2-elf", O_RDONLY | O_CLOEXEC, 0, 0, 0);
    if (fd < 0) finish(163);
    unsigned long offset = (pages_before + (d13_negative ? 0 : 1)) * page;
    REC(mmap, 820, SYS(mmap, p, bytes_in_file, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                       fd, offset) == (long)(uintptr_t)p);
    REC(mmap, 821, p[bytes_in_file - 1]);
    REC(mmap, 822, p[bytes_in_file]);
    REC(mmap, 823, p[page - 1]);
    for (unsigned long i = bytes_in_file; i < page; ++i) p[i] = 0;
    unsigned long sum = 0;
    for (unsigned long i = bytes_in_file; i < page; ++i) sum += p[i];
    REC(mmap, 824, sum);
    REC(mmap, 825, p[0]);
    close_fd(fd);
}

/* Leave the same signal handler by a jump again and again, as siglongjmp does.
 * It never returns, so nothing of it may be kept. The number of the current
 * round goes into a file each time; every 500 rounds there is a record. */
#define S2_JUMP_ROUNDS 3000
extern int s2_jump_save(uint64_t *buffer) __attribute__((returns_twice));
extern void s2_jump_to(const uint64_t *buffer) __attribute__((noreturn));
static uint64_t s2_jump_buffer[21];  /* 168 bytes */
static volatile unsigned s2_jump_round, s2_jumps_handled, s2_jumps_landed;
static volatile uint64_t s2_jump_sum;
static volatile long s2_jump_pid, s2_jump_file;
static int s2_jump_signal;
static void (*s2_jump_start)(void);  /* gets the signal and never comes back */

static void s2_jump_handler(int sig) {
    if (sig != s2_jump_signal) finish(163);
    ++s2_jumps_handled;
    clear_mask();
    s2_jump_to(s2_jump_buffer);
}

static __attribute__((noinline)) void s2_jump_once(void) {
    if (s2_jump_save(s2_jump_buffer) == 0) {
        if (d13_negative && s2_jump_round == S2_JUMP_ROUNDS) s2_jump_to(s2_jump_buffer);
        s2_jump_start();
        finish(167);
    }
    ++s2_jumps_landed;
}

static void check_s2_jumps(unsigned nr, int sig, void (*start)(void)) {
    s2_jump_signal = sig;
    s2_jump_start = start;
    clear_mask();
    s2_jump_pid = get_verified_self();
    s2_jump_file = SYS(openat, AT_FDCWD, "s2-jump-round", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    if (s2_jump_file < 0) finish(165);
    install_b3_action(sig, (uintptr_t)s2_jump_handler, 0, 0);
    for (s2_jump_round = 1; s2_jump_round <= S2_JUMP_ROUNDS; ++s2_jump_round) {
        uint64_t round = s2_jump_round;
        if (SYS(pwrite64, s2_jump_file, &round, sizeof(round), 0, 0, 0) != (long)sizeof(round)) finish(166);
        s2_jump_once();
        s2_jump_sum += round;
        if (round % 500 == 0) record_tagged(nr, 820, 0, round / 500, s2_jumps_landed);
    }
    record(nr, 821, s2_jumps_handled);
    record(nr, 822, s2_jump_sum);
    record(nr, 823, (current_mask() & (UINT64_C(1) << (sig - 1))) != 0);
    close_fd(s2_jump_file);
}

static void s2_jump_by_own_signal(void) {
    if (SYS(tgkill, s2_jump_pid, s2_jump_pid, SIGUSR1, 0, 0, 0) != 0) finish(164);
    for (;;) yield_guest();  /* The handler does not come back here. */
}

static void check_s2_handler_jump_out(void) {
    check_s2_jumps(__NR_tgkill, SIGUSR1, s2_jump_by_own_signal);
}

/* The same out of a system call that waits, once another thread interrupts it.
 * None of them ever ends in another way. Half of the rounds have SA_RESTART. */
static volatile unsigned s2_jump_ready;  /* the round that waits */
static int s2_jump_word, s2_jump_pipe[2];
static long s2_jump_epoll;

static __attribute__((noreturn)) void s2_interrupt(void) {
    const struct __kernel_timespec pause = {0, 100000};
    for (unsigned round = 1;; ++round) {
        while (b4_acquire(&s2_jump_ready) != round) yield_guest();
        /* Most signals find the thread asleep. The others come at any moment
         * on its way there, and must not be lost either. */
        if (round % 8 != 0) (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
        else for (volatile unsigned i = round * 37 % 2000; i; --i) {}
        if (SYS(tgkill, s2_jump_pid, s2_jump_pid, SIGUSR1, 0, 0, 0) != 0) finish(164);
    }
}

static void s2_jump_out_of_syscall(void) {
    const struct __kernel_timespec hour = {3600, 0};
    const uint64_t usr1 = B3_USR1, usr2 = B3_USR2, none = 0;
    struct epoll_event event;
    unsigned kind = s2_jump_round % 7;
    if (s2_jump_round == S2_JUMP_ROUNDS / 2)
        install_b3_action(SIGUSR1, (uintptr_t)s2_jump_handler, SA_RESTART, 0);
    /* The first three have a mask of their own, which lets the signal in. */
    if (kind < 3 && SYS(rt_sigprocmask, SIG_BLOCK, &usr1, 0, 8, 0, 0) != 0) finish(168);
    b4_release(&s2_jump_ready, s2_jump_round);
    switch (kind) {
    case 0: SYS(rt_sigsuspend, &none, 8, 0, 0, 0, 0); break;
    case 1: SYS(ppoll, 0, 0, 0, &none, 8, 0); break;
    case 2: SYS(epoll_pwait, s2_jump_epoll, &event, 1, -1, &none, 8); break;
    case 3: SYS(rt_sigtimedwait, &usr2, 0, &hour, 8, 0, 0); break;
    case 4: SYS(nanosleep, &hour, 0, 0, 0, 0, 0); break;
    case 5: SYS(futex, &s2_jump_word, FUTEX_WAIT, 0, 0, 0, 0); break;
    default: SYS(read, s2_jump_pipe[0], &event, 1, 0, 0, 0); break;
    }
}

static void check_s2_syscall_jump_out(void) {
    if (SYS(pipe2, s2_jump_pipe, O_CLOEXEC, 0, 0, 0, 0) != 0) finish(169);
    s2_jump_epoll = open_epoll();
    s2_worker_kind = S2_INTERRUPT;
    if (s2_start(0, 0) <= 0) finish(170);
    check_s2_jumps(__NR_tgkill, SIGUSR1, s2_jump_out_of_syscall);
}

/* The same after a jump to data, and to an address where nothing is. */
static uintptr_t s2_jump_no_code[2];

static void s2_jump_to_no_code(void) {
    ((void (*)(void))s2_jump_no_code[s2_jump_round % 2])();
}

static void check_s2_fault_jump_out(void) {
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(2 * page, PROT_READ | PROT_WRITE));
    if (SYS(munmap, p + page, page, 0, 0, 0, 0) != 0) finish(169);
    s2_jump_no_code[0] = (uintptr_t)p;
    s2_jump_no_code[1] = (uintptr_t)p + page;
    check_s2_jumps(__NR_rt_sigaction, SIGSEGV, s2_jump_to_no_code);
}

/* Pointer signatures. An unaltered one gives the pointer back. An altered one
 * has to be refused, by a trap or by another pointer, but only on a processor
 * that declares them. So the harness judges that part, see s2_fixture.py. */
struct s2_signature { uint64_t declared, pointer, with_signature, altered, result, traps; };
static volatile unsigned s2_signature_step, s2_signature_traps;
static unsigned char s2_signed_object;

static uint64_t s2_auxiliary(uint64_t type) {
    const uintptr_t *p = s2_initial + 1 + s2_initial[0] + 1;  /* after argc, argv and its end */
    while (*p) ++p;  /* environment */
    for (++p; p[0]; p += 2)
        if (p[0] == type) return p[1];
    return 0;
}

static void s2_signature_trap(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    (void)sig;
    (void)info;
    s2_signature_traps |= 1U << s2_signature_step;
    ctx->uc_mcontext.pc += 4;  /* only ever one of the two instructions below */
}

static uint64_t s2_pacia(uint64_t value, uint64_t modifier) {
    register uint64_t x0 __asm__("x0") = value;
    register uint64_t x1 __asm__("x1") = modifier;
    __asm__ volatile (".inst 0xdac10020" : "+r"(x0) : "r"(x1) : "memory");  /* pacia x0, x1 */
    return x0;
}

static uint64_t s2_autia(uint64_t value, uint64_t modifier) {
    register uint64_t x0 __asm__("x0") = value;
    register uint64_t x1 __asm__("x1") = modifier;
    __asm__ volatile (".inst 0xdac11020" : "+r"(x0) : "r"(x1) : "memory");  /* autia x0, x1 */
    return x0;
}

static void check_s2_altered_signature(void) {
    enum { at_hwcap = 16, hwcap_paca = 30 };
    /* Bit 54 belongs to the signature with 48-bit and with 52-bit addresses. */
    const uint64_t modifier = UINT64_C(0x123456789), bit = UINT64_C(1) << 54;
    struct s2_signature r;
    clear_mask();
    install_b3_action(SIGILL, (uintptr_t)s2_signature_trap, SA_SIGINFO, 0);
    r.declared = (s2_auxiliary(at_hwcap) >> hwcap_paca) & 1;
    r.pointer = (uintptr_t)&s2_signed_object;
    r.with_signature = s2_pacia(r.pointer, modifier);
    s2_signature_step = 1;
    REC(rt_sigaction, 820, s2_autia(r.with_signature ^ (d13_negative ? bit : 0), modifier) == r.pointer);
    s2_signature_step = 2;
    r.altered = r.with_signature ^ (d13_negative ? 0 : bit);
    r.result = s2_autia(r.altered, modifier);
    r.traps = s2_signature_traps;
    long fd = SYS(openat, AT_FDCWD, "s2-signature", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    if (fd < 0 || SYS(write, fd, &r, sizeof(r), 0, 0, 0) != (long)sizeof(r)) finish(163);
    close_fd(fd);
}

static void s2_named_case(const char *arg) {
    if (b6_has_prefix(arg, "neg-")) { d13_negative = 1; arg += 4; }
    if (same_string(arg, "s2-openat2-flags")) check_s2_openat2_flags();
    else if (same_string(arg, "s2-prctl-null-filter")) check_s2_prctl_null_filter();
    else if (same_string(arg, "s2-self-exe-open")) check_s2_self_exe_open();
    else if (same_string(arg, "s2-self-exe-stat")) check_s2_self_exe_stat();
    else if (same_string(arg, "s2-self-maps-flags")) check_s2_self_maps_flags();
    else if (same_string(arg, "s2-thread-churn")) check_s2_churn();
    else if (same_string(arg, "s2-main-exits")) check_s2_main_exits(S2_MAIN_EXITS);
    else if (same_string(arg, "s2-main-exits-last-thread")) check_s2_main_exits(S2_MAIN_EXITS_LAST_THREAD);
    else if (same_string(arg, "s2-worker-exit-group")) check_s2_group_exit();
    else if (same_string(arg, "s2-elf-file-map")) check_s2_elf_map(0);
    else if (same_string(arg, "s2-elf-container-map")) check_s2_elf_map(4);
    else if (same_string(arg, "s2-handler-jump-out")) check_s2_handler_jump_out();
    else if (same_string(arg, "s2-syscall-jump-out")) check_s2_syscall_jump_out();
    else if (same_string(arg, "s2-fault-jump-out")) check_s2_fault_jump_out();
    else if (same_string(arg, "s2-altered-signature")) check_s2_altered_signature();
    else return;
    finish(EXIT_STATUS);
}
