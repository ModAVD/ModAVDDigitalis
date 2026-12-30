/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary memory calls, on own mappings, and what a program can
 * read about them. A locked page is recognized without looking into the kernel:
 * MADV_DONTNEED refuses it. */
static unsigned char *last_pages(unsigned long count) {
    return b4_mapping(b4_anon(count * b4_pagesize(), PROT_READ | PROT_WRITE));
}
static long last_drop(const void *p) {
    return SYS(madvise, p, b4_pagesize(), 4, 0, 0, 0);
}

static void last_break(void) {
    enum { grown = 1 << 20 };
    if (d13_negative) {  /* No room for data: the break does not move. */
        const struct last_limit none = {0, 0};
        last_done(SYS(setrlimit, 2, &none, 0, 0, 0, 0));
    }
    (void)SYS(brk, 0, 0, 0, 0, 0, 0);
    const long base = SYS(brk, 0, 0, 0, 0, 0, 0);
    const long got = SYS(brk, base + grown, 0, 0, 0, 0, 0);
    REC(brk, 900, got == base + grown);
    volatile uint64_t *heap = got == base + grown ? (volatile uint64_t *)(((uintptr_t)base + 7) & ~7UL) : (volatile uint64_t *)last_page;
    const unsigned long last = got == base + grown ? grown / 8 - 2 : 1;
    REC(brk, 901, heap[0] | heap[last]);
    heap[0] = 3;
    heap[last] = 4;
    REC(brk, 902, heap[0] + 16 * heap[last]);
    /* It stays: the translator's own allocator may be using the same break. */
}

static void last_advice(void) {
    const unsigned long page = b4_pagesize();
    /* One page alone between two others that cannot be read: too small for a huge page. */
    unsigned char *single = last_pages(3);
    last_done(SYS(mprotect, single, page, 0, 0, 0, 0));
    last_done(SYS(mprotect, single + 2 * page, page, 0, 0, 0, 0));
    REC(madvise, 900, SYS(madvise, single + page, page, 25, 0, 0, 0));
    volatile unsigned char *p = last_pages(3);
    p[0] = 9;
    if (!d13_negative) last_done(SYS(mlock, p, page, 0, 0, 0, 0));
    REC(madvise, 901, last_drop((const void *)p));
    p[0] = 9;
    REC(madvise, 902, SYS(madvise, p, page, 24, 0, 0, 0));
    REC(madvise, 903, p[0]);
    volatile unsigned char *shared = b4_mapping(SYS(mmap, 0, 2 * page, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    shared[0] = shared[page] = 7;
    REC(madvise, 904, SYS(madvise, shared, page, 9, 0, 0, 0));
    REC(madvise, 905, shared[0] + 16 * shared[page]);
    REC(madvise, 906, SYS(madvise, p, page, 9, 0, 0, 0));
    REC(madvise, 907, SYS(madvise, p, page, 99, 0, 0, 0));
    REC(madvise, 908, SYS(madvise, p + 1, page, 0, 0, 0, 0));
    last_done(SYS(munmap, p + page, page, 0, 0, 0, 0));
    REC(madvise, 909, SYS(madvise, p, 3 * page, 4, 0, 0, 0));
    last_done(SYS(munlock, p, page, 0, 0, 0, 0));
    REC(madvise, 910, SYS(madvise, p, 3 * page, 4, 0, 0, 0));
    /* The same through a descriptor of the own process. */
    const long own = SYS(pidfd_open, SYS(getpid, 0, 0, 0, 0, 0, 0), 0, 0, 0, 0, 0);
    if (own < 0) finish(221);
    p[0] = 6;
    struct last_iovec part = {(void *)p, page};
    REC(process_madvise, 900, SYS(process_madvise, own, &part, 1, 20, 0, 0) == (long)page);
    REC(process_madvise, 901, p[0]);
    REC(process_madvise, 902, SYS(process_madvise, own, &part, 1, 20, 1, 0));
    REC(process_madvise, 903, SYS(process_madvise, -1, &part, 1, 20, 0, 0));
    close_fd(own);
    /* Which pages are there. */
    unsigned char resident[2] = {8, 8};
    unsigned char *q = last_pages(2);
    REC(mincore, 900, SYS(mincore, q, 2 * page, resident, 0, 0, 0));
    REC(mincore, 901, resident[0] | resident[1]);
    ((volatile unsigned char *)q)[page] = 1;
    last_done(SYS(mincore, q, 2 * page, resident, 0, 0, 0));
    REC(mincore, 902, (resident[0] & 1) + 2 * (resident[1] & 1));
    REC(mincore, 903, SYS(mincore, q + 1, page, resident, 0, 0, 0));
    REC(mincore, 904, SYS(mincore, q, page, BADPTR, 0, 0, 0));
}

/* Lock what comes from now on, for exactly one new page. */
static long last_lock_future(long flags) {
    const long rc = SYS(mlockall, flags, 0, 0, 0, 0, 0);
    const long p = SYS(mmap, 0, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const long dropped = SYS(madvise, p, 4096, 4, 0, 0, 0);
    const long undone = SYS(munlockall, 0, 0, 0, 0, 0, 0);
    const long after = SYS(madvise, p, 4096, 4, 0, 0, 0);
    if (p < 0) finish(222);
    return -rc + 100 * -dropped + 10000 * -undone + 1000000 * -after;
}

static void last_locked_pages(void) {
    const unsigned long page = b4_pagesize();
    if (page != 4096) finish(223);
    unsigned char *p = last_pages(2);
    REC(mlock, 900, SYS(mlock, p + page, d13_negative ? 0 : page, 0, 0, 0, 0));
    REC(mlock, 901, last_drop(p + page));
    REC(mlock, 902, last_drop(p));
    last_done(SYS(mlock, p, page, 0, 0, 0, 0));
    REC(munlock, 900, SYS(munlock, p, 2 * page, 0, 0, 0, 0));
    REC(munlock, 901, last_drop(p));
    REC(munlock, 902, last_drop(p + page));
    REC(mlock2, 900, SYS(mlock2, p, page, 1, 0, 0, 0));
    REC(mlock2, 901, last_drop(p));
    REC(mlock2, 902, last_drop(p + page));
    REC(mlock2, 903, SYS(mlock2, p, page, 2, 0, 0, 0));
    REC(munlockall, 900, SYS(munlockall, 0, 0, 0, 0, 0, 0));
    REC(munlockall, 901, last_drop(p));
    REC(mlockall, 900, last_lock_future(0));
    REC(mlockall, 901, last_lock_future(8));
    REC(mlockall, 902, last_lock_future(4));
    REC(mlockall, 903, last_lock_future(2 | 4));
}

static void last_mapping_forms(void) {
    const unsigned long page = b4_pagesize();
    enum { private_anonymous = MAP_PRIVATE | MAP_ANONYMOUS };
    long fd = open_file();
    const long plain = SYS(mmap, 0, page, 1, d13_negative ? private_anonymous : MAP_ANONYMOUS, -1, 0);
    REC(mmap, 900, plain > 0 ? 1 : plain);
    REC(mmap, 901, SYS(mmap, 0, page, 1, MAP_PRIVATE, -1, 0));
    REC(mmap, 902, SYS(mmap, 0, page, 3, MAP_SHARED, fd, 0));
    REC(mmap, 903, SYS(mmap, last_page + 8, page, 3, private_anonymous | MAP_FIXED, -1, 0));
    REC(mmap, 904, SYS(mmap, 0, 1UL << 62, 3, private_anonymous, -1, 0));
    REC(mmap, 905, SYS(mmap, 0, page, 1, 3 | 0x200000, fd, 0));
    close_fd(fd);
    /* More ways to ask for the same thing: not reserved, a stack that grows, a
     * thread's stack, present at once, locked. */
    static const int extra[] = {0x4000, 0x100, 0x20000, 0x8000, 0x2000, 0x18000};
    unsigned good = 0, present = 0, locked = 0;
    for (unsigned i = 0; i < 6; ++i) {
        volatile unsigned char *p = b4_mapping(SYS(mmap, 0, page, 3, private_anonymous | extra[i], -1, 0));
        unsigned char resident = 0;
        last_done(SYS(mincore, p, page, &resident, 0, 0, 0));
        present |= (unsigned)(resident & 1) << i;
        locked |= (unsigned)(last_drop((const void *)p) == -22) << i;
        good += p[page - 1] == 0;
        p[0] = (unsigned char)(i + 1);
        good += p[0] == i + 1;
        last_done(SYS(munmap, p, page, 0, 0, 0, 0));
    }
    REC(mmap, 906, good);
    REC(mmap, 907, present & 25);
    REC(mmap, 908, locked);
}

static void last_protection_forms(void) {
    const unsigned long page = b4_pagesize();
    unsigned char *p = last_pages(3);
    REC(mprotect, 900, SYS(mprotect, p, page, d13_negative ? 3 : 0x100, 0, 0, 0));
    REC(mprotect, 901, SYS(mprotect, p, page, 0x03000001, 0, 0, 0));
    REC(mprotect, 902, ((volatile unsigned char *)p)[0]);
    REC(mremap, 902, SYS(mremap, p + 8, page, 2 * page, MREMAP_MAYMOVE, 0, 0));
    REC(mremap, 903, SYS(mremap, p, page, 2 * page, 8, 0, 0));
    REC(mremap, 904, SYS(mremap, p, page, page, MREMAP_FIXED, p + 2 * page, 0));
    REC(mremap, 905, SYS(mremap, p, 2 * page, 2 * page, MREMAP_MAYMOVE | MREMAP_FIXED, p + page, 0));
    REC(mremap, 906, SYS(mremap, p, 0, page, MREMAP_MAYMOVE, 0, 0));
    /* One end of the range has another protection than the other. */
    last_done(SYS(mprotect, p + page, page, 1, 0, 0, 0));
    REC(mremap, 900, SYS(mremap, p, 2 * page, 4 * page, MREMAP_MAYMOVE, 0, 0));
    last_done(SYS(mprotect, p + page, page, 5, 0, 0, 0));
    REC(mremap, 901, SYS(mremap, p, 2 * page, 4 * page, MREMAP_MAYMOVE, 0, 0));
    last_done(SYS(munmap, p, 3 * page, 0, 0, 0, 0));
    REC(mremap, 907, SYS(mremap, p, page, 2 * page, MREMAP_MAYMOVE, 0, 0));
    /* A length of zero makes a second view of a shared mapping. */
    volatile unsigned char *first = b4_mapping(SYS(mmap, 0, page, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    first[0] = 5;
    volatile unsigned char *second = b4_mapping(SYS(mremap, first, 0, page, MREMAP_MAYMOVE, 0, 0));
    REC(mremap, 908, second != first && second[0] == 5);
    second[1] = 6;
    REC(mremap, 909, first[1]);
    long fd = get_rw_file();
    volatile unsigned char *file = b4_mapping(SYS(mmap, 0, page, 3, MAP_SHARED, fd, 0));
    file[0] = 'Z';
    REC(msync, 900, SYS(msync, file, page, 1, 0, 0, 0));
    REC(msync, 901, last_file_word(fd, 0) & 255);
    REC(msync, 902, SYS(msync, file, page, 5, 0, 0, 0));
    REC(msync, 903, SYS(msync, file + 1, page, 1, 0, 0, 0));
    last_done(SYS(munmap, file, page, 0, 0, 0, 0));
    REC(msync, 904, SYS(msync, file, page, 1, 0, 0, 0));
    close_fd(fd);
}

static void last_high_half(void) {
    /* The third and fourth gigabyte hold the code that the translator makes. It
     * does not let a program put anything there, on purpose. ARM Linux does. */
    const unsigned long page = b4_pagesize();
    const long place = 0xa0000000;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char *own = last_pages(1);
    ((volatile unsigned char *)own)[0] = 42;
    long got = SYS(mmap, place, page, 3, flags | MAP_FIXED, -1, 0);
    REC(mmap, 900, got == place ? 1 : got);
    got = SYS(mmap, place + (d13_negative ? 1 : (long)page), page, 3, flags | MAP_FIXED_NOREPLACE, -1, 0);
    REC(mmap, 901, got == place + (long)page ? 1 : got);
    REC(mprotect, 900, SYS(mprotect, place, page, 1, 0, 0, 0));
    REC(munmap, 900, SYS(munmap, place, page, 0, 0, 0, 0));
    got = SYS(mremap, own, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, place, 0);
    REC(mremap, 900, got == place ? 1 : got);
    REC(mremap, 901, got == place ? *(volatile unsigned char *)place : ((volatile unsigned char *)own)[0]);
}

/* One line of the own list of mappings: "low-high perms ...". */
struct last_mapping { unsigned long low, high; uint32_t permissions; };
static struct last_mapping last_find(long fd, unsigned long target) {
    struct last_mapping found = {0, 0, 0};
    static char chunk[4096];
    static char line[64];
    unsigned used = 0;
    long got;
    while ((got = SYS(read, fd, chunk, sizeof(chunk), 0, 0, 0)) > 0)
        for (long i = 0; i < got; ++i) {
            if (chunk[i] != '\n') {
                if (used + 1 < sizeof(line)) line[used++] = chunk[i];
                continue;
            }
            line[used] = 0;
            used = 0;
            const char *p = line;
            unsigned long low, high;
            if (d13_hex(&p, &low) && *p++ == '-' && d13_hex(&p, &high) && *p++ == ' ' && target >= low && target < high) {
                found.low = low;
                found.high = high;
                found.permissions = (uint32_t)little_value((const unsigned char *)p, 4);
            }
        }
    return found;
}
static struct last_mapping last_mapping_of(const volatile void *target) {
    long fd = SYS(openat, AT_FDCWD, "/proc/self/maps", O_RDONLY | O_CLOEXEC, 0, 0, 0);
    if (fd < 0) finish(224);
    const struct last_mapping found = last_find(fd, (uintptr_t)target);
    close_fd(fd);
    return found;
}

static volatile uintptr_t last_fault_address;
static volatile int last_fault_code;
static void last_skip_call(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    (void)sig;
    last_fault_address = (uintptr_t)info->si_addr;
    last_fault_code = info->si_code;
    ctx->uc_mcontext.pc = ctx->uc_mcontext.regs[30];
    ctx->uc_mcontext.regs[0] = 7;
}

static void last_executable_pages(void) {
    /* "r-xp" and "r--p" as numbers. */
    const uint32_t runs = 0x70782d72, reads = 0x702d2d72;
    const unsigned long page = b4_pagesize();
    clear_mask();
    install_b3_action(SIGSEGV, (uintptr_t)last_skip_call, SA_SIGINFO, 0);
    unsigned char *p = last_pages(3);
    b4_make_return(p, 41);
    const b4_return_fn f = (b4_return_fn)(uintptr_t)p;
    last_done(SYS(mprotect, p, 3 * page, 5, 0, 0, 0));
    REC(mprotect, 900, f());
    if (!d13_negative) last_done(SYS(mprotect, p, page, 1, 0, 0, 0));
    REC(mprotect, 902, f());
    REC(mprotect, 903, last_fault_address == (uintptr_t)p);
    REC(mprotect, 904, last_fault_code);
    REC(mprotect, 905, SYS(mprotect, p, page, 5, 0, 0, 0));
    REC(mprotect, 906, f());
    REC(openat, 900, last_mapping_of(p).permissions == runs);
    /* The host maps all three pages alike. The list has to show three pieces. */
    last_done(SYS(mprotect, p + page, page, 1, 0, 0, 0));
    const struct last_mapping before = last_mapping_of(p), middle = last_mapping_of(p + page), after = last_mapping_of(p + 2 * page);
    REC(openat, 901, before.permissions == runs && before.high == (uintptr_t)p + page);
    REC(openat, 902, middle.permissions == reads && middle.low == (uintptr_t)p + page && middle.high == (uintptr_t)p + 2 * page);
    REC(openat, 903, after.permissions == runs && after.low == (uintptr_t)p + 2 * page);
}

static long last_maps;
static volatile unsigned last_maps_good;
static void last_maps_handler(int sig) {
    static struct stat seen;
    (void)sig;
    seen.st_size = -1;
    last_maps_good = SYS(fstat, last_maps, &seen, 0, 0, 0, 0) == 0 && seen.st_size == 0;
    last_maps_good += 2 * (last_mapping_of(last_page).low != 0);
    last_maps_good += 4 * (SYS(close, last_maps, 0, 0, 0, 0, 0) == 0);
}

static void last_maps_descriptor(void) {
    static struct stat held, named;
    last_maps = SYS(openat, AT_FDCWD, d13_negative ? "fixture" : "/proc/self/maps", O_RDONLY, 0, 0, 0);
    if (last_maps < 0) finish(224);
    REC(fstat, 900, SYS(fstat, last_maps, &held, 0, 0, 0, 0));
    REC(fstat, 901, held.st_mode);
    REC(fstat, 902, held.st_size);
    last_done(SYS(newfstatat, AT_FDCWD, "/proc/self/maps", &named, 0, 0, 0));
    REC(fstat, 903, held.st_dev == named.st_dev && held.st_ino == named.st_ino);
    REC(fstat, 904, held.st_uid == named.st_uid && held.st_gid == named.st_gid && held.st_nlink == named.st_nlink);
    REC(fstat, 905, held.st_rdev == named.st_rdev && held.st_blksize == named.st_blksize && held.st_blocks == named.st_blocks);
    REC(fstat, 906, SYS(fstat, last_maps, BADPTR, 0, 0, 0, 0));
    /* The child's signal handler looks at the descriptor, opens another one and
     * closes the first. The number is then an ordinary file's, only there. */
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)last_maps_handler, 0, 0);
    const long child = last_fork(0);
    if (child == 0) {
        last_raise(SIGUSR1);
        long file = open_file();
        if (file != last_maps && SYS(dup3, file, last_maps, 0, 0, 0, 0) != last_maps) finish(225);
        last_done(SYS(fstat, last_maps, &held, 0, 0, 0, 0));
        finish(80 + last_maps_good + 8 * (held.st_size == 8));
    }
    const long status = last_wait(child);
    REC(openat, 900, status);
    last_done(SYS(fstat, last_maps, &held, 0, 0, 0, 0));
    REC(fstat, 907, held.st_size);
    REC(close, 900, SYS(close, last_maps, 0, 0, 0, 0, 0));
    last_maps = open_file();
    last_done(SYS(fstat, last_maps, &held, 0, 0, 0, 0));
    REC(close, 901, held.st_size);
}

static void last_membarrier(void) {
    if (d13_negative) last_done(SYS(membarrier, 16, 0, 0, 0, 0, 0));
    REC(membarrier, 900, SYS(membarrier, 8, 0, 0, 0, 0, 0));
    REC(membarrier, 901, SYS(membarrier, 16, 0, 0, 0, 0, 0));
    REC(membarrier, 902, SYS(membarrier, 8, 0, 0, 0, 0, 0));
    REC(membarrier, 903, SYS(membarrier, 0x40000000, 0, 0, 0, 0, 0));
}

/* Another thread changes the first instruction of a function between NOP and B
 * while this one calls it. Arm allows that for exactly such instructions: every
 * call runs the old or the new one, and after both threads have met only the new
 * one. */
extern long last_spawn(long flags, void *stack, int *parent_tid, long tls, int *child_tid, void (*work)(void));
__asm__(".text\n.balign 4\n.type last_spawn,%function\nlast_spawn:\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\nblr x5\nmov x0,#0\nmov x8,#93\nsvc #0\n1: ret\n"
        ".size last_spawn,.-last_spawn\n");
static volatile uint32_t *last_patched;
static volatile unsigned last_patch_started, last_patch_ended;
static void last_patch_work(void) {
    while (!b4_acquire(&last_patch_started)) yield_guest();
    for (unsigned i = 1; i <= 1001; ++i) {
        last_patched[0] = i & 1 ? UINT32_C(0x14000003) : UINT32_C(0xd503201f);  /* b .+12, nop */
        smc_clean(last_patched, 1);
        smc_invalidate(last_patched, 1);
    }
    b4_release(&last_patch_ended, 1);
}

static void last_patch_while_running(void) {
    last_patched = smc_map(b4_pagesize());
    last_patched[0] = UINT32_C(0xd503201f);
    last_patched[1] = smc_movz(17);
    last_patched[2] = SMC_RET;
    last_patched[3] = smc_movz(d13_negative ? 33 : 29);
    last_patched[4] = SMC_RET;
    smc_publish(last_patched, 5);
    const smc_fn f = smc_function(last_patched);
    REC(mmap, 900, f());
    if (last_spawn(last_thread_flags(), last_stack_top, 0, 0, &last_tid_word, last_patch_work) <= 0) finish(217);
    const unsigned last = d13_negative ? 33 : 29;
    unsigned other = 0;
    for (unsigned i = 0; !b4_acquire(&last_patch_ended); ++i) {
        const unsigned value = f();
        other += value != 17 && value != last;
        if (i == 64) b4_release(&last_patch_started, 1);
    }
    REC(mmap, 901, other);
    last_join();
    smc_isb();
    const struct smc_result r = smc_call(f, SMC_CALLS, last);
    REC(mmap, 902, r.first);
    REC(mmap, 903, r.wrong);
}

/* A program that starts another program, or itself, with the variables of the
 * dynamic linker. The new image has to find each of them as it was given. */
static const char *const last_environment[] = {
    "FIRST=1", "LD_LIBRARY_PATH=/a:/b", "LD_PRELOAD=libnone.so", "LD_DEBUG=none", "LD_CONFIG_FILE=/c", "BERBERIS=x", "LAST=2", 0};

static void last_exec_replacement(const char *arg, const uintptr_t *initial) {
    if (!same_string(arg, "last-replacement")) return;
    const unsigned long argc = initial[0];
    const char *const *argv = (const char *const *)(initial + 1);
    const char *const *env = argv + argc + 1;
    REC(execve, 910, same_string(argv[0], "a-name-of-its-own"));
    static char path[512];
    const long length = SYS(readlinkat, AT_FDCWD, "/proc/self/exe", path, sizeof(path) - 1, 0, 0);
    if (length <= 0) finish(155);
    path[length] = 0;
    REC(execve, 911, length > 13 && same_string(path + length - 13, "/last-image-b"));
    int own = 0;
    REC(execve, 912, s2_image("/proc/self/exe", O_RDONLY, &own));
    unsigned count = 0;
    while (count < 64 && env[count]) ++count;
    REC(execve, 913, count);
    unsigned found = 0;
    for (unsigned i = 0; i < 7; ++i)
        for (unsigned k = 0; k < count; ++k) found |= (unsigned)same_string(env[k], last_environment[i]) << i;
    REC(execve, 914, (found >> 1) & 1);
    REC(execve, 915, (found >> 2) & 1);
    REC(execve, 916, (found >> 3) & 1);
    REC(execve, 917, (found >> 4) & 1);
    REC(execve, 918, found);
    finish(53);
}

static void last_exec_environment(void) {
    const char *const arguments[] = {"a-name-of-its-own", "last-replacement", 0};
    const char *const less[] = {"FIRST=1", "LD_LIBRARY_PATH=/other", 0};
    (void)SYS(execve, "./last-image-b", arguments, d13_negative ? less : last_environment, 0, 0, 0);
    finish(155);
}

static void last_exec_bad_pointers(void) {
    static const char *const arguments[] = {"x", 0};
    REC(execve, 900, SYS(execve, d13_negative ? (long)"./absent" : BADPTR, arguments, 0, 0, 0, 0));
    REC(execve, 901, SYS(execve, "./last-image-b", 8, 0, 0, 0, 0));
}

static void last_exec_bad_environment(void) {
    static const char *const arguments[] = {"x", 0};
    REC(execve, 900, SYS(execve, d13_negative ? "./absent" : "./last-image-b", arguments, d13_negative ? 0 : 8, 0, 0, 0));
}
