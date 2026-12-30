/* SPDX-License-Identifier: Apache-2.0 */
/* Ordinary just-in-time compiler behavior: this probe generates tiny functions
 * in memory it allocated itself, rewrites them, performs the architected cache
 * maintenance and calls them again. No other code or data is modified.
 *
 * The earlier rewrite cases call mprotect around the change, and the product
 * drops the translations of the whole page there. Here the page is readable,
 * writable and executable from the start. Between a rewrite and the calls that
 * follow it there is no system call at all, except where a case is about one
 * (munmap/mmap) or records its own steps with write(1), which changes no
 * mapping. So DC CVAU / IC IVAU alone have to make the new code visible. */
#define SMC_WARM_CALLS 65536u
#define SMC_CALLS 128u
#define SMC_LOOP_CALLS 2048u
#define SMC_LOOP_STEPS 64u
#define SMC_FOLLOW_ROUNDS 32u
#define SMC_FOLLOW_CALLS 64u
#define SMC_GATES 2u
/* Far below any address the kernel picks itself: nothing else in the process
 * can move into the hole between munmap and the next mmap. */
#define SMC_REMAP_ADDRESS INT64_C(0x2000000000)
/* The file rounds use an address where nothing ran before, so that a line of
 * the map for it can only be a translation of the file's own code. */
#define SMC_REMAP_FILE_ADDRESS INT64_C(0x2000100000)
#define SMC_RET UINT32_C(0xd65f03c0)

typedef unsigned (*smc_fn)(void);
typedef uint64_t (*smc_loop_fn)(uint64_t);
struct smc_result { uint64_t first, sum, wrong; };

static uint32_t smc_movz(unsigned value) {      /* movz w0, #value */
    return UINT32_C(0x52800000) | (value << 5);
}
static uint32_t smc_movk_high(unsigned value) { /* movk w0, #value, lsl #16 */
    return UINT32_C(0x72a00000) | (value << 5);
}
static uint32_t smc_add(unsigned value) {       /* add w0, w0, #value */
    return UINT32_C(0x11000000) | (value << 10);
}
static uint32_t smc_add_x2(unsigned value) {    /* add x2, x2, #value */
    return UINT32_C(0x91000042) | (value << 10);
}

static uint64_t smc_cache_type(void) {
    uint64_t value;
    __asm__ volatile ("mrs %0, ctr_el0" : "=r"(value));
    return value;
}
static uintptr_t smc_instruction_line(void) {
    return (uintptr_t)4 << (smc_cache_type() & 15);
}
static uintptr_t smc_data_line(void) {
    return (uintptr_t)4 << ((smc_cache_type() >> 16) & 15);
}

/* The four steps of the architected sequence, for every line of the words. */
static void smc_clean(const volatile uint32_t *first, unsigned words) {
    const uintptr_t line = smc_data_line(), end = (uintptr_t)(first + words);
    for (uintptr_t p = (uintptr_t)first & ~(line - 1); p < end; p += line)
        __asm__ volatile ("dc cvau, %0" :: "r"(p) : "memory");
    __asm__ volatile ("dsb ish" ::: "memory");
}
static void smc_invalidate(const volatile uint32_t *first, unsigned words) {
    const uintptr_t line = smc_instruction_line(), end = (uintptr_t)(first + words);
    for (uintptr_t p = (uintptr_t)first & ~(line - 1); p < end; p += line)
        __asm__ volatile ("ic ivau, %0" :: "r"(p) : "memory");
    __asm__ volatile ("dsb ish" ::: "memory");
}
static void smc_isb(void) {
    __asm__ volatile ("isb" ::: "memory");
}
static void smc_publish(const volatile uint32_t *first, unsigned words) {
    smc_clean(first, words);
    smc_invalidate(first, words);
    smc_isb();
}

static volatile uint32_t *smc_map(unsigned long page) {
    unsigned char *p = b4_mapping(b4_anon(page, PROT_READ | PROT_WRITE | PROT_EXEC));
    REC(mmap, 500, (uintptr_t)p & (page - 1));
    return (volatile uint32_t *)(void *)p;
}
static smc_fn smc_function(const volatile uint32_t *entry) {
    return (smc_fn)(uintptr_t)entry;
}

/* The first call is the very next thing after the caller's last step. */
static struct smc_result smc_call(smc_fn f, unsigned calls, unsigned expected) {
    struct smc_result r = {0, 0, 0};
    r.first = f();
    for (unsigned i = 0; i < calls; ++i) {
        const unsigned value = f();
        r.sum += value;
        r.wrong += value != expected;
    }
    return r;
}
static struct smc_result smc_loop_call(smc_loop_fn f, unsigned calls, uint64_t expected) {
    struct smc_result r = {0, 0, 0};
    r.first = f(SMC_LOOP_STEPS);
    for (unsigned i = 0; i < calls; ++i) {
        const uint64_t value = f(SMC_LOOP_STEPS);
        r.sum += value;
        r.wrong += value != expected;
    }
    return r;
}
static void smc_record_warm(unsigned thread, unsigned round, struct smc_result r) {
    REC_T(mmap, 502, thread, round, r.first);
    REC_T(mmap, 503, thread, round, r.sum);
    REC_T(mmap, 504, thread, round, r.wrong);
}
static void smc_record_new(unsigned thread, unsigned round, struct smc_result r) {
    REC_T(mmap, 520, thread, round, r.first);
    REC_T(mmap, 521, thread, round, r.sum);
    REC_T(mmap, 522, thread, round, r.wrong);
}

/* Name the exact words that are hot now, then stand still. The harness proves
 * that a translation of the mode's own tier is installed for all of them, and
 * for a second gate that it is newer than the first, before it answers. */
static void smc_gate(unsigned gate, const volatile uint32_t *first, unsigned words) {
    static const char *const partial[SMC_GATES] = {"smc-ready-1.tmp", "smc-ready-2.tmp"};
    static const char *const ready[SMC_GATES] = {"smc-ready-1", "smc-ready-2"};
    static const char *const go[SMC_GATES] = {"smc-go-1", "smc-go-2"};
    const uint64_t marker[2] = {(uintptr_t)first, 4 * (uint64_t)words};
    long fd = SYS(openat, AT_FDCWD, partial[gate], O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    if (fd < 0 || SYS(write, fd, marker, sizeof(marker), 0, 0, 0) != (long)sizeof(marker))
        finish(180);
    close_fd(fd);
    if (SYS(renameat, AT_FDCWD, partial[gate], AT_FDCWD, ready[gate], 0, 0) != 0)
        finish(180);
    const struct __kernel_timespec pause = {0, 1000000};
    for (unsigned i = 0; i < 90000; ++i) {
        fd = SYS(openat, AT_FDCWD, go[gate], O_RDONLY, 0, 0, 0);
        if (fd >= 0) {
            unsigned char reply = 0;
            const long got = SYS(read, fd, &reply, 1, 0, 0, 0);
            close_fd(fd);
            REC_T(mmap, 510, 0, gate + 1, reply);
            REC_T(mmap, 511, 0, gate + 1, (uintptr_t)first);
            if (got != 1 || reply != 'K') finish(180);
            return;
        }
        if (fd != -2) finish(180);
        (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
    }
    finish(180);
}

/* 1. The whole function is replaced; only IC IVAU can make that visible. */
static void check_smc_ivau_only(void) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code = smc_map(page);
    const smc_fn f = smc_function(code);
    code[0] = smc_movz(17);
    code[1] = SMC_RET;
    smc_publish(code, 2);
    smc_record_warm(0, 0, smc_call(f, SMC_WARM_CALLS, 17));
    smc_gate(0, code, 2);
    code[0] = smc_movz(23);
    code[1] = smc_add(6);
    code[2] = SMC_RET;
    smc_publish(code, 3);
    const struct smc_result r = smc_call(f, SMC_CALLS, 29);
    smc_record_new(0, 0, r);
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* 2. The first word is the last of one cache line, the rest is in the next.
 * Every changed line is maintained. Rounds 2 and 3 change (and maintain) one
 * line only: the unchanged line needs nothing. Changing both and maintaining
 * one is not guaranteed by the architecture and is not done. */
static void check_smc_cross_line(void) {
    const unsigned long page = b4_pagesize();
    const uintptr_t line = smc_instruction_line();
    volatile uint32_t *code = smc_map(page);
    if (line < 16 || line > page / 2) finish(181);
    volatile uint32_t *entry = code + line / 4 - 1;
    const smc_fn f = smc_function(entry);
    REC(mmap, 507, (((uintptr_t)entry ^ (uintptr_t)(entry + 1)) & ~(line - 1)) != 0);
    entry[0] = smc_movz(17);
    entry[1] = smc_movk_high(1);
    entry[2] = SMC_RET;
    smc_publish(entry, 3);
    smc_record_warm(0, 0, smc_call(f, SMC_WARM_CALLS, 0x10011));
    smc_gate(0, entry, 3);
    entry[0] = smc_movz(23);
    entry[1] = smc_movk_high(2);
    smc_publish(entry, 2);
    struct smc_result r = smc_call(f, SMC_CALLS, 0x20017);
    smc_record_new(0, 1, r);
    entry[1] = smc_movk_high(3);
    smc_publish(entry + 1, 1);
    r = smc_call(f, SMC_CALLS, 0x30017);
    smc_record_new(0, 2, r);
    entry[0] = smc_movz(29);
    smc_publish(entry, 1);
    r = smc_call(f, SMC_CALLS, 0x3001d);
    smc_record_new(0, 3, r);
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* 3. One instruction gets another immediate, everything else stays. */
static void check_smc_one_immediate(void) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code = smc_map(page);
    const smc_fn f = smc_function(code);
    code[0] = smc_movz(5);
    code[1] = smc_add(3);
    code[2] = smc_add(100);
    code[3] = SMC_RET;
    smc_publish(code, 4);
    smc_record_warm(0, 0, smc_call(f, SMC_WARM_CALLS, 108));
    smc_gate(0, code, 4);
    code[1] = smc_add(1000);
    smc_publish(code + 1, 1);
    const struct smc_result r = smc_call(f, SMC_CALLS, 1105);
    smc_record_new(0, 0, r);
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* 4. The changed instruction is in the body of a loop that is already hot. The
 * loop gets hot again with the new body, and the second gate wants a new
 * translation of it. Then that one has to go as well. */
static void check_smc_hot_loop(void) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code = smc_map(page);
    const smc_loop_fn f = (smc_loop_fn)(uintptr_t)code;
    code[0] = UINT32_C(0xd2800002);  /* movz x2, #0 */
    code[1] = smc_add_x2(3);         /* 1: add x2, x2, #3 */
    code[2] = UINT32_C(0xf1000400);  /* subs x0, x0, #1 */
    code[3] = UINT32_C(0x54ffffc1);  /* b.ne 1b */
    code[4] = UINT32_C(0xaa0203e0);  /* mov x0, x2 */
    code[5] = SMC_RET;
    smc_publish(code, 6);
    smc_record_warm(0, 0, smc_loop_call(f, SMC_LOOP_CALLS, 3 * SMC_LOOP_STEPS));
    smc_gate(0, code + 1, 3);
    code[1] = smc_add_x2(7);
    smc_publish(code + 1, 1);
    struct smc_result r = smc_loop_call(f, SMC_LOOP_CALLS, 7 * SMC_LOOP_STEPS);
    smc_record_new(0, 1, r);
    smc_gate(1, code + 1, 3);
    code[1] = smc_add_x2(11);
    smc_publish(code + 1, 1);
    r = smc_loop_call(f, SMC_CALLS, 11 * SMC_LOOP_STEPS);
    smc_record_new(0, 2, r);
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* One raw worker without libc. CLONE_PARENT_SETTID and CLONE_CHILD_CLEARTID on
 * one word and no CLONE_CHILD_SETTID are the flags of glibc's pthread_create;
 * pthread_join waits for that word in the same way as smc_join. */
enum smc_worker_kind { SMC_FOLLOW, SMC_REWRITE };
static _Alignas(16) unsigned char smc_stack[65536];
static struct clone_args smc_clone_args;
static int smc_tid;
static enum smc_worker_kind smc_kind;
static volatile uint32_t *smc_code;
static volatile unsigned smc_start, smc_warmed, smc_prepare, smc_parked, smc_published, smc_done;
extern long spawn_smc_worker(long, void *, int *, long, int *);
extern long spawn_smc_worker3(struct clone_args *, unsigned long);

/* Sleep between looks while nothing is measured; both waits are bounded. */
static void smc_wait(volatile unsigned *word, unsigned value) {
    const struct __kernel_timespec pause = {0, 1000000};
    for (unsigned i = 0; i < 150000; ++i) {
        if (b4_acquire(word) == value) return;
        (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
    }
    finish(183);
}
/* No system call from here to the measured call. */
static void smc_spin(volatile unsigned *word, unsigned value) {
    for (uint64_t i = 0; i < UINT64_C(4000000000); ++i) {
        if (b4_acquire(word) == value) return;
        __asm__ volatile ("yield");
    }
    finish(184);
}

static void smc_spawn(enum smc_worker_kind kind, volatile uint32_t *code, int use_clone3) {
    const long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                       CLONE_SYSVSEM | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    smc_kind = kind;
    smc_code = code;
    smc_tid = -88;
    long tid;
    if (use_clone3) {
        smc_clone_args.flags = (uint64_t)flags;
        smc_clone_args.parent_tid = (uintptr_t)&smc_tid;
        smc_clone_args.child_tid = (uintptr_t)&smc_tid;
        smc_clone_args.stack = (uintptr_t)smc_stack;
        smc_clone_args.stack_size = sizeof(smc_stack);
        tid = spawn_smc_worker3(&smc_clone_args, sizeof(smc_clone_args));
    } else {
        tid = spawn_smc_worker(flags, smc_stack + sizeof(smc_stack), &smc_tid, 0, &smc_tid);
    }
    /* The worker waits for smc_start, so these come before all its records. */
    record(use_clone3 ? __NR_clone3 : __NR_clone, 530, tid);
    record(use_clone3 ? __NR_clone3 : __NR_clone, 531, __atomic_load_n(&smc_tid, __ATOMIC_ACQUIRE));
    if (tid <= 0) finish(182);
    b4_release(&smc_start, 1);
}

/* Unbounded on purpose, like pthread_join: a lost wake-up must not be hidden by
 * a poll. The harness ends the case after its own short deadline. */
static void smc_join(void) {
    int current;
    while ((current = __atomic_load_n(&smc_tid, __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &smc_tid, FUTEX_WAIT, current, 0, 0, 0);
    REC(exit, 532, current);
}

/* 5. This thread has run the function hot. It is parked, runs none of the code,
 * while the other one rewrites it, then sees the publication, does its own ISB
 * and calls. */
static void smc_follow(void) {
    const smc_fn f = smc_function(smc_code);
    smc_record_warm(1, 0, smc_call(f, SMC_WARM_CALLS, 17));
    b4_release(&smc_warmed, 1);
    for (unsigned round = 1; round <= SMC_FOLLOW_ROUNDS; ++round) {
        smc_wait(&smc_prepare, round);
        b4_release(&smc_parked, round);
        smc_spin(&smc_published, round);
        smc_isb();
        const struct smc_result r = smc_call(f, SMC_FOLLOW_CALLS, 100 + round);
        smc_record_new(1, round, r);
        b4_release(&smc_done, round);
    }
}
static void check_smc_other_thread(void) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code = smc_map(page);
    code[0] = smc_movz(17);
    code[1] = SMC_RET;
    smc_publish(code, 2);
    smc_spawn(SMC_FOLLOW, code, 0);
    smc_wait(&smc_warmed, 1);
    smc_gate(0, code, 2);
    for (unsigned round = 1; round <= SMC_FOLLOW_ROUNDS; ++round) {
        b4_release(&smc_prepare, round);
        smc_spin(&smc_parked, round);
        code[0] = smc_movz(100 + round);
        smc_publish(code, 1);
        b4_release(&smc_published, round);
        smc_wait(&smc_done, round);
    }
    smc_join();
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* 6. The worker itself rewrites what the main thread has run hot. Every step
 * leaves its own record, so that a stop shows the last one it completed. The
 * write(1) of a record changes no mapping and drops no translation. */
static void smc_rewrite(void) {
    volatile uint32_t *code = smc_code;
    code[0] = smc_movz(23);
    code[1] = smc_add(6);
    code[2] = SMC_RET;
    REC_T(mmap, 531, 1, 0, code[0]);
    smc_clean(code, 3);
    REC_T(mmap, 532, 1, 0, 1);
    smc_invalidate(code, 3);
    REC_T(mmap, 533, 1, 0, 2);
    smc_isb();
    REC_T(mmap, 534, 1, 0, 3);
    REC_T(mmap, 535, 1, 0, smc_function(code)());
    REC_T(exit, 536, 1, 0, 1);
}
static void check_smc_worker(int use_clone3) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code = smc_map(page);
    const smc_fn f = smc_function(code);
    code[0] = smc_movz(17);
    code[1] = SMC_RET;
    smc_publish(code, 2);
    smc_record_warm(0, 0, smc_call(f, SMC_WARM_CALLS, 17));
    smc_gate(0, code, 2);
    smc_spawn(SMC_REWRITE, code, use_clone3);
    smc_join();
    smc_isb();
    const struct smc_result r = smc_call(f, SMC_CALLS, 29);
    smc_record_new(0, 0, r);
    REC(munmap, 500, SYS(munmap, code, page, 0, 0, 0, 0));
}

/* Entered on the new stack from start.S, which then calls exit for this thread. */
void smc_worker(void) {
    smc_wait(&smc_start, 1);
    REC_T(gettid, 530, 1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
    if (smc_kind == SMC_FOLLOW) smc_follow();
    else smc_rewrite();
}

/* 7. Another function at an address that was unmapped in between. Rounds 1 and 2
 * use anonymous memory with the usual maintenance. Rounds 3 and 4 map two
 * different pages of an own file at one other address as read-only code, as
 * dlclose and dlopen do:
 * the probe does no cache maintenance there, so only munmap/mmap can drop what
 * was translated before. */
static volatile uint32_t *smc_map_again(unsigned round, long wanted, unsigned long page,
                                        int prot, int flags, long fd, unsigned long offset) {
    const long at = SYS(mmap, wanted, page, prot,
                        MAP_PRIVATE | MAP_FIXED_NOREPLACE | flags, fd, offset);
    REC_T(mmap, 505, 0, round, at);
    if (at != wanted) finish(185);
    return (volatile uint32_t *)(uintptr_t)at;
}
static void smc_unmap(unsigned round, volatile uint32_t *code, unsigned long page) {
    const long rc = SYS(munmap, code, page, 0, 0, 0, 0);
    REC_T(munmap, 505, 0, round, rc);
    if (rc != 0) finish(185);
}
static void check_smc_remap(void) {
    const unsigned long page = b4_pagesize();
    volatile uint32_t *code =
        smc_map_again(1, SMC_REMAP_ADDRESS, page, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_ANONYMOUS, -1, 0);
    const smc_fn f = smc_function(code);
    code[0] = smc_movz(17);
    code[1] = SMC_RET;
    smc_publish(code, 2);
    smc_record_warm(0, 1, smc_call(f, SMC_WARM_CALLS, 17));
    smc_gate(0, code, 2);
    smc_unmap(1, code, page);
    code = smc_map_again(2, SMC_REMAP_ADDRESS, page, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_ANONYMOUS, -1, 0);
    REC_T(mmap, 506, 0, 2, code[0]);
    code[0] = smc_movz(23);
    code[1] = smc_add(6);
    code[2] = SMC_RET;
    smc_publish(code, 3);
    struct smc_result r = smc_call(f, SMC_CALLS, 29);
    smc_record_new(0, 2, r);
    smc_unmap(2, code, page);

    const uint32_t words[2][2] = {{smc_movz(31), SMC_RET}, {smc_movz(43), SMC_RET}};
    const long fd = SYS(memfd_create, "own-code", 1, 0, 0, 0, 0);
    REC(memfd_create, 500, fd >= 0);
    if (fd < 0) finish(185);
    REC(ftruncate, 500, SYS(ftruncate, fd, 2 * page, 0, 0, 0, 0));
    REC_T(pwrite64, 500, 0, 3, SYS(pwrite64, fd, words[0], sizeof(words[0]), 0, 0, 0));
    REC_T(pwrite64, 500, 0, 4, SYS(pwrite64, fd, words[1], sizeof(words[1]), page, 0, 0));
    code = smc_map_again(3, SMC_REMAP_FILE_ADDRESS, page, PROT_READ | PROT_EXEC, 0, fd, 0);
    const smc_fn g = smc_function(code);
    smc_record_warm(0, 3, smc_call(g, SMC_WARM_CALLS, 31));
    smc_gate(1, code, 2);
    smc_unmap(3, code, page);
    code = smc_map_again(4, SMC_REMAP_FILE_ADDRESS, page, PROT_READ | PROT_EXEC, 0, fd, page);
    r = smc_call(g, SMC_CALLS, 43);
    smc_record_new(0, 4, r);
    smc_unmap(4, code, page);
    close_fd(fd);
}

static void smc_named_case(const char *arg) {
    if (same_string(arg, "smc-ic-ivau-only")) check_smc_ivau_only();
    else if (same_string(arg, "smc-ic-ivau-cross-line")) check_smc_cross_line();
    else if (same_string(arg, "smc-ic-ivau-one-immediate")) check_smc_one_immediate();
    else if (same_string(arg, "smc-ic-ivau-hot-loop")) check_smc_hot_loop();
    else if (same_string(arg, "smc-ic-ivau-other-thread")) check_smc_other_thread();
    else if (same_string(arg, "smc-worker-rewrite")) check_smc_worker(0);
    else if (same_string(arg, "smc-worker-rewrite-clone3")) check_smc_worker(1);
    else if (same_string(arg, "smc-munmap-remap")) check_smc_remap();
    else return;
    finish(EXIT_STATUS);
}
