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

static void s2_named_case(const char *arg) {
    if (b6_has_prefix(arg, "neg-")) { d13_negative = 1; arg += 4; }
    if (same_string(arg, "s2-openat2-flags")) check_s2_openat2_flags();
    else if (same_string(arg, "s2-prctl-null-filter")) check_s2_prctl_null_filter();
    else return;
    finish(EXIT_STATUS);
}
