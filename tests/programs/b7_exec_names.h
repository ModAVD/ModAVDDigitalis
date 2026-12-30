/* SPDX-License-Identifier: Apache-2.0 */
/* Ordinary display-name semantics on the single owned test ELF. A path-like
 * display name names an inert, non-executable text fixture, or a second
 * executable copy of this ELF, which must not be the one that starts. */
static const char *b7_exec_name(const char *arg) {
    if (same_string(arg, "exec-argv0-basename") || same_string(arg, "b7-replace-basename"))
        return "arm-target";
    if (same_string(arg, "exec-argv0-label") || same_string(arg, "b7-replace-label"))
        return "ordinary-worker";
    if (same_string(arg, "exec-argv0-text-name") || same_string(arg, "b7-replace-text-name"))
        return "./display-name.txt";
    if (same_string(arg, "exec-argv0-distinct-executable-name") ||
        same_string(arg, "b7-replace-distinct-executable-name"))
        return "./other-program";
    return 0;
}

static void b7_exec_names(const char *arg, const uintptr_t *initial) {
    const char *name = b7_exec_name(arg);
    if (!name) return;
    if (b6_has_prefix(arg, "exec-argv0-")) {
        const char *selector = same_string(arg, "exec-argv0-basename") ? "b7-replace-basename" :
                               same_string(arg, "exec-argv0-label") ? "b7-replace-label" :
                               same_string(arg, "exec-argv0-text-name") ? "b7-replace-text-name" :
                               "b7-replace-distinct-executable-name";
        const char *const av[] = {name, selector, 0};
        const char *const env[] = {"B7_MARKER=ordinary", 0};
        REC(getpid, 410, SYS(getpid, 0, 0, 0, 0, 0, 0));
        REC(execve, 410, SYS(execve, "./b7-image/arm-target", av, env, 0, 0, 0));
        finish(155);  /* Successful image replacement may not return here. */
    }
    unsigned long argc = initial[0];
    REC(execve, 411, argc);
    if (argc != 2) finish(155);
    const char *const *argv = (const char *const *)(initial + 1);
    unsigned length = b6_string_length(argv[0]);
    REC(execve, 412, length);
    REC(execve, 413, same_string(argv[0], name));
    if (length > 24) finish(155);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned offset = 8*i;
        unsigned n = length > offset ? length-offset : 0;
        REC(execve, 414+i, n ? little_value((const unsigned char *)argv[0]+offset, n < 8 ? n : 8) : 0);
    }
    REC(getpid, 411, SYS(getpid, 0, 0, 0, 0, 0, 0));
    char target[512];
    long bytes = SYS(readlinkat, AT_FDCWD, "/proc/self/exe", target, sizeof(target), 0, 0);
    REC(readlinkat, 410, bytes);
    if (bytes <= 0 || bytes >= (long)sizeof(target)) finish(155);
    const char prefix[] = "\nB7_SELF_IMAGE=";
    char line[sizeof(prefix) + sizeof(target)];
    unsigned n = sizeof(prefix)-1;
    for (unsigned i = 0; i < n; ++i) line[i] = prefix[i];
    for (long i = 0; i < bytes; ++i) line[n+(unsigned)i] = target[i];
    n += (unsigned)bytes;
    line[n++] = '\n';
    if (SYS(write, 2, line, n, 0, 0, 0) != (long)n) finish(155);
    finish(53);
}

