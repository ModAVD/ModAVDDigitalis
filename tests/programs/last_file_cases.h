/* SPDX-License-Identifier: Apache-2.0 */
/* The rest of the ordinary file calls: other forms, errors and flags. Every case
 * works in its own fresh directory. A "neg-" argument changes the real input of
 * one call, as in d13_cases.h. */
static long last_opened(long fd) {
    if (fd < 0) return fd;
    close_fd(fd);
    return 1;
}
static long last_dir(const char *path) {
    long fd = SYS(openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0, 0);
    if (fd < 0) finish(200);
    return fd;
}
static long last_new_file(const char *path, long mode) {
    long fd = SYS(openat, AT_FDCWD, path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, mode, 0, 0);
    if (fd < 0) finish(201);
    return fd;
}
static void last_done(long rc) {
    if (rc != 0) finish(202);
}
static struct stat last_stat;
static const struct stat *last_stat_of(long dirfd, const char *path, long flags) {
    last_stat.st_ino = 0;
    last_stat.st_mode = 0;
    last_stat.st_size = -1;
    last_done(SYS(newfstatat, dirfd, path, &last_stat, flags, 0, 0));
    return &last_stat;
}
struct last_iovec { void *base; unsigned long length; };
static uint64_t last_file_word(long fd, long offset) {
    unsigned char bytes[8] = {0};
    if (SYS(pread64, fd, bytes, sizeof(bytes), offset, 0, 0) < 0) finish(203);
    return little_value(bytes, sizeof(bytes));
}

static void last_path_permissions(void) {
    /* Before anything reads the file: the omitted time has to stay. */
    const struct __kernel_timespec times[2] = {{0, 0x3ffffffe}, {1600000009, 5}};  /* UTIME_OMIT */
    REC(utimensat, 900, SYS(utimensat, AT_FDCWD, "fixture", times, 0, 0, 0));
    last_stat_of(AT_FDCWD, "fixture", 0);
    REC(utimensat, 901, last_stat.st_atime);
    REC(utimensat, 902, last_stat.st_atime_nsec);
    REC(utimensat, 903, last_stat.st_mtime);
    REC(utimensat, 904, last_stat.st_mtime_nsec);
    REC(chdir, 900, SYS(chdir, d13_negative ? "." : "no-such/deeper", 0, 0, 0, 0, 0));
    long fd = open_file();
    REC(fchdir, 900, SYS(fchdir, fd, 0, 0, 0, 0, 0));
    close_fd(last_new_file("run-only", 0100));
    REC(faccessat, 900, SYS(faccessat, AT_FDCWD, "run-only", 1, 0, 0, 0));
    REC(faccessat, 901, SYS(faccessat, AT_FDCWD, "run-only", 4, 0, 0, 0));
    REC(faccessat2, 900, SYS(faccessat2, fd, "", 4, AT_EMPTY_PATH, 0, 0));
    REC(faccessat2, 901, SYS(faccessat2, fd, "", 1, AT_EMPTY_PATH, 0, 0));
    REC(fchmod, 900, SYS(fchmod, fd, 0604, 0, 0, 0, 0));
    REC(fchmod, 901, last_stat_of(AT_FDCWD, "fixture", 0)->st_mode);
    long sub = last_dir("subdir");
    REC(fchmodat, 900, SYS(fchmodat, sub, "entry", 0640, 0, 0, 0));
    REC(fchmodat, 901, last_stat_of(sub, "entry", 0)->st_mode);
    const long uid = SYS(geteuid, 0, 0, 0, 0, 0, 0), gid = SYS(getegid, 0, 0, 0, 0, 0, 0);
    REC(fchown, 900, SYS(fchown, fd, -1, -1, 0, 0, 0));
    last_stat_of(AT_FDCWD, "fixture", 0);
    REC(fchown, 901, last_stat.st_uid);
    REC(fchown, 902, last_stat.st_gid);
    REC(fchownat, 900, SYS(fchownat, sub, "entry", uid, gid, 0, 0));
    last_stat_of(sub, "entry", 0);
    REC(fchownat, 901, last_stat.st_uid == uid && last_stat.st_gid == gid);
    const long mask = SYS(umask, 027, 0, 0, 0, 0, 0);
    REC(umask, 900, SYS(umask, 077, 0, 0, 0, 0, 0));
    REC(umask, 901, SYS(umask, mask, 0, 0, 0, 0, 0));
    close_fd(sub);
    close_fd(fd);
}

static void last_path_names(void) {
    long sub = last_dir("subdir");
    REC(mkdirat, 900, SYS(mkdirat, AT_FDCWD, "absent/child", 0700, 0, 0, 0));
    REC(mkdirat, 901, SYS(mkdirat, AT_FDCWD, "subdir", 0700, 0, 0, 0));
    last_done(SYS(mkdirat, AT_FDCWD, "second", 0700, 0, 0, 0));
    long second = last_dir("second");
    REC(mknodat, 900, SYS(mknodat, sub, "fifo", 0010600, 0, 0, 0));
    REC(mknodat, 901, last_stat_of(sub, "fifo", 0)->st_mode & 0170000);
    REC(linkat, 900, SYS(linkat, sub, "entry", second, "hard", 0, 0));
    const uint64_t inode = last_stat_of(sub, "entry", 0)->st_ino;
    REC(linkat, 901, last_stat_of(second, "hard", 0)->st_ino == inode);
    REC(linkat, 902, last_stat.st_nlink);
    REC(linkat, 903, SYS(linkat, sub, "entry", second, "hard", 0, 0));
    REC(symlinkat, 900, SYS(symlinkat, "entry", sub, "relative", 0, 0, 0));
    long fd = SYS(openat, sub, "relative", O_RDONLY, 0, 0, 0);
    REC(symlinkat, 901, last_file_word(fd, 0));
    close_fd(fd);
    unsigned char target[8] = {0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78};
    REC(readlinkat, 900, SYS(readlinkat, AT_FDCWD, d13_negative ? "subdir/relative" : "link", target, 3, 0, 0));
    REC(readlinkat, 901, little_value(target, 3));
    REC(readlinkat, 902, target[3]);
    REC(readlinkat, 903, SYS(readlinkat, AT_FDCWD, "fixture", target, 3, 0, 0));
    REC(renameat, 900, SYS(renameat, sub, "relative", second, "moved", 0, 0));
    REC(renameat, 901, SYS(newfstatat, sub, "relative", &last_stat, AT_SYMLINK_NOFOLLOW, 0, 0));
    REC(renameat, 902, last_stat_of(second, "moved", AT_SYMLINK_NOFOLLOW)->st_mode & 0170000);
    REC(renameat2, 900, SYS(renameat2, sub, "fifo", second, "hard", 1, 0));
    REC(renameat2, 901, last_stat_of(sub, "fifo", 0)->st_mode & 0170000);
    REC(renameat2, 902, last_stat_of(second, "hard", 0)->st_ino == inode);
    last_done(SYS(mkdirat, second, "empty", 0700, 0, 0, 0));
    REC(unlinkat, 900, SYS(unlinkat, second, "empty", 0, 0, 0, 0));
    REC(unlinkat, 901, SYS(unlinkat, second, "empty", AT_REMOVEDIR, 0, 0, 0));
    REC(unlinkat, 902, SYS(unlinkat, AT_FDCWD, "second", AT_REMOVEDIR, 0, 0, 0));
    REC(unlinkat, 903, SYS(unlinkat, second, "hard", AT_REMOVEDIR, 0, 0, 0));
    close_fd(second);
    close_fd(sub);
}

/* Two calls of the same kind about one directory: by name and by descriptor. */
struct last_statfs { long type, bsize; uint64_t blocks, bfree, bavail, files, ffree; int32_t fsid[2]; long namelen, frsize, flags, spare[4]; };
_Static_assert(sizeof(struct last_statfs) == 120, "AArch64 statfs");

static void last_directory_queries(void) {
    static struct last_statfs named, held;
    long sub = last_dir("subdir");
    REC(statfs, 900, SYS(statfs, "subdir", &named, 0, 0, 0, 0));
    REC(statfs, 901, named.type != 0 && named.bsize > 0 && named.namelen >= 255);
    REC(fstatfs, 900, SYS(fstatfs, sub, &held, 0, 0, 0, 0));
    REC(fstatfs, 901, held.type == named.type && held.bsize == named.bsize && held.blocks == named.blocks && held.namelen == named.namelen);
    REC(statfs, 902, SYS(statfs, "absent", &named, 0, 0, 0, 0));
    static struct statx sx;
    long fd = open_file();
    REC(statx, 900, SYS(statx, fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_INO, &sx, 0));
    REC(statx, 901, sx.stx_mode);
    REC(statx, 902, sx.stx_size);
    REC(statx, 903, sx.stx_ino);
    REC(statx, 904, SYS(statx, fd, "", 0, STATX_SIZE, &sx, 0));
    close_fd(fd);
    /* 24, 24 and 32 bytes in any order: one entry at a time fits. */
    static unsigned char entries[32];
    if (d13_negative) last_done(SYS(mknodat, sub, "b", 0010600, 0, 0, 0));
    REC(getdents64, 900, SYS(getdents64, sub, entries, 16, 0, 0, 0));
    long bytes = 0, calls = 0, got;
    while ((got = SYS(getdents64, sub, entries, sizeof(entries), 0, 0, 0)) > 0 && calls < 8) {
        bytes += got;
        ++calls;
    }
    REC(getdents64, 901, calls);
    REC(getdents64, 902, bytes);
    REC(getdents64, 903, got);
    last_done(SYS(fchdir, sub, 0, 0, 0, 0, 0));
    static char path[4096];
    path[0] = 'Q';
    REC(getcwd, 900, SYS(getcwd, path, 7, 0, 0, 0, 0));
    REC(getcwd, 901, path[0]);
    long length = SYS(getcwd, path, sizeof(path), 0, 0, 0, 0);
    REC(getcwd, 902, length > 8 && !path[length - 1] && b6_has_prefix(path + length - 8, "/subdir"));
    close_fd(sub);
}

static void last_extended_attributes(void) {
    static const char one[] = "user.last", two[] = "user.l2", three[] = "user.third";
    unsigned char value[8] = {0};
    long fd = open_file();
    REC(fsetxattr, 900, SYS(fsetxattr, fd, one, "ab", 2, 1, 0));
    REC(fsetxattr, 901, SYS(fsetxattr, fd, one, "ab", 2, d13_negative ? 0 : 1, 0));
    REC(fsetxattr, 902, SYS(fsetxattr, fd, one, "xyz", 3, 2, 0));
    REC(fsetxattr, 903, SYS(fsetxattr, fd, "user.absent", "x", 1, 2, 0));
    REC(fgetxattr, 900, SYS(fgetxattr, fd, one, 0, 0, 0, 0));
    REC(getxattr, 900, SYS(getxattr, "fixture", one, 0, 0, 0, 0));
    REC(getxattr, 901, SYS(getxattr, "fixture", one, value, 2, 0, 0));
    REC(lsetxattr, 900, SYS(lsetxattr, "fixture", two, "Q", 1, 0, 0));
    REC(lsetxattr, 901, SYS(lsetxattr, "link", two, "Q", 1, 0, 0));
    REC(lgetxattr, 900, SYS(lgetxattr, "fixture", two, value, sizeof(value), 0, 0));
    REC(lgetxattr, 901, value[0]);
    REC(lgetxattr, 902, SYS(lgetxattr, "link", one, value, sizeof(value), 0, 0) < 0);
    static char names[3][256];
    const long by_path = SYS(listxattr, "fixture", names[0], sizeof(names[0]), 0, 0, 0);
    REC(listxattr, 900, by_path);
    const long by_link = SYS(llistxattr, "fixture", names[1], sizeof(names[1]), 0, 0, 0);
    REC(llistxattr, 900, by_link);
    const long by_fd = SYS(flistxattr, fd, names[2], sizeof(names[2]), 0, 0, 0);
    REC(flistxattr, 900, by_fd);
    int found[3] = {0, 0, 0};
    for (unsigned k = 0; k < 3; ++k)
        for (long i = 0; i < by_path; ++i)
            if (i == 0 || !names[k][i - 1])
                found[k] += same_string(names[k] + i, one) + 16 * same_string(names[k] + i, two);
    REC(listxattr, 901, found[0]);
    REC(llistxattr, 901, found[1]);
    REC(flistxattr, 901, found[2]);
    REC(listxattr, 902, SYS(listxattr, "fixture", names[0], 4, 0, 0, 0));
    REC(removexattr, 900, SYS(removexattr, "fixture", one, 0, 0, 0, 0));
    REC(removexattr, 901, SYS(getxattr, "fixture", one, 0, 0, 0, 0));
    REC(removexattr, 902, SYS(removexattr, "fixture", one, 0, 0, 0, 0));
    REC(lremovexattr, 900, SYS(lremovexattr, "fixture", two, 0, 0, 0, 0));
    REC(lremovexattr, 901, SYS(lremovexattr, "fixture", two, 0, 0, 0, 0));
    last_done(SYS(fsetxattr, fd, three, "t", 1, 0, 0));
    REC(fremovexattr, 900, SYS(fremovexattr, fd, three, 0, 0, 0, 0));
    REC(fremovexattr, 901, SYS(fgetxattr, fd, three, 0, 0, 0, 0));
    close_fd(fd);
}

static void last_open_flags(void) {
    const long unknown = 0x20000000;  /* No kernel has given this bit a meaning. */
    long fd = SYS(openat, AT_FDCWD, "fixture", O_RDONLY | FASYNC, 0, 0, 0);
    REC(openat, 900, fd >= 0 ? 1 : fd);
    REC(openat, 901, flags_of(fd) & FASYNC);
    if (fd >= 0) close_fd(fd);
    REC(openat, 902, last_opened(SYS(openat, AT_FDCWD, d13_negative ? "fixture" : 0, O_RDONLY, 0, 0, 0)));
    fd = SYS(openat, AT_FDCWD, "fixture", O_RDONLY | unknown, 0, 0, 0);
    REC(openat, 903, fd >= 0 ? 1 : fd);
    REC(openat, 904, flags_of(fd) & unknown);
    if (fd >= 0) close_fd(fd);
    const long mask = SYS(umask, 0, 0, 0, 0, 0, 0);
    close_fd(last_new_file("set-group", 02750));
    SYS(umask, mask, 0, 0, 0, 0, 0);
    REC(openat, 905, last_stat_of(AT_FDCWD, "set-group", 0)->st_mode);
    fd = open_file();
    const long before = flags_of(fd);
    REC(fcntl, 900, SYS(fcntl, fd, F_SETFL, O_NOFOLLOW | O_NONBLOCK, 0, 0, 0));
    REC(fcntl, 901, flags_of(fd) ^ before);
    REC(fcntl, 902, SYS(fcntl, fd, F_SETFL, unknown, 0, 0, 0));
    REC(fcntl, 903, flags_of(fd) ^ before);
    close_fd(fd);
}

/* A name that ends in /libc++.so has a meaning of its own in the translator: a
 * linker script there is replaced by the system's library. An app's real library,
 * and any other name, is just that file. */
static long last_named_content(const char *path, const void *bytes, unsigned long size, long mode) {
    long fd = last_new_file(path, 0600);
    if (SYS(write, fd, bytes, size, 0, 0, 0) != (long)size) finish(204);
    last_done(SYS(fchmod, fd, mode, 0, 0, 0, 0));
    close_fd(fd);
    fd = SYS(openat, AT_FDCWD, path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return fd;
    const long value = (long)last_file_word(fd, 0);
    close_fd(fd);
    return value;
}

static void last_library_names(void) {
    static const char *const directories[] = {"elf", "other", "locked", "absent-one"};
    for (unsigned i = 0; i < 3; ++i) last_done(SYS(mkdirat, AT_FDCWD, directories[i], 0700, 0, 0, 0));
    REC(openat, 900, last_named_content("elf/libc++.so", "\177ELF\2\1\1\7", 8, 0600));
    REC(openat, 901, last_named_content("other/xlibc++.so", "INPUT(-l", 8, 0600));
    REC(openat, 902, last_named_content("locked/libc++.so", "\1\0\0\0\0\0\0\0", 8, d13_negative ? 0400 : 0));
    REC(openat, 903, SYS(openat, AT_FDCWD, "absent-one/libc++.so", O_RDONLY, 0, 0, 0));
    REC(openat, 904, last_named_content("other/linker64", "\1\2\3\4\5\6\7\10", 8, 0600));
}

static void last_library_name_short(void) {
    last_done(SYS(mkdirat, AT_FDCWD, "short", 0700, 0, 0, 0));
    REC(openat, 900, last_named_content("short/libc++.so", "abc", 3, d13_negative ? 0 : 0600));
}

static void last_library_name_directory(void) {
    /* The first bytes of a directory cannot be read. It still opens. */
    if (!d13_negative) last_done(SYS(mkdirat, AT_FDCWD, "subdir/libc++.so", 0700, 0, 0, 0));
    REC(openat, 900, last_opened(SYS(openat, AT_FDCWD, "subdir/libc++.so", O_RDONLY, 0, 0, 0)));
}

static void last_main_image_path(void) {
    /* The name that the kernel gives for the own program opens the own program. */
    static char path[512];
    long length = SYS(readlinkat, AT_FDCWD, "/proc/self/exe", path, sizeof(path) - 1, 0, 0);
    if (length <= 0 || length >= (long)sizeof(path) - 1) finish(205);
    path[length] = 0;
    int own = 0;
    REC(openat, 900, path[0] == '/');
    REC(openat, 901, s2_image(d13_negative ? "fixture" : path, O_RDONLY, &own));
    REC(openat, 902, own);
    REC(newfstatat, 900, SYS(newfstatat, AT_FDCWD, path, &last_stat, 0, 0, 0));
    REC(newfstatat, 901, last_stat.st_ino);
    REC(newfstatat, 902, last_stat.st_size);
}

static void last_cpuinfo(void) {
    /* Outside Android this is the host's own list, one block per processor. */
    static char text[4096];
    static char line[16];
    long fd = SYS(openat, AT_FDCWD, d13_negative ? "/proc/stat" : "/proc/cpuinfo", O_RDONLY, 0, 0, 0), got;
    unsigned used = 0, processors = 0;
    REC(openat, 900, fd >= 0 ? 1 : fd);
    while ((got = SYS(read, fd, text, sizeof(text), 0, 0, 0)) > 0)
        for (long i = 0; i < got; ++i) {
            if (text[i] == '\n') {
                line[used] = 0;
                processors += b6_has_prefix(line, "processor");
                used = 0;
            } else if (used + 1 < sizeof(line)) {
                line[used++] = text[i];
            }
        }
    REC(openat, 901, processors);
    if (fd >= 0) close_fd(fd);
}
