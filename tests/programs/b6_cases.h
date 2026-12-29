/* SPDX-License-Identifier: Apache-2.0 */
/* Batch 6: warm and score identical ordinary access kernels on owned words.
 * The hosted harness must prove installed heavy code before releasing score. */
#define B6_WORKERS 4
#define B6_WARM_ROUNDS 32768
#define B6_SCORE_ROUNDS 128
#define B6_SB_ORDERED_ROUNDS 16384
#define B6_SB_PLAIN_ROUNDS 2048

typedef uint64_t (*b6_kernel)(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_sb_dmb(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_sb_acqrel(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_sb_plain(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_lb_dmb(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_lb_acqrel(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_store2_dmb(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_store2_acqrel(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_read2_dmb(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_read2_acqrel(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_store1_plain(volatile unsigned *, volatile unsigned *, unsigned);
extern uint64_t b6_store1_acqrel(volatile unsigned *, volatile unsigned *, unsigned);
extern long spawn_b6_worker0(long, void *, int *, long, int *);
extern long spawn_b6_worker1(long, void *, int *, long, int *);
extern long spawn_b6_worker2(long, void *, int *, long, int *);
extern long spawn_b6_worker3(long, void *, int *, long, int *);

static unsigned char b6_stacks[B6_WORKERS][65536] __attribute__((aligned(16)));
static int b6_ptid[B6_WORKERS], b6_ctid[B6_WORKERS];
static volatile unsigned b6_ready[B6_WORKERS] __attribute__((aligned(128)));
static volatile unsigned b6_done[B6_WORKERS] __attribute__((aligned(128)));
volatile unsigned b6_epoch __attribute__((aligned(128)));
volatile unsigned b6_x __attribute__((aligned(128)));
volatile unsigned b6_y __attribute__((aligned(128)));
struct __attribute__((aligned(128))) b6_result_slot { volatile uint64_t value; };
struct b6_result_slot b6_results[B6_WORKERS] __attribute__((aligned(128)));
static enum b5_family b6_family;
static enum b5_primitive b6_primitive;
static unsigned b6_rounds;

static b6_kernel b6_choose(unsigned worker, volatile unsigned **first, volatile unsigned **second) {
    *first = &b6_x;
    *second = &b6_y;
    int dmb = b6_primitive == B5_DMB;
    switch (b6_family) {
      case B5_SB:
      case B5_LB:
        if (worker == 1) { *first = &b6_y; *second = &b6_x; }
        if (b6_family == B5_LB) return dmb ? b6_lb_dmb : b6_lb_acqrel;
        if (b6_primitive == B5_PLAIN) return b6_sb_plain;
        return dmb ? b6_sb_dmb : b6_sb_acqrel;
      case B5_MP:
        if (worker == 0) return dmb ? b6_store2_dmb : b6_store2_acqrel;
        *first = &b6_y; *second = &b6_x;
        return dmb ? b6_read2_dmb : b6_read2_acqrel;
      case B5_IRIW:
        if (worker < 2) {
            if (worker == 1) { *first = &b6_y; *second = &b6_x; }
            return dmb ? b6_store1_plain : b6_store1_acqrel;
        }
        if (worker == 3) { *first = &b6_y; *second = &b6_x; }
        return dmb ? b6_read2_dmb : b6_read2_acqrel;
      default: finish(154);
    }
}

void b6_worker(unsigned worker) {
    volatile unsigned *first, *second;
    b6_kernel kernel = b6_choose(worker, &first, &second);
    /* Each worker warms the exact kernel that it will score, on separate
     * scratch words. The actual return sum and final words are retained. */
    volatile unsigned scratch_x = 1, scratch_y = 1;
    unsigned count = 0;
    uint64_t sum = 0;
    for (; count < B6_WARM_ROUNDS; ++count) sum += kernel(&scratch_x, &scratch_y, 1);
    REC_T(clone, 215, worker+1, 0, count);
    REC_T(clone, 216, worker+1, 0, sum);
    REC_T(clone, 217, worker+1, 0, b5_pair(scratch_x, scratch_y));
    b4_release(&b6_ready[worker], 1);
    for (unsigned round = 1; round <= b6_rounds; ++round) {
        b4_wait_acquire(&b6_epoch, round);
        if (b6_family == B5_SB) {
            /* Bounded fixed scheduling variation before the access pair,
             * equal for all modes and all SB primitives. Not a search for
             * any particular outcome. */
            unsigned delay = ((round + 2*worker) & 3) * 16;
            for (unsigned n = 0; n < delay; ++n) __asm__ volatile ("nop");
        }
        b6_results[worker].value = kernel(first, second, 1);
        b4_release(&b6_done[worker], round);
    }
    REC_T(gettid, 210, worker+1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
}

static long b6_start(unsigned worker) {
    long (*const spawn[B6_WORKERS])(long, void *, int *, long, int *) =
        {spawn_b6_worker0, spawn_b6_worker1, spawn_b6_worker2, spawn_b6_worker3};
    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                 CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                 CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    b6_ptid[worker] = -77;
    b6_ctid[worker] = -88;
    long tid = spawn[worker](flags, b6_stacks[worker] + sizeof(b6_stacks[worker]),
                             &b6_ptid[worker], 0, &b6_ctid[worker]);
    if (tid <= 0) finish(154);
    return tid;
}

static void b6_join(unsigned worker, long tid) {
    int current;
    while ((current = __atomic_load_n(&b6_ctid[worker], __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &b6_ctid[worker], FUTEX_WAIT, current, 0, 0, 0);
    REC_T(clone, 210, worker+1, 0, tid);
    REC_T(clone, 211, worker+1, 0, b6_ptid[worker]);
    REC_T(clone, 212, worker+1, 0, current);
    REC_T(clone, 214, worker+1, 0, b4_acquire(&b6_done[worker]));
}

static void b6_score_gate(void) {
    long fd = SYS(openat, AT_FDCWD, "b6-warm-ready", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    if (fd < 0) finish(154);
    close_fd(fd);
    const struct __kernel_timespec pause = {0, 1000000};
    for (unsigned n = 0; n < 90000; ++n) {
        fd = SYS(openat, AT_FDCWD, "b6-score-go", O_RDONLY | O_CLOEXEC, 0, 0, 0);
        if (fd >= 0) {
            unsigned char code = 0;
            long bytes = SYS(read, fd, &code, 1, 0, 0, 0);
            close_fd(fd);
            REC(clone, 218, code);
            if (bytes != 1 || code != 'K') finish(154);
            return;
        }
        if (fd != -2) finish(154);
        (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
    }
    finish(154);
}

static void check_b6_litmus(enum b5_family family, enum b5_primitive primitive) {
    b6_family = family;
    b6_primitive = primitive;
    b6_rounds = family == B5_SB ? (primitive == B5_PLAIN ? B6_SB_PLAIN_ROUNDS : B6_SB_ORDERED_ROUNDS)
                              : B6_SCORE_ROUNDS;
    unsigned workers = family == B5_IRIW ? 4 : 2;
    long tids[B6_WORKERS];
    for (unsigned worker = 0; worker < workers; ++worker)
        tids[worker] = b6_start(worker);
    for (unsigned worker = 0; worker < workers; ++worker) {
        b4_wait_acquire(&b6_ready[worker], 1);
        REC_T(clone, 213, worker+1, 0, b4_acquire(&b6_ready[worker]));
    }
    b6_score_gate();
    for (unsigned round = 1; round <= b6_rounds; ++round) {
        b6_x = b6_y = 0;
        for (unsigned worker = 0; worker < workers; ++worker)
            b6_results[worker].value = UINT64_MAX;
        b4_release(&b6_epoch, round);
        for (unsigned worker = 0; worker < workers; ++worker)
            b4_wait_acquire(&b6_done[worker], round);
        uint64_t pair;
        if (family == B5_LB || family == B5_SB) {
            uint64_t a = b6_results[0].value, b = b6_results[1].value;
            pair = b5_pair((unsigned)a, (unsigned)b);
            REC_T(clone, 203, 0, round, b5_pair((unsigned)(a >> 32), (unsigned)(b >> 32)));
        } else {
            pair = b6_results[family == B5_IRIW ? 2 : 1].value;
            REC_T(clone, 204, 0, round, b6_results[0].value);
            if (family == B5_IRIW) {
                REC_T(clone, 205, 0, round, b6_results[1].value);
                REC_T(clone, 201, 0, round, b6_results[3].value);
            }
        }
        REC_T(clone, 200, 0, round, pair);
        REC_T(clone, 202, 0, round, b5_pair(b6_x, b6_y));
    }
    for (unsigned worker = 0; worker < workers; ++worker)
        b6_join(worker, tids[worker]);
    finish(EXIT_STATUS);
}

static void b6_named_case(const char *arg) {
    if (same_string(arg, "litmus-lb-dmb-warmed")) check_b6_litmus(B5_LB, B5_DMB);
    if (same_string(arg, "litmus-lb-ldar-stlr-warmed")) check_b6_litmus(B5_LB, B5_ACQREL);
    if (same_string(arg, "litmus-mp-dmb-warmed")) check_b6_litmus(B5_MP, B5_DMB);
    if (same_string(arg, "litmus-mp-ldar-stlr-warmed")) check_b6_litmus(B5_MP, B5_ACQREL);
    if (same_string(arg, "litmus-iriw-dmb-warmed")) check_b6_litmus(B5_IRIW, B5_DMB);
    if (same_string(arg, "litmus-iriw-ldar-stlr-warmed")) check_b6_litmus(B5_IRIW, B5_ACQREL);
    if (same_string(arg, "litmus-sb-dmb-warmed")) check_b6_litmus(B5_SB, B5_DMB);
    if (same_string(arg, "litmus-sb-ldar-stlr-warmed")) check_b6_litmus(B5_SB, B5_ACQREL);
    if (same_string(arg, "litmus-sb-plain-warmed")) check_b6_litmus(B5_SB, B5_PLAIN);
}

