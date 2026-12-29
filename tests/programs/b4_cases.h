/* SPDX-License-Identifier: Apache-2.0 */
/* Batch 4: disposable guest-owned memory and thread/signal fixtures only. */
#include <linux/mman.h>

static unsigned long b4_pagesize(void) {
    unsigned long p = 0;
    long fd = SYS(openat, AT_FDCWD, "host-pagesize", O_RDONLY, 0, 0, 0);
    if (fd < 0 || SYS(read, fd, &p, sizeof(p), 0, 0, 0) != (long)sizeof(p)) finish(140);
    close_fd(fd);
    if (p < 4096 || p > 65536 || (p & (p - 1))) finish(140);
    return p;
}

static long b4_anon(unsigned long n, int prot) {
    return SYS(mmap, 0, n, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
static unsigned char *b4_mapping(long addr) {
    if (addr <= 0) finish(141);
    return (unsigned char *)(uintptr_t)addr;
}

static void check_memory_anon(void) {
    unsigned long page = b4_pagesize();
    long a = b4_anon(page, PROT_READ | PROT_WRITE);
    REC(mmap, 1, a > 0 ? 1 : a);
    unsigned char *p = b4_mapping(a);
    REC(mmap, 2, (uintptr_t)p & (page - 1));
    REC(mmap, 3, ((volatile uint64_t *)p)[0]);
    REC(mmap, 4, ((volatile uint64_t *)(p + page - 8))[0]);
    ((volatile uint64_t *)p)[0] = UINT64_C(0x1020304050607080);
    ((volatile uint64_t *)(p + page - 8))[0] = UINT64_C(0x1122334455667788);
    REC(mmap, 5, ((volatile uint64_t *)p)[0]);
    REC(mmap, 6, ((volatile uint64_t *)(p + page - 8))[0]);
    REC(mmap, 7, b4_anon(0, PROT_READ));
    REC(madvise, 1, SYS(madvise, p, page, MADV_NORMAL, 0, 0, 0));
    REC(madvise, 2, SYS(madvise, p, page, MADV_SEQUENTIAL, 0, 0, 0));
    REC(madvise, 3, SYS(madvise, p, page, MADV_RANDOM, 0, 0, 0));
    REC(madvise, 4, SYS(madvise, p, page, MADV_DONTNEED, 0, 0, 0));
    REC(madvise, 5, ((volatile uint64_t *)p)[0]);
    REC(madvise, 6, ((volatile uint64_t *)(p + page - 8))[0]);
    REC(mprotect, 1, SYS(mprotect, p, page, PROT_READ, 0, 0, 0));
    REC(mprotect, 2, ((volatile uint64_t *)p)[0]);
    REC(mprotect, 3, SYS(mprotect, p+1, page, PROT_READ, 0, 0, 0));
    REC(mprotect, 4, SYS(mprotect, p, page, PROT_READ | PROT_WRITE, 0, 0, 0));
    ((volatile uint64_t *)p)[0] = UINT64_C(0x24681357);
    REC(mprotect, 5, ((volatile uint64_t *)p)[0]);
    REC(munmap, 1, SYS(munmap, p, 0, 0, 0, 0, 0));
    REC(munmap, 2, SYS(munmap, p, page, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}

static uint64_t b4_file_bytes(long fd) {
    unsigned char buf[8] = {0};
    if (SYS(lseek, fd, 0, 0, 0, 0, 0) != 0 ||
        SYS(read, fd, buf, sizeof(buf), 0, 0, 0) != (long)sizeof(buf)) finish(142);
    return little_value(buf, sizeof(buf));
}

static void check_memory_file(void) {
    unsigned long page = b4_pagesize();
    long fd = get_rw_file();
    long private_map = SYS(mmap, 0, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    REC(mmap, 10, private_map > 0 ? 1 : private_map);
    unsigned char *p = b4_mapping(private_map);
    REC(mmap, 11, little_value(p, 8));
    ((volatile unsigned char *)p)[0] = 'Z';
    REC(mmap, 12, little_value(p, 8));
    REC(mmap, 13, b4_file_bytes(fd));
    REC(munmap, 10, SYS(munmap, p, page, 0, 0, 0, 0));
    long shared_map = SYS(mmap, 0, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REC(mmap, 14, shared_map > 0 ? 1 : shared_map);
    p = b4_mapping(shared_map);
    REC(mmap, 15, little_value(p, 8));
    ((volatile unsigned char *)p)[0] = 'Y';
    if (SYS(msync, p, page, MS_SYNC, 0, 0, 0) != 0) finish(143);
    REC(mmap, 16, b4_file_bytes(fd));
    REC(munmap, 11, SYS(munmap, p, page, 0, 0, 0, 0));
    close_fd(fd);
    finish(EXIT_STATUS);
}

static void check_memory_remap(void) {
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(2*page, PROT_READ | PROT_WRITE));
    ((volatile uint64_t *)p)[0] = UINT64_C(0x3456789);
    long shrunk = SYS(mremap, p, 2*page, page, 0, 0, 0);
    REC(mremap, 1, shrunk > 0 ? 1 : shrunk);
    REC(mremap, 2, shrunk == (long)(uintptr_t)p);
    p = b4_mapping(shrunk);
    REC(mremap, 3, ((volatile uint64_t *)p)[0]);
    long grown = SYS(mremap, p, page, 2*page, MREMAP_MAYMOVE, 0, 0);
    REC(mremap, 4, grown > 0 ? 1 : grown);
    p = b4_mapping(grown);
    REC(mremap, 5, ((volatile uint64_t *)p)[0]);
    REC(mremap, 6, ((volatile uint64_t *)(p + page))[0]);
    REC(mremap, 7, (uintptr_t)p & (page - 1));
    REC(mremap, 8, SYS(mremap, p, 2*page, 0, MREMAP_MAYMOVE, 0, 0));
    REC(munmap, 20, SYS(munmap, p, 2*page, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}

/* Only a fixed arithmetic return on a fresh mapping owned by this probe.
 * Never a writable+executable mapping, never another program's code or data. */
static void b4_make_return(unsigned char *p, unsigned value) {
    volatile uint32_t *insn = (volatile uint32_t *)p;
    insn[0] = UINT32_C(0x52800000) | ((uint32_t)value << 5); /* movz w0, imm */
    insn[1] = UINT32_C(0xd65f03c0);  /* ret */
    __asm__ volatile ("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb"
                      :: "r"(p) : "memory");
}
typedef unsigned (*b4_return_fn)(void);

static void check_memory_code(void) {
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(page, PROT_READ | PROT_WRITE));
    b4_make_return(p, 17);
    long rc = SYS(mprotect, p, page, PROT_READ | PROT_EXEC, 0, 0, 0);
    REC(mprotect, 20, rc);
    if (rc) finish(144);
    b4_return_fn f = (b4_return_fn)(uintptr_t)p;
    REC(mprotect, 21, f());
    rc = SYS(mprotect, p, page, PROT_READ | PROT_WRITE, 0, 0, 0);
    REC(mprotect, 22, rc);
    if (rc) finish(144);
    b4_make_return(p, 29);
    rc = SYS(mprotect, p, page, PROT_READ | PROT_EXEC, 0, 0, 0);
    REC(mprotect, 23, rc);
    if (rc) finish(144);
    REC(mprotect, 24, f());
    REC(munmap, 30, SYS(munmap, p, page, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}

static void check_memory_neighbor(void) {
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(2*page, PROT_READ | PROT_WRITE));
    b4_make_return(p, 41);
    long rc = SYS(mprotect, p, page, PROT_READ | PROT_EXEC, 0, 0, 0);
    REC(mprotect, 30, rc);
    if (rc) finish(144);
    b4_return_fn f = (b4_return_fn)(uintptr_t)p;
    volatile uint32_t *data = (volatile uint32_t *)(p + page);
    uint64_t sum = 0, wrong = 0;
    for (unsigned i = 0; i < 65536; ++i) {
        data[i & (page/4-1)] = i ^ UINT32_C(0x55aa);
        unsigned value = f();
        sum += value;
        wrong += value != 41;
    }
    REC(mprotect, 31, sum);
    REC(mprotect, 32, wrong);
    REC(mprotect, 33, data[(65536-1) & (page/4-1)]);
    REC(munmap, 40, SYS(munmap, p, 2*page, 0, 0, 0, 0));
    finish(EXIT_STATUS);
}



/* Real raw clone threads; no libc/pthread_join or process-external resources. */
#define B4_THREADS 2
#define B4_ADD_ROUNDS 4096
#define B4_SWAP_ROUNDS 128
#define B4_LITMUS_ROUNDS 128
static unsigned char b4_stacks[B4_THREADS][65536] __attribute__((aligned(16)));
static int b4_ptid[B4_THREADS], b4_ctid[B4_THREADS];
static int b4_ready[B4_THREADS];
static unsigned b4_worker_kind;
static volatile unsigned b4_add_start, b4_wait_finished, b4_wait_entering;
static volatile unsigned b4_total, b4_turn, b4_token;
static volatile unsigned b4_epoch, b4_done[B4_THREADS], b4_read[B4_THREADS];
static volatile unsigned b4_x, b4_y, b4_payload, b4_flag, b4_ack;
static unsigned b4_handoff_sum[B4_THREADS], b4_handoff_bad[B4_THREADS];
static int b4_wait_a, b4_wait_b;
extern long spawn_b4_worker0(long, void *, int *, long, int *);
extern long spawn_b4_worker1(long, void *, int *, long, int *);

static inline unsigned b4_acquire(volatile unsigned *p) {
    unsigned v;
    __asm__ volatile ("ldar %w0, [%1]" : "=&r"(v) : "r"(p) : "memory");
    return v;
}
static inline void b4_release(volatile unsigned *p, unsigned v) {
    __asm__ volatile ("stlr %w0, [%1]" :: "r"(v), "r"(p) : "memory");
}
static inline void b4_dmb(void) {
    __asm__ volatile ("dmb ish" ::: "memory");
}
static inline void b4_add_one(volatile unsigned *p) {
    unsigned old, next, failed;
    __asm__ volatile ("1: ldxr %w0, [%3]\n\tadd %w1, %w0, #1\n\t"
                      "stxr %w2, %w1, [%3]\n\tcbnz %w2, 1b"
                      : "=&r"(old), "=&r"(next), "=&r"(failed) : "r"(p) : "memory");
}
static inline unsigned b4_exchange(volatile unsigned *p, unsigned value) {
    unsigned old, failed;
    __asm__ volatile ("1: ldxr %w0, [%2]\n\tstxr %w1, %w3, [%2]\n\tcbnz %w1, 1b"
                      : "=&r"(old), "=&r"(failed) : "r"(p), "r"(value) : "memory");
    return old;
}
static void b4_wait_acquire(volatile unsigned *p, unsigned value) {
    while (b4_acquire(p) != value) __asm__ volatile ("yield");
}

/* kind 1 = atomic add, 2 = release/acquire handoff, 3/4 = MP, 5 = SB,
 * 6 = bitset wait, 7 = wait for requeue. Each child records its own values. */
void b4_worker(unsigned index) {
    if (b4_worker_kind != 6) __atomic_store_n(&b4_ready[index], 1, __ATOMIC_RELEASE);
    if (b4_worker_kind >= 8) { b7_worker(index); return; }
    if (b4_worker_kind == 1) {
        /* Both real workers announce readiness before the parent opens the gate. */
        b4_wait_acquire(&b4_add_start, 1);
        unsigned count = 0;
        for (; count < B4_ADD_ROUNDS; ++count) b4_add_one(&b4_total);
        REC_T(clone, 101, index+1, 0, count);
    } else if (b4_worker_kind == 2) {
        for (unsigned i = 0; i < B4_SWAP_ROUNDS; ++i) {
            b4_wait_acquire(&b4_turn, index);
            unsigned value = b4_exchange(&b4_token, 2*i+index+1);
            b4_handoff_sum[index] += value;
            b4_handoff_bad[index] += value != 2*i+index;
            b4_release(&b4_turn, 1-index);
        }
        REC_T(clone, 102, index+1, 0, b4_handoff_sum[index]);
        REC_T(clone, 103, index+1, 0, b4_handoff_bad[index]);
    } else if (b4_worker_kind == 3 || b4_worker_kind == 4) {
        unsigned sum = 0, wrong = 0;
        for (unsigned i = 1; i <= B4_LITMUS_ROUNDS; ++i) {
            if (index == 0) {
                b4_wait_acquire(&b4_ack, i-1);
                b4_payload = i*37 + 5;
                if (b4_worker_kind == 3) { b4_dmb(); b4_flag = i; }
                else b4_release(&b4_flag, i);
            } else {
                if (b4_worker_kind == 3) {
                    while (b4_flag != i) __asm__ volatile ("yield");
                    b4_dmb();
                } else b4_wait_acquire(&b4_flag, i);
                unsigned value = b4_payload;
                sum += value;
                wrong += value != i*37+5;
                b4_release(&b4_ack, i);
            }
        }
        if (index == 1) {
            REC_T(clone, 110, 2, 0, sum);
            REC_T(clone, 111, 2, 0, wrong);
        }
    } else if (b4_worker_kind == 5) {
        for (unsigned i = 1; i <= B4_LITMUS_ROUNDS; ++i) {
            b4_wait_acquire(&b4_epoch, i);
            if (index == 0) { b4_x = 1; b4_dmb(); b4_read[0] = b4_y; }
            else { b4_y = 1; b4_dmb(); b4_read[1] = b4_x; }
            b4_release(&b4_done[index], i);
        }
    } else if (b4_worker_kind == 6) {
        struct __kernel_timespec deadline = {0, 0};
        if (SYS(clock_gettime, 1, &deadline, 0, 0, 0, 0) != 0) finish(145);
        deadline.tv_sec += B3_WORKER_SECONDS;
        __atomic_store_n(&b4_ready[index], 1, __ATOMIC_RELEASE);
        long result = SYS(futex, &b4_wait_a, FUTEX_WAIT_BITSET, 3, &deadline, 0, 4);
        b4_release(&b4_wait_finished, 1);
        REC_T(futex, 40, 1, 0, result);
    } else if (b4_worker_kind == 7) {
        const struct __kernel_timespec deadline = {B3_WORKER_SECONDS, 0};
        b4_release(&b4_wait_entering, 1);
        long result = SYS(futex, &b4_wait_a, FUTEX_WAIT, 3, &deadline, 0, 0);
        b4_release(&b4_wait_finished, 1);
        REC_T(futex, 45, 1, 0, result);
    } else finish(146);
    REC_T(gettid, 100, index+1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
}

static long b4_start(unsigned index) {
    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                 CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
                 CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    b4_ptid[index] = -77;
    b4_ctid[index] = -88;
    long tid = (index == 0 ? spawn_b4_worker0 : spawn_b4_worker1)(
        flags, b4_stacks[index] + sizeof(b4_stacks[index]), &b4_ptid[index], 0, &b4_ctid[index]);
    if (tid <= 0) finish(147);
    return tid;
}

static void b4_join(unsigned index, long tid) {
    int current;
    /* Native clear-child-tid may already have occurred before WAIT. Poll
     * only our own clear-TID word; the real child must actually return. */
    while ((current = __atomic_load_n(&b4_ctid[index], __ATOMIC_ACQUIRE)) != 0)
        (void)SYS(futex, &b4_ctid[index], FUTEX_WAIT, current, 0, 0, 0);
    REC_T(clone, 120, index+1, 0, tid);
    REC_T(clone, 121, index+1, 0, b4_ptid[index]);
    REC_T(clone, 122, index+1, 0, current);
}

static void check_b4_threads(unsigned kind) {
    b4_worker_kind = kind;
    long a = b4_start(0), b = b4_start(1);
    if (kind == 1) {
        while (!__atomic_load_n(&b4_ready[0], __ATOMIC_ACQUIRE)) yield_guest();
        while (!__atomic_load_n(&b4_ready[1], __ATOMIC_ACQUIRE)) yield_guest();
        REC(clone, 107, __atomic_load_n(&b4_ready[0], __ATOMIC_ACQUIRE));
        REC(clone, 108, __atomic_load_n(&b4_ready[1], __ATOMIC_ACQUIRE));
        b4_release(&b4_add_start, 1);
    }
    if (kind == 5) {
        unsigned forbidden = 0, reads = 0;
        for (unsigned i = 1; i <= B4_LITMUS_ROUNDS; ++i) {
            b4_x = b4_y = 0;
            b4_release(&b4_epoch, i);
            b4_wait_acquire(&b4_done[0], i);
            b4_wait_acquire(&b4_done[1], i);
            forbidden += b4_read[0] == 0 && b4_read[1] == 0;
            reads += (b4_read[0] <= 1) + (b4_read[1] <= 1);
        }
        REC(clone, 130, forbidden);
        REC(clone, 131, reads);
        REC(clone, 132, b4_done[0]);
        REC(clone, 133, b4_done[1]);
    }
    b4_join(0, a);
    b4_join(1, b);
    if (kind == 1) REC(clone, 104, b4_total);
    if (kind == 2) {
        REC(clone, 105, b4_token);
        REC(clone, 106, b4_turn);
    }
    if (kind == 3 || kind == 4) REC(clone, 112, b4_ack);
    finish(EXIT_STATUS);
}

static void check_futex_ops(void) {
    int word = 3, other = 5;
    const struct __kernel_timespec delay = {0, 1000000};
    REC(futex, 30, SYS(futex, &word, FUTEX_WAIT, 2, &delay, 0, 0));
    REC(futex, 31, SYS(futex, &word, FUTEX_WAIT, 3, &delay, 0, 0));
    REC(futex, 32, SYS(futex, &word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 2, &delay, 0, 0));
    REC(futex, 33, SYS(futex, &word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0));
    REC(futex, 34, SYS(futex, &word, FUTEX_WAKE_OP, 1, 1, &other,
                       FUTEX_OP(FUTEX_OP_ADD, 3, FUTEX_OP_CMP_EQ, 5)));
    REC(futex, 35, other);
    struct __kernel_timespec expired = {0, 1};
    REC(futex, 36, SYS(futex, &word, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, 3, &expired, 0, 1));
    REC(futex, 37, word);
    REC(futex, 38, SYS(futex, (char *)&word + 1, FUTEX_WAKE, 1, 0, 0, 0));
    REC(futex, 39, SYS(futex, &word, 127, 0, 0, 0, 0));
    REC(futex, 52, SYS(futex, &word, 2, 0, 0, 0, 0));  /* obsolete FUTEX_FD */
    finish(EXIT_STATUS);
}

/* Read one proc file, "/stat" or "/syscall", of only our own just-created
 * worker. Returns its length or a negative error number. */
static long b4_read_worker(long tid, const char *file, char *text, unsigned size) {
    char path[64] = "/proc/self/task/", digits[24];
    unsigned n = sizeof("/proc/self/task/") - 1, count = 0;
    if (tid <= 0) return -3;  /* ESRCH */
    unsigned long id = (unsigned long)tid;
    do { digits[count++] = '0' + id % 10; id /= 10; } while (id);
    while (count) path[n++] = digits[--count];
    while (*file) path[n++] = *file++;
    path[n] = 0;
    long fd = SYS(openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0, 0, 0);
    if (fd < 0) return fd;
    long bytes = SYS(read, fd, text, size, 0, 0, 0);
    close_fd(fd);
    return bytes;
}

/* The proc stat comm is parenthesized and may contain spaces or right
 * parentheses. */
static int b4_worker_state(long tid) {
    char data[1024];
    long bytes = b4_read_worker(tid, "/stat", data, sizeof(data));
    if (bytes < 4) return 0;
    for (long i = bytes-3; i >= 0; --i)
        if (data[i] == ')' && data[i+1] == ' ') return data[i+2];
    return 0;
}

/* The numbers of the calls that workers block in when the host is x86-64. On
 * an ARM64 host they are the guest's own. */
#define B4_X86_64_WRITE 1
#define B4_X86_64_FUTEX 202

/* Whether the worker is blocked in this very call: 1 or 0, or a negative error
 * number if its proc file cannot be read. For a blocked thread the file has the
 * number of the call in decimal and then the arguments in hexadecimal. It says
 * "running" for one that is not blocked, and -1 for one blocked elsewhere. */
static int b4_worker_blocked_in(long tid, unsigned long nr, unsigned long host_nr,
                                uint64_t first_argument) {
    char text[256];
    long bytes = b4_read_worker(tid, "/syscall", text, sizeof(text));
    if (bytes <= 0) return bytes < 0 ? (int)bytes : -5;  /* EIO */
    unsigned long number = 0;
    uint64_t argument = 0;
    long i = 0;
    for (; i < bytes && text[i] >= '0' && text[i] <= '9'; ++i)
        number = 10 * number + (unsigned long)(text[i] - '0');
    if (i == 0 || i + 3 >= bytes || text[i] != ' ' || text[i+1] != '0' || text[i+2] != 'x')
        return 0;
    for (i += 3; i < bytes; ++i) {
        unsigned digit;
        if (text[i] >= '0' && text[i] <= '9') digit = (unsigned)(text[i] - '0');
        else if (text[i] >= 'a' && text[i] <= 'f') digit = (unsigned)(text[i] - 'a') + 10;
        else break;
        argument = 16 * argument + digit;
    }
    return (number == nr || number == host_nr) && argument == first_argument;
}

/* Without the file there is no proof that the worker is in its call. Its state
 * alone must not take the place of that. */
static __attribute__((noreturn)) void b4_no_worker_syscall(long error) {
    static char text[] = "Cannot read /proc/self/task/TID/syscall of the own worker: error 000\n";
    unsigned value = (unsigned)-error;
    for (unsigned i = sizeof(text) - 3; value; value /= 10) text[i--] = (char)('0' + value % 10);
    (void)SYS(write, 2, text, sizeof(text) - 1, 0, 0, 0);
    finish(166);
}

/* A worker also sleeps (S) while it waits for a lock of the translator on its
 * way to the call. So require that it is blocked in the call itself. */
static int b4_wait_for_sleep(long tid, unsigned long nr, unsigned long host_nr,
                             uint64_t first_argument) {
    const struct __kernel_timespec pause = {0, 1000000};
    for (unsigned i = 0; i < 10000 && !b4_acquire(&b4_wait_finished); ++i) {
        int blocked = b4_worker_blocked_in(tid, nr, host_nr, first_argument);
        if (blocked < 0) {
            if (b4_acquire(&b4_wait_finished)) break;  /* It may be gone by now. */
            b4_no_worker_syscall(blocked);
        }
        if (blocked && b4_worker_state(tid) == 'S') return 'S';
        (void)SYS(nanosleep, &pause, 0, 0, 0, 0, 0);
    }
    return 0;
}

static int b4_wait_for_futex_sleep(long tid) {
    return b4_wait_for_sleep(tid, __NR_futex, B4_X86_64_FUTEX, (uintptr_t)&b4_wait_a);
}

static void check_futex_queue(unsigned kind, int command) {
    b4_worker_kind = kind;
    b4_wait_a = 3;
    b4_wait_b = 6;
    long tid = b4_start(0);
    while (!__atomic_load_n(&b4_ready[0], __ATOMIC_ACQUIRE)) yield_guest();
    long result = 0;
    if (kind == 6) {
        int state = b4_wait_for_futex_sleep(tid);
        REC(futex, 44, state);
        if (state != 'S') finish(145);
        REC(futex, 41, SYS(futex, &b4_wait_a, FUTEX_WAKE_BITSET, 1, 0, 0, 2));
        /* Give an incorrectly woken thread a chance to publish its return.
         * Require it to be sleeping again, still unfinished, and match the
         * next mask exactly once; a zero-count retry cannot hide the failure. */
        const struct __kernel_timespec settle = {0, 10000000};
        (void)SYS(nanosleep, &settle, 0, 0, 0, 0, 0);
        state = b4_wait_for_futex_sleep(tid);
        REC(futex, 53, state);
        REC(futex, 54, b4_acquire(&b4_wait_finished));
        result = SYS(futex, &b4_wait_a, FUTEX_WAKE_BITSET, 1, 0, 0, 4);
    } else {
        /* Readiness is announced before FUTEX_WAIT, so first see the worker
         * blocked in that call. A zero may be retried only when the
         * worker's own immediately-before-call marker is still unset and
         * both owned words remain unchanged. A zero after the marker is
         * not proof of this race and remains a failing value. WAKE_OP is
         * not idempotent (it writes the second word); never replay it. */
        int state = b4_wait_for_futex_sleep(tid);
        REC(futex, 55, state);
        if (state != 'S') finish(145);
        long returns[3] = {-1000, -1000, -1000};
        int before_wait[3] = {-1000, -1000, -1000};
        unsigned count = 0;
        const struct __kernel_timespec settle = {0, 5000000};
        do {
            if (command == FUTEX_WAKE_OP)
                result = SYS(futex, &b4_wait_a, FUTEX_WAKE_OP, 1, 0, &b4_wait_b,
                             FUTEX_OP(FUTEX_OP_SET, 8, FUTEX_OP_CMP_EQ, 6));
            else
                result = SYS(futex, &b4_wait_a, command, 0, 1, &b4_wait_b, 3);
            returns[count] = result;
            before_wait[count] = (result == 0 && command != FUTEX_WAKE_OP &&
                                  !b4_acquire(&b4_wait_entering) &&
                                  !b4_acquire(&b4_wait_finished) &&
                                  b4_wait_a == 3 && b4_wait_b == 6);
            ++count;
            if (!before_wait[count - 1] || count == 3) break;
            (void)SYS(nanosleep, &settle, 0, 0, 0, 0, 0);
            if (b4_wait_for_futex_sleep(tid) != 'S' ||
                b4_acquire(&b4_wait_finished)) break;
        } while (1);
        REC(futex, 56, count);
        for (unsigned i = 0; i < 3; ++i) {
            REC(futex, 57 + i, returns[i]);
            REC(futex, 60 + i, before_wait[i]);
        }
    }
    if (kind == 6) {
        REC(futex, 42, result);
        REC(futex, 43, b4_wait_a);
    } else {
        REC(futex, 46, result);
        REC(futex, 47, SYS(futex, &b4_wait_a, FUTEX_WAKE, 1, 0, 0, 0));
        REC(futex, 48, SYS(futex, &b4_wait_b, FUTEX_WAKE, 1, 0, 0, 0));
        REC(futex, 49, b4_wait_a);
        REC(futex, 50, b4_wait_b);
    }
    b4_join(0, tid);
    finish(EXIT_STATUS);
}

static void check_futex_pi(void) {
    long pid = get_verified_self();
    int word = 0;
    REC(futex, 60, SYS(futex, &word, FUTEX_LOCK_PI, 0, 0, 0, 0));
    REC(futex, 61, (unsigned)word & FUTEX_TID_MASK);
    REC(futex, 62, SYS(futex, &word, FUTEX_UNLOCK_PI, 0, 0, 0, 0));
    REC(futex, 63, word);
    REC(futex, 64, SYS(futex, &word, FUTEX_TRYLOCK_PI, 0, 0, 0, 0));
    REC(futex, 65, (unsigned)word & FUTEX_TID_MASK);
    REC(futex, 66, SYS(futex, &word, FUTEX_UNLOCK_PI, 0, 0, 0, 0));
    REC(futex, 67, word);
    REC(futex, 68, pid);
    /* FUTEX_LOCK_PI2 is Linux UAPI command 13. */
    REC(futex, 69, SYS(futex, &word, 13, 0, 0, 0, 0));
    REC(futex, 70, (unsigned)word & FUTEX_TID_MASK);
    REC(futex, 71, SYS(futex, &word, FUTEX_UNLOCK_PI, 0, 0, 0, 0));
    REC(futex, 72, word);
    finish(EXIT_STATUS);
}



/* Complete ordinary saved-register frame inspection, without changing its PC,
 * stack, permissions, or any of the restored register values. */
uint64_t b4_post_gpr[31], b4_post_vector[64];
uint64_t b4_post_sp, b4_post_fpsr, b4_post_fpcr;
extern long b4_register_probe(long, long, long);
extern char b4_fault_site[], b4_hot_begin[], b4_hot_end[];
extern void b4_fault_read(const void *);
extern uint64_t b4_hot_spin(volatile unsigned *);
static const unsigned char *b4_fault_page;
static volatile unsigned b4_hot_stop, b4_hot_calls;

static void b4_all_handler(int sig, siginfo_t *info, void *vp) {
    (void)info;
    struct ucontext *ctx = (struct ucontext *)vp;
    REC(rt_sigaction, 100, sig);
    for (unsigned i = 0; i < 31; ++i) REC(rt_sigreturn, 100+i, ctx->uc_mcontext.regs[i]);
    REC(rt_sigreturn, 131, ctx->uc_mcontext.sp);
    struct fpsimd_context *fp = find_fpsimd(ctx);
    if (!fp) finish(148);
    REC(rt_sigreturn, 132, fp->fpsr);
    REC(rt_sigreturn, 133, fp->fpcr);
    for (unsigned i = 0; i < 32; ++i) {
        REC(rt_sigreturn, 200+2*i, (uint64_t)fp->vregs[i]);
        REC(rt_sigreturn, 201+2*i, (uint64_t)(fp->vregs[i] >> 64));
    }
}

static void check_signal_all_registers(void) {
    clear_mask();
    long pid = get_verified_self();
    long actual_pid = SYS(getpid, 0, 0, 0, 0, 0, 0);
    REC(getpid, 100, actual_pid);
    if (actual_pid != pid) finish(134);
    install_b3_action(SIGUSR1, (uintptr_t)b4_all_handler, SA_SIGINFO, 0);
    REC(tgkill, 100, b4_register_probe(pid, pid, SIGUSR1));
    for (unsigned i = 0; i < 31; ++i) REC(rt_sigreturn, 140+i, b4_post_gpr[i]);
    REC(rt_sigreturn, 171, b4_post_sp);
    REC(rt_sigreturn, 172, b4_post_fpsr);
    REC(rt_sigreturn, 173, b4_post_fpcr);
    for (unsigned i = 0; i < 32; ++i) {
        REC(rt_sigreturn, 300+2*i, b4_post_vector[2*i]);
        REC(rt_sigreturn, 301+2*i, b4_post_vector[2*i+1]);
    }
    finish(EXIT_STATUS);
}

/* This one deliberate access to our own newly allocated PROT_NONE page must
 * be denied. The handler records the ordinary OS fault context and exits;
 * it never tries to resume, change the permissions, or continue the access. */
static void b4_owned_segv_handler(int sig, siginfo_t *info, void *vp) {
    const struct ucontext *ctx = (const struct ucontext *)vp;
    REC(rt_sigaction, 110, sig);
    REC(rt_sigaction, 111, info->si_code);
    REC(rt_sigaction, 112, (uintptr_t)info->si_addr - (uintptr_t)b4_fault_page);
    REC(rt_sigreturn, 410, ctx->uc_mcontext.pc - (uintptr_t)b4_fault_site);
    REC(rt_sigreturn, 411, ctx->uc_mcontext.regs[0] - (uintptr_t)b4_fault_page);
    REC(rt_sigreturn, 412, ctx->uc_mcontext.regs[10]);
    finish(EXIT_STATUS);
}

static void check_signal_owned_segv(void) {
    clear_mask();
    unsigned long page = b4_pagesize();
    unsigned char *p = b4_mapping(b4_anon(page, PROT_READ | PROT_WRITE));
    *p = 0x5a;
    b4_fault_page = p;
    install_b3_action(SIGSEGV, (uintptr_t)b4_owned_segv_handler, SA_SIGINFO, 0);
    long rc = SYS(mprotect, p, page, PROT_NONE, 0, 0, 0);
    REC(mprotect, 50, rc);
    if (rc) finish(149);
    b4_fault_read(p);
    finish(150);  /* A denied access should not return. */
}

static void b4_hot_handler(int sig, siginfo_t *info, void *vp) {
    struct ucontext *ctx = (struct ucontext *)vp;
    REC(rt_sigaction, 120, sig);
    REC(rt_sigaction, 121, info->si_code);
    REC(rt_sigaction, 122, ++b4_hot_calls);
    REC(rt_sigreturn, 420, ctx->uc_mcontext.pc - (uintptr_t)b4_hot_begin);
    REC(rt_sigreturn, 421, ctx->uc_mcontext.regs[11]);
    b4_release(&b4_hot_stop, 1);
}

static void check_signal_hot(void) {
    clear_mask();
    install_b3_action(SIGUSR1, (uintptr_t)b4_hot_handler, SA_SIGINFO, 0);
    long ready = SYS(openat, AT_FDCWD, "hot-ready", O_WRONLY | O_CREAT | O_EXCL, 0600, 0, 0);
    if (ready < 0) finish(151);
    close_fd(ready);
    REC(rt_sigreturn, 422, b4_hot_spin(&b4_hot_stop));
    REC(rt_sigaction, 123, b4_hot_calls);
    finish(EXIT_STATUS);
}

static void b4_named_case(const char *arg) {
    if (same_string(arg, "memory-anon")) check_memory_anon();
    if (same_string(arg, "memory-file")) check_memory_file();
    if (same_string(arg, "memory-remap")) check_memory_remap();
    if (same_string(arg, "memory-code")) check_memory_code();
    if (same_string(arg, "memory-neighbor")) check_memory_neighbor();
    if (same_string(arg, "threads-add-raw")) check_b4_threads(1);
    if (same_string(arg, "threads-swap-raw")) check_b4_threads(2);
    if (same_string(arg, "ordering-mp-dmb")) check_b4_threads(3);
    if (same_string(arg, "ordering-mp-acqrel")) check_b4_threads(4);
    if (same_string(arg, "ordering-sb-dmb")) check_b4_threads(5);
    if (same_string(arg, "futex-ops")) check_futex_ops();
    if (same_string(arg, "futex-bitset")) check_futex_queue(6, FUTEX_WAIT_BITSET);
    if (same_string(arg, "futex-requeue")) check_futex_queue(7, FUTEX_REQUEUE);
    if (same_string(arg, "futex-cmp-requeue")) check_futex_queue(7, FUTEX_CMP_REQUEUE);
    if (same_string(arg, "futex-wake-op-queued")) check_futex_queue(7, FUTEX_WAKE_OP);
    if (same_string(arg, "futex-pi")) check_futex_pi();
    if (same_string(arg, "signal-registers-all")) check_signal_all_registers();
    if (same_string(arg, "signal-segv-owned")) check_signal_owned_segv();
    if (same_string(arg, "signal-hot")) check_signal_hot();
}
