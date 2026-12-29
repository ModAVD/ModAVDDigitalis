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

static void s2_named_case(const char *arg) {
    if (b6_has_prefix(arg, "neg-")) { d13_negative = 1; arg += 4; }
    if (same_string(arg, "s2-openat2-flags")) check_s2_openat2_flags();
    else if (same_string(arg, "s2-prctl-null-filter")) check_s2_prctl_null_filter();
    else if (same_string(arg, "s2-self-exe-open")) check_s2_self_exe_open();
    else if (same_string(arg, "s2-self-exe-stat")) check_s2_self_exe_stat();
    else if (same_string(arg, "s2-self-maps-flags")) check_s2_self_maps_flags();
    else return;
    finish(EXIT_STATUS);
}
