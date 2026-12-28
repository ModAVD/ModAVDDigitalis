/* SPDX-License-Identifier: Apache-2.0 */
/* Ordinary owned process clone/exec fixtures. No namespace, privilege,
 * protected address, foreign process, or loader-injection path is used. */
static volatile unsigned b6_fork_word = UINT32_C(0x13572468);

static inline uintptr_t b6_current_sp(void) {
    uintptr_t sp;
    __asm__ volatile ("mov %0, sp" : "=r"(sp));
    return sp;
}

static void check_b6_fork_process(void) {
    REC(getpid, 300, SYS(getpid, 0, 0, 0, 0, 0, 0));
    REC(clone, 301, b6_current_sp());
    long child = SYS(clone, SIGCHLD, 0, 0, 0, 0, 0);
    if (child == 0) {
        REC_T(clone, 300, 1, 0, child);
        REC_T(clone, 302, 1, 0, b6_current_sp());
        REC_T(getpid, 300, 1, 0, SYS(getpid, 0, 0, 0, 0, 0, 0));
        REC_T(getppid, 300, 1, 0, SYS(getppid, 0, 0, 0, 0, 0, 0));
        REC_T(gettid, 300, 1, 0, SYS(gettid, 0, 0, 0, 0, 0, 0));
        REC_T(clone, 303, 1, 0, b6_fork_word);
        b6_fork_word = UINT32_C(0x24681357);
        REC_T(clone, 304, 1, 0, b6_fork_word);
        finish(42);
    }
    REC(clone, 300, child);
    if (child < 0) finish(155);
    REC(clone, 302, b6_current_sp());
    int status = -1;
    REC(wait4, 300, SYS(wait4, child, &status, 0, 0, 0, 0));
    REC(wait4, 301, status);
    REC(clone, 303, b6_fork_word);
    finish(EXIT_STATUS);
}

static unsigned b6_string_length(const char *s) {
    unsigned length = 0;
    while (length < 64 && s[length]) ++length;
    return length;
}

static uint64_t b6_string_prefix(const char *s, unsigned length) {
    return little_value((const unsigned char *)s, length < 8 ? length : 8);
}

static int b6_has_prefix(const char *s, const char *prefix) {
    while (*prefix) if (*s++ != *prefix++) return 0;
    return 1;
}

static void b6_exec_replacement(const char *arg, const uintptr_t *initial) {
    int empty = same_string(arg, "b6-arm-replacement-empty");
    if (!empty && !same_string(arg, "b6-arm-replacement")) return;
    unsigned long argc = initial[0];
    REC(execve, 300, argc);
    if (argc != 2) finish(155);
    const char *const *argv = (const char *const *)(initial + 1);
    const char *const *env = argv + argc + 1;
    unsigned arg0len = b6_string_length(argv[0]);
    unsigned arg1len = b6_string_length(argv[1]);
    REC(execve, 301, arg0len);
    REC(execve, 302, b6_string_prefix(argv[0], arg0len));
    REC(execve, 303, same_string(argv[0], "./b6-arm-target"));
    REC(execve, 304, arg1len);
    REC(execve, 305, b6_string_prefix(argv[1], arg1len));
    REC(getpid, 301, SYS(getpid, 0, 0, 0, 0, 0, 0));

    unsigned count = 0, markers = 0, length = 0;
    uint64_t value = 0;
    const char prefix[] = "B6_MARKER=";
    while (count < 64 && env[count]) {
        /* Inspect only the ordinary test marker; do not record unrelated
         * environment variable names or contents. */
        if (!empty && b6_has_prefix(env[count], prefix)) {
            const char *marker = env[count] + sizeof(prefix)-1;
            ++markers;
            length = b6_string_length(marker);
            value = b6_string_prefix(marker, length);
        }
        ++count;
    }
    if (count == 64) finish(155);
    if (empty) {
        REC(execve, 306, count);
    } else {
        REC(execve, 306, markers);
        REC(execve, 307, length);
        REC(execve, 308, value);
    }
    finish(53);
}

static void check_b6_exec(int empty) {
    char *const av[] = {"./b6-arm-target", empty ? "b6-arm-replacement-empty" : "b6-arm-replacement", 0};
    char *const ev[] = {"B6_MARKER=ordinary", 0};
    REC(getpid, 300, SYS(getpid, 0, 0, 0, 0, 0, 0));
    /* Only the replacement image can record its actual initial stack and
     * termination 53. An unexpected return is kept in the same transcript. */
    REC(execve, 300, SYS(execve, "./b6-arm-target", av, empty ? 0 : ev, 0, 0, 0));
    finish(155);
}

static void check_b6_exec_error(int denied) {
    const char *path = denied ? "./b6-arm-target" : "./b6-invalid-elf";
    const char *const av[] = {path, "b6-arm-replacement", 0};
    char *const ev[] = {"B6_MARKER=ordinary", 0};
    REC(execve, 310, SYS(execve, path, av, ev, 0, 0, 0));
    finish(EXIT_STATUS);
}

static void b6_process_named_case(const char *arg) {
    if (same_string(arg, "process-fork-owned")) check_b6_fork_process();
    if (same_string(arg, "process-exec-arm")) check_b6_exec(0);
    if (same_string(arg, "process-exec-empty")) check_b6_exec(1);
    if (same_string(arg, "process-exec-denied")) check_b6_exec_error(1);
    if (same_string(arg, "process-exec-invalid")) check_b6_exec_error(0);
}

