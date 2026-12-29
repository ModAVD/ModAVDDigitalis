/* SPDX-License-Identifier: Apache-2.0 */
/* Batch 5: finite classical memory-order litmus observations using only
 * ordinary words and raw workers in this disposable process. */
#define B5_MAX_WORKERS 4
#define B5_ROUNDS 128
enum b5_family { B5_CORR, B5_LB, B5_IRIW, B5_MP, B5_SB };
enum b5_primitive { B5_PLAIN, B5_DMB, B5_ACQREL, B5_EXCLUSIVE, B5_LSE };
static unsigned char b5_stacks[B5_MAX_WORKERS][65536] __attribute__((aligned(16)));
static int b5_ptid[B5_MAX_WORKERS], b5_ctid[B5_MAX_WORKERS];
static volatile unsigned b5_ready[B5_MAX_WORKERS], b5_done[B5_MAX_WORKERS];
volatile unsigned b5_epoch __attribute__((aligned(128)));
volatile unsigned b5_x __attribute__((aligned(128)));
volatile unsigned b5_y __attribute__((aligned(128)));
volatile unsigned b5_results[B5_MAX_WORKERS][2] __attribute__((aligned(128)));
static enum b5_family b5_family;
static enum b5_primitive b5_primitive;
extern long spawn_b5_worker0(long, void *, int *, long, int *);
extern long spawn_b5_worker1(long, void *, int *, long, int *);
extern long spawn_b5_worker2(long, void *, int *, long, int *);
extern long spawn_b5_worker3(long, void *, int *, long, int *);

static inline unsigned b5_read(volatile unsigned *p) {
    unsigned value, failed;
    switch (b5_primitive) {
      case B5_ACQREL:
        __asm__ volatile ("ldar %w0, [%1]" : "=&r"(value) : "r"(p) : "memory");
        break;
      case B5_EXCLUSIVE:
        /* An identity RMW uses both exclusive instructions; a successful
         * store of the observed word does not change its value. */
        __asm__ volatile ("1: ldxr %w0, [%2]\n\tstxr %w1, %w0, [%2]\n\tcbnz %w1, 1b"
                          : "=&r"(value), "=&r"(failed) : "r"(p) : "memory");
        break;
      case B5_LSE:
        /* Relaxed identity RMW, not an ordinary load. */
        __asm__ volatile (".arch_extension lse\n\tldadd wzr, %w0, [%1]"
                          : "=&r"(value) : "r"(p) : "memory");
        break;
      default:
        __asm__ volatile ("ldr %w0, [%1]" : "=&r"(value) : "r"(p) : "memory");
        break;
    }
    return value;
}

static inline void b5_write(volatile unsigned *p, unsigned value) {
    unsigned prior, failed;
    switch (b5_primitive) {
      case B5_ACQREL:
        __asm__ volatile ("stlr %w0, [%1]" :: "r"(value), "r"(p) : "memory");
        break;
      case B5_EXCLUSIVE:
        __asm__ volatile ("1: ldxr %w0, [%2]\n\tstxr %w1, %w3, [%2]\n\tcbnz %w1, 1b"
                          : "=&r"(prior), "=&r"(failed) : "r"(p), "r"(value) : "memory");
        break;
      case B5_LSE:
        __asm__ volatile (".arch_extension lse\n\tswp %w1, %w0, [%2]"
                          : "=&r"(prior) : "r"(value), "r"(p) : "memory");
        break;
      default:
        __asm__ volatile ("str %w0, [%1]" :: "r"(value), "r"(p) : "memory");
        break;
    }
}

static inline void b5_between(void) {
    if (b5_primitive == B5_DMB) b4_dmb();
}

static void b5_sample(unsigned worker) {
    unsigned first, second;
    switch (b5_family) {
      case B5_CORR:
        if (worker == 0) {
            b5_write(&b5_x, 1);
        } else {
            first = b5_read(&b5_x);
            b5_between();
            second = b5_read(&b5_x);
            b5_results[worker][0] = first;
            b5_results[worker][1] = second;
        }
        break;
      case B5_LB:
        first = b5_read(worker == 0 ? &b5_x : &b5_y);
        b5_between();
        b5_write(worker == 0 ? &b5_y : &b5_x, 1);
        b5_results[worker][0] = first;
        break;
      case B5_IRIW:
        if (worker < 2) {
            b5_write(worker == 0 ? &b5_x : &b5_y, 1);
        } else {
            first = b5_read(worker == 2 ? &b5_x : &b5_y);
            b5_between();
            second = b5_read(worker == 2 ? &b5_y : &b5_x);
            b5_results[worker][0] = first;
            b5_results[worker][1] = second;
        }
        break;
      case B5_MP:
        if (worker == 0) {
            b5_write(&b5_x, 1);
            b5_between();
            b5_write(&b5_y, 1);
        } else {
            first = b5_read(&b5_y);
            b5_between();
            second = b5_read(&b5_x);
            b5_results[worker][0] = first;
            b5_results[worker][1] = second;
        }
        break;
      case B5_SB:
        b5_write(worker == 0 ? &b5_x : &b5_y, 1);
        b5_between();
        b5_results[worker][0] = b5_read(worker == 0 ? &b5_y : &b5_x);
        break;
    }
}

void b5_worker(unsigned worker) {
    b4_release(&b5_ready[worker], 1);
    for (unsigned round = 1; round <= B5_ROUNDS; ++round) {
        b4_wait_acquire(&b5_epoch, round);
        b5_sample(worker);
        b4_release(&b5_done[worker], round);
    }
    REC_T(gettid, 210, worker+1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
}

static long b5_start(unsigned worker) {
    long (*const spawn[B5_MAX_WORKERS])(long, void *, int *, long, int *) =
        {spawn_b5_worker0, spawn_b5_worker1, spawn_b5_worker2, spawn_b5_worker3};
    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                 CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                 CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    b5_ptid[worker] = -77;
    b5_ctid[worker] = -88;
    long tid = spawn[worker](flags, b5_stacks[worker] + sizeof(b5_stacks[worker]),
                             &b5_ptid[worker], 0, &b5_ctid[worker]);
    if (tid <= 0) finish(153);
    return tid;
}

static void b5_join(unsigned worker, long tid) {
    int current;
    while ((current = __atomic_load_n(&b5_ctid[worker], __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &b5_ctid[worker], FUTEX_WAIT, current, 0, 0, 0);
    REC_T(clone, 210, worker+1, 0, tid);
    REC_T(clone, 211, worker+1, 0, b5_ptid[worker]);
    REC_T(clone, 212, worker+1, 0, current);
    REC_T(clone, 214, worker+1, 0, b4_acquire(&b5_done[worker]));
}

static uint64_t b5_pair(unsigned first, unsigned second) {
    /* Preserve both complete raw 32-bit words. No masking to legal values. */
    return ((uint64_t)first << 32) | second;
}

static void check_b5_litmus(enum b5_family family, enum b5_primitive primitive) {
    b5_family = family;
    b5_primitive = primitive;
    unsigned workers = family == B5_IRIW ? 4 : 2;
    long tids[B5_MAX_WORKERS];
    for (unsigned worker = 0; worker < workers; ++worker)
        tids[worker] = b5_start(worker);
    for (unsigned worker = 0; worker < workers; ++worker) {
        b4_wait_acquire(&b5_ready[worker], 1);
        REC_T(clone, 213, worker+1, 0, b4_acquire(&b5_ready[worker]));
    }
    for (unsigned round = 1; round <= B5_ROUNDS; ++round) {
        b5_x = b5_y = 0;
        for (unsigned worker = 0; worker < workers; ++worker)
            b5_results[worker][0] = b5_results[worker][1] = UINT32_MAX;
        b4_release(&b5_epoch, round);
        for (unsigned worker = 0; worker < workers; ++worker)
            b4_wait_acquire(&b5_done[worker], round);
        uint64_t pair;
        if (family == B5_LB || family == B5_SB)
            pair = b5_pair(b5_results[0][0], b5_results[1][0]);
        else if (family == B5_IRIW)
            pair = b5_pair(b5_results[2][0], b5_results[2][1]);
        else
            pair = b5_pair(b5_results[1][0], b5_results[1][1]);
        REC_T(clone, 200, 0, round, pair);
        if (family == B5_IRIW)
            REC_T(clone, 201, 0, round, b5_pair(b5_results[3][0], b5_results[3][1]));
        REC_T(clone, 202, 0, round, b5_pair(b5_x, b5_y));
    }
    for (unsigned worker = 0; worker < workers; ++worker)
        b5_join(worker, tids[worker]);
    finish(EXIT_STATUS);
}

static void b5_named_case(const char *arg) {
    if (same_string(arg, "litmus-corr-dmb")) check_b5_litmus(B5_CORR, B5_DMB);
    if (same_string(arg, "litmus-corr-ldar-stlr")) check_b5_litmus(B5_CORR, B5_ACQREL);
    if (same_string(arg, "litmus-corr-ldxr-stxr")) check_b5_litmus(B5_CORR, B5_EXCLUSIVE);
    if (same_string(arg, "litmus-corr-lse")) check_b5_litmus(B5_CORR, B5_LSE);
    if (same_string(arg, "litmus-corr-plain")) check_b5_litmus(B5_CORR, B5_PLAIN);
    if (same_string(arg, "litmus-lb-dmb")) check_b5_litmus(B5_LB, B5_DMB);
    if (same_string(arg, "litmus-lb-ldar-stlr")) check_b5_litmus(B5_LB, B5_ACQREL);
    if (same_string(arg, "litmus-lb-ldxr-stxr")) check_b5_litmus(B5_LB, B5_EXCLUSIVE);
    if (same_string(arg, "litmus-lb-lse")) check_b5_litmus(B5_LB, B5_LSE);
    if (same_string(arg, "litmus-lb-plain")) check_b5_litmus(B5_LB, B5_PLAIN);
    if (same_string(arg, "litmus-iriw-dmb")) check_b5_litmus(B5_IRIW, B5_DMB);
    if (same_string(arg, "litmus-iriw-ldar-stlr")) check_b5_litmus(B5_IRIW, B5_ACQREL);
    if (same_string(arg, "litmus-iriw-ldxr-stxr")) check_b5_litmus(B5_IRIW, B5_EXCLUSIVE);
    if (same_string(arg, "litmus-iriw-lse")) check_b5_litmus(B5_IRIW, B5_LSE);
    if (same_string(arg, "litmus-iriw-plain")) check_b5_litmus(B5_IRIW, B5_PLAIN);
    if (same_string(arg, "litmus-mp-ldxr-stxr")) check_b5_litmus(B5_MP, B5_EXCLUSIVE);
    if (same_string(arg, "litmus-mp-lse")) check_b5_litmus(B5_MP, B5_LSE);
    if (same_string(arg, "litmus-mp-plain")) check_b5_litmus(B5_MP, B5_PLAIN);
    if (same_string(arg, "litmus-sb-ldar-stlr")) check_b5_litmus(B5_SB, B5_ACQREL);
    if (same_string(arg, "litmus-sb-ldxr-stxr")) check_b5_litmus(B5_SB, B5_EXCLUSIVE);
    if (same_string(arg, "litmus-sb-lse")) check_b5_litmus(B5_SB, B5_LSE);
    if (same_string(arg, "litmus-sb-plain")) check_b5_litmus(B5_SB, B5_PLAIN);
}

