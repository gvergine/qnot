/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Compares local and remote behaviour. A case makes calls below a path and
 * writes what they return in a trace: status, errno, data, fields of struct
 * stat. It runs once on a local path and once on a path of another node, with
 * the same kind of file or device. The traces must be the same.
 *
 * A case with a known difference names it. It passes also if the traces
 * differ, and then prints "known" with the difference.
 */
#include "qnot_equal.h"

#include "testrm/qnot_testrm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <share.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include <sys/acl.h>
#include <sys/dcmd_all.h>
#include <sys/dcmd_chr.h>
#include <sys/file.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define LINES 400

struct trace {
    int  n;
    char line[LINES][160];
};

static struct trace *g_trace;
static const char   *g_case;
static char          g_buf[3 << 20];

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    va_list ap;
    if (g_trace->n == LINES)
        return;
    va_start(ap, fmt);
    vsnprintf(g_trace->line[g_trace->n++], sizeof g_trace->line[0], fmt, ap);
    va_end(ap);
}

static long result(const char *what, long r)
{
    int err = errno;
    note("%s = %ld %s", what, r, r < 0 ? strerror(err) : "");
    errno = err;
    return r;
}

/* Note a call, its result and errno. */
#define T(call) (errno = 0, result(#call, (long)(call)))

/* The same for open(), without the number of the descriptor. */
static int opened(const char *what, int fd)
{
    note("%s: %s", what, fd < 0 ? strerror(errno) : "ok");
    return fd;
}
#define OPEN(...) opened("open(" #__VA_ARGS__ ")", open(__VA_ARGS__))

static void data(const char *what, const void *buf, size_t len)
{
    const unsigned char *p = buf;
    uint32_t sum = 5381;
    char text[33] = "";
    for (size_t i = 0; i < len; i++)
        sum = sum * 33 + p[i];
    for (size_t i = 0; i < len && i < 16; i++)
        snprintf(text + 2 * i, 3, "%02x", p[i]);
    note("%s: %zu bytes, sum %08x, %s", what, len, (unsigned)sum, text);
}

/* The path stays valid for the next 255 calls: longer than a case. */
static const char *at(const char *dir, const char *name)
{
    static char *path[256];
    static int k;
    k = (k + 1) % 256;
    free(path[k]);
    if (asprintf(&path[k], "%s/%s", dir, name) < 0)
        abort();
    return path[k];
}

/* Everything but what must differ: device, serial number, times. */
static void stats(const char *what, const struct stat *st, bool size)
{
    time_t now = time(NULL);
    note("%s: mode %o nlink %u uid %d gid %d size %lld blocksize %ld nblocks %ld "
         "blksize %ld recent %d%d%d", what, (unsigned)st->st_mode,
         (unsigned)st->st_nlink, (int)st->st_uid, (int)st->st_gid,
         size ? (long long)st->st_size : 0, (long)st->st_blocksize,
         size ? (long)st->st_nblocks : 0, (long)st->st_blksize,
         llabs((long long)(now - st->st_mtime)) < 100000,
         llabs((long long)(now - st->st_ctime)) < 100000,
         llabs((long long)(now - st->st_atime)) < 100000);
}

static void stat_of(const char *path)
{
    struct stat st;
    memset(&st, 0, sizeof st);
    if (T(stat(path, &st)) == 0)
        stats("stat", &st, true);
}

static void fill(size_t len)
{
    for (size_t i = 0; i < len; i++)
        g_buf[i] = (char)(i * 7 + (i >> 8));
}

static void make(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
        note("cannot make a file: %s", strerror(errno));
    close(fd);
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

static void f_open(const char *d)
{
    const char *f = at(d, "eq"), *none = at(d, "none");
    int fd;

    unlink(f);
    OPEN(none, O_RDONLY);
    OPEN(at(none, "x"), O_RDWR | O_CREAT, 0644);
    close(OPEN(f, O_RDWR | O_CREAT | O_EXCL, 0640));
    stat_of(f);
    OPEN(f, O_RDWR | O_CREAT | O_EXCL, 0640);
    OPEN(at(f, "x"), O_RDONLY);
    OPEN(f, O_RDONLY | O_DIRECTORY);
    OPEN(d, O_WRONLY);
    OPEN(d, O_RDWR | O_CREAT, 0644);
    make(f, "hello");
    close(OPEN(f, O_WRONLY | O_TRUNC));
    stat_of(f);
    for (int flags = 0; flags < 3; flags++) {
        static const int acc[] = { O_RDONLY, O_WRONLY, O_RDWR };
        fd = OPEN(f, acc[flags] | O_NONBLOCK | O_APPEND);
        T(fcntl(fd, F_GETFL) & (O_ACCMODE | O_NONBLOCK | O_APPEND | O_SYNC));
        T(fcntl(fd, F_SETFL, 0));
        T(fcntl(fd, F_GETFL) & (O_ACCMODE | O_NONBLOCK | O_APPEND | O_SYNC));
        T(read(fd, g_buf, 1));
        T(write(fd, "x", 1));
        T(isatty(fd));
        T(close(fd));
        T(close(fd));
    }
    T(unlink(f));
    T(unlink(f));
}

static void f_readwrite(const char *d)
{
    const char *f = at(d, "eq");
    struct iovec v[3];
    int fd = OPEN(f, O_RDWR | O_CREAT | O_TRUNC, 0644);

    SETIOV(&v[0], g_buf, 3);
    SETIOV(&v[1], g_buf + 100, 0);
    SETIOV(&v[2], g_buf + 200, 4);
    fill(100000);
    T(write(fd, g_buf, 0));
    T(write(fd, g_buf, 1));
    T(write(fd, g_buf, 70000));
    T(read(fd, g_buf, 10));
    T(lseek(fd, 0, SEEK_CUR));
    T(lseek(fd, -10, SEEK_END));
    T(read(fd, g_buf, 100));
    data("the end", g_buf, 10);
    T(read(fd, g_buf, 0));
    T(lseek(fd, 100, SEEK_END));
    T(read(fd, g_buf, 10));
    T(write(fd, "hole", 4));
    T(lseek(fd, -1, SEEK_SET));
    T(lseek(fd, 0, 99));
    T(lseek(fd, 70000, SEEK_SET));
    memset(g_buf, 'z', 200);
    T(read(fd, g_buf, 200));
    data("with a hole", g_buf, 105);
    T(pread(fd, g_buf, 10, 5));
    data("pread", g_buf, 10);
    T(pread(fd, g_buf, 10, 1000000));
    T(pread(fd, g_buf, 10, -1));
    T(pwrite(fd, "pwrite", 6, 3));
    T(lseek(fd, 0, SEEK_CUR));
    T(lseek(fd, 0, SEEK_SET));
    T(writev(fd, v, 3));
    T(lseek(fd, 0, SEEK_SET));
    T(readv(fd, v, 3));
    data("readv 1", g_buf, 3);
    data("readv 3", g_buf + 200, 4);
    int two = dup(fd);
    T(lseek(two, 12, SEEK_SET));
    T(lseek(fd, 0, SEEK_CUR));
    close(two);
    T(fsync(fd));
    T(fdatasync(fd));
    T(ftruncate(fd, 5));
    T(lseek(fd, 0, SEEK_END));
    T(ftruncate(fd, 5000));
    T(ftruncate(fd, -1));
    T(pread(fd, g_buf, 6000, 0));
    data("grown", g_buf, 5000);
    T(posix_fallocate(fd, 0, 10000));
    struct stat st;
    T(fstat(fd, &st));
    stats("fstat", &st, true);
    T(unlink(f));
    T(fstat(fd, &st));
    stats("after unlink", &st, true);
    T(pread(fd, g_buf, 3, 0));
    T(close(fd));
    T(read(fd, g_buf, 1));
}

/* Up to 1 MiB, with the label, goes in one message. */
static void f_large(const char *d)
{
    const char *f = at(d, "eq");
    static const size_t sizes[] = { 4096, 65536, 1000000, (1 << 20) - 1000 };
    int fd = OPEN(f, O_RDWR | O_CREAT | O_TRUNC, 0644);

    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        fill(sizes[i]);
        T(pwrite(fd, g_buf, sizes[i], 0));
        memset(g_buf, 0, sizes[i]);
        T(pread(fd, g_buf, sizes[i], 0));
        data("back", g_buf, sizes[i]);
    }
    close(fd);
    unlink(f);
}

static void f_over(const char *d)
{
    const char *f = at(d, "eq");
    int fd = OPEN(f, O_RDWR | O_CREAT | O_TRUNC, 0644);
    T(write(fd, g_buf, sizeof g_buf));
    T(ftruncate(fd, sizeof g_buf));
    T(pread(fd, g_buf, sizeof g_buf, 0));
    close(fd);
    unlink(f);
}

static void f_names(const char *d)
{
    const char *f = at(d, "eq"), *g = at(d, "eq2");
    char dir[PATH_MAX], text[PATH_MAX], name[400];
    struct stat st;

    snprintf(dir, sizeof dir, "%s/eqdir", d);
    make(f, "one");
    T(mkdir(dir, 0750));
    T(mkdir(dir, 0750));
    stat_of(dir);
    T(mkdir(at(f, "x"), 0755));
    T(rmdir(f));
    T(unlink(dir));
    T(link(f, at(dir, "hard")));
    T(link(f, at(dir, "hard")));
    T(link(dir, g));
    stat_of(f);
    T(rmdir(dir));
    T(rename(f, dir));
    T(rename(dir, f));
    T(rename(at(d, "none"), g));
    T(rename(at(dir, "hard"), g));
    T(rename(f, f));
    T(symlink("eq", at(dir, "up")));
    T(symlink("../eq", at(dir, "link")));
    T(symlink("../eq", at(dir, "link")));
    T(symlink("loop", at(dir, "loop")));
    T(symlink("", at(dir, "empty")));
    memset(text, 'Z', 20);
    T(readlink(at(dir, "link"), text, sizeof text));
    data("link text", text, 8);
    memset(text, 'Z', 20);
    T(readlink(at(dir, "link"), text, 3));
    data("link text", text, 5);
    T(readlink(f, text, sizeof text));
    T(readlink(at(d, "none"), text, sizeof text));
    stat_of(at(dir, "link"));
    stat_of(at(dir, "up"));
    stat_of(at(dir, "loop"));
    T(lstat(at(dir, "link"), &st));
    stats("lstat", &st, true);
    close(OPEN(at(dir, "link"), O_RDONLY | O_NOFOLLOW));
    close(OPEN(at(dir, "link"), O_RDONLY));
    memset(name, 'n', sizeof name);
    name[399] = '\0';
    T(stat(at(d, name), &st));
    OPEN(at(d, name), O_RDWR | O_CREAT, 0644);
    stat_of(at(dir, "."));
    stat_of(at(dir, "/"));
    stat_of(at(f, "/"));
    T(access(f, R_OK | W_OK));
    T(access(f, X_OK));
    T(access(at(d, "none"), F_OK));
    T(access(dir, X_OK));
    T(unlink(at(dir, "up")));
    T(unlink(at(dir, "link")));
    T(unlink(at(dir, "loop")));
    T(unlink(at(dir, "empty")));
    T(remove(dir));
    T(remove(f));
    T(unlink(g));
}

static void f_dotdot(const char *d)
{
    struct stat st;
    T(mkdir(at(d, "eqdir"), 0755));
    T(stat(at(d, "eqdir/.."), &st));
    T(rmdir(at(d, "eqdir")));
}

static int by_name(const void *a, const void *b)
{
    return strcmp(a, b);
}

static void f_list(const char *d)
{
    char dir[PATH_MAX], name[8][32];
    struct dirent *e;
    int n = 0;

    snprintf(dir, sizeof dir, "%s/eqlist", d);
    T(mkdir(dir, 0755));
    for (int i = 0; i < 5; i++) {
        snprintf(name[0], sizeof name[0], "entry%d", i);
        make(at(dir, name[0]), "x");
    }
    DIR *dp = opendir(dir);
    note("opendir: %s", dp ? "ok" : strerror(errno));
    while (dp && (e = readdir(dp)) != NULL && n < 8)
        snprintf(name[n++], sizeof name[0], "%.31s", e->d_name);
    qsort(name, (size_t)n, sizeof name[0], by_name);
    for (int i = 0; i < n; i++)
        note("entry %s", name[i]);
    rewinddir(dp);
    n = 0;
    while ((e = readdir(dp)) != NULL)
        n++;
    note("again: %d", n);
    rewinddir(dp);
    (void)readdir(dp);
    (void)readdir(dp);
    long pos = telldir(dp);
    e = readdir(dp);
    snprintf(name[0], sizeof name[0], "%.31s", e ? e->d_name : "-");
    while (readdir(dp))
        ;
    seekdir(dp, pos);
    e = readdir(dp);
    note("seekdir: %s", e && strcmp(e->d_name, name[0]) == 0 ? "same" : "differs");
    closedir(dp);
    int fd = OPEN(dir, O_RDONLY);
    T(read(fd, g_buf, 5));
    T(write(fd, "x", 1));
    struct stat st;
    T(fstat(fd, &st));
    stats("fstat", &st, true);
    close(fd);
    T(rmdir(dir));
    for (int i = 0; i < 5; i++) {
        snprintf(name[0], sizeof name[0], "entry%d", i);
        unlink(at(dir, name[0]));
    }
    T(rmdir(dir));
    note("opendir: %s", opendir(dir) ? "ok" : strerror(errno));
}

static void f_attributes(const char *d)
{
    const char *f = at(d, "eq");
    struct timespec ts[2] = { { 1000000000, 0 }, { 1100000000, 0 } };
    struct stat st;

    make(f, "text");
    int fd = OPEN(f, O_RDWR);
    T(fchmod(fd, 04751));
    stat_of(f);
    T(chmod(f, 01666));
    stat_of(f);
    T(chown(f, 100, 200));
    stat_of(f);
    T(fchown(fd, (uid_t)-1, 300));
    stat_of(f);
    T(utimensat(AT_FDCWD, f, ts, 0));
    T(stat(f, &st));
    note("times %lld %lld", (long long)st.st_atime, (long long)st.st_mtime);
    T(futimens(fd, NULL));
    stat_of(f);
    T(chmod(at(d, "none"), 0644));
    T(fpathconf(fd, _PC_NAME_MAX));
    T(fpathconf(fd, _PC_LINK_MAX));
    T(fpathconf(fd, _PC_PIPE_BUF));
    T(fpathconf(fd, _PC_CHOWN_RESTRICTED));
    T(fpathconf(fd, 9999));
    T(pathconf(d, _PC_NO_TRUNC));
    int flags = -1;
    T(devctl(fd, DCMD_ALL_GETFLAGS, &flags, sizeof flags, NULL));
    note("flags %#x", (unsigned)flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
    struct statvfs v;
    T(statvfs(f, &v));
    note("statvfs %lu %lu %llu %lu %.16s", v.f_bsize, v.f_frsize,
         (unsigned long long)v.f_blocks, v.f_namemax, v.f_basetype);
    T(fstatvfs(fd, &v));
    close(fd);
    unlink(f);
}

/* Of a symbolic link itself. Nothing may change the file. */
static void f_link_attributes(const char *d)
{
    const char *f = at(d, "eq"), *l = at(d, "eqlink");
    struct timespec ts[2] = { { 1000000000, 0 }, { 1100000000, 0 } };
    struct stat st;

    make(f, "text");
    (void)chmod(f, 0644);
    T(symlink("eq", l));
    T(lchown(l, 100, 200));
    T(utimensat(AT_FDCWD, l, ts, AT_SYMLINK_NOFOLLOW));
    T(fchmodat(AT_FDCWD, l, 0600, AT_SYMLINK_NOFOLLOW));
    T(lstat(l, &st));
    note("link: uid %d gid %d time %lld", (int)st.st_uid, (int)st.st_gid,
         (long long)st.st_mtime);
    T(stat(l, &st));
    note("file: uid %d gid %d mode %o, %s", (int)st.st_uid, (int)st.st_gid,
         (unsigned)st.st_mode, st.st_mtime == 1100000000 ? "changed" : "same time");
    T(lchown(f, 100, 200));
    stat_of(f);
    T(unlink(l));
    T(unlink(f));
}

/* As another user: what the owner, the group and others may do. */
static void f_permissions(const char *d)
{
    char dir[PATH_MAX], f[PATH_MAX + 8];
    static const mode_t modes[] = { 0600, 0640, 0604, 0444, 0222, 0700 };
    static const uid_t owner[] = { 0, 100 };

    snprintf(dir, sizeof dir, "%s/eqperm", d);
    snprintf(f, sizeof f, "%s/f", dir);
    T(mkdir(dir, 0755));
    for (int o = 0; o < 2; o++) {
        for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
            make(f, "text");
            (void)chmod(f, modes[i]);
            (void)chown(f, owner[o], 100);
            note("mode %o owner %d", (unsigned)modes[i], (int)owner[o]);
            (void)setegid(100);
            (void)seteuid(100);
            close(OPEN(f, O_RDONLY));
            close(OPEN(f, O_WRONLY));
            close(OPEN(f, O_RDWR | O_TRUNC));
            T(access(f, R_OK));
            T(chmod(f, modes[i]));
            note("chown to itself %s", chown(f, 100, 100) ? "fails" : "ok");
            note("chown to another %s", chown(f, 101, 100) ? "fails" : "ok");
            T(truncate(f, 1));
            T(utime(f, NULL));
            T(unlink(f));
            (void)seteuid(0);
            (void)setegid(0);
        }
    }
    (void)chmod(dir, 01777);
    make(f, "text");
    (void)seteuid(100);
    note("sticky directory");
    T(unlink(f));
    T(rename(f, at(dir, "g")));
    close(OPEN(at(dir, "own"), O_RDWR | O_CREAT, 0644));
    stat_of(at(dir, "own"));
    T(mkdir(at(dir, "owndir"), 0755));
    stat_of(at(dir, "owndir"));
    T(unlink(at(dir, "own")));
    T(rmdir(at(dir, "owndir")));
    (void)seteuid(0);
    (void)chmod(dir, 0700);
    (void)seteuid(100);
    note("closed directory");
    stat_of(f);
    OPEN(f, O_RDONLY);
    OPEN(dir, O_RDONLY);
    (void)seteuid(0);
    T(unlink(f));
    T(rmdir(dir));
}

/* What additional groups and access control lists give to another user. */
static void f_groups(const char *d)
{
    static const gid_t groups[] = { 300, 301 };
    static const char *const lists[] = {
        "user::rw-\nuser:100:r--\ngroup::---\nmask::r--\nother::---\n",
        "user::rw-\ngroup::---\ngroup:301:rw-\nmask::rw-\nother::---\n",
        "user::rw-\nuser:100:rw-\ngroup::rw-\nmask::r--\nother::rw-\n",
        "user::rw-\nuser:100:---\ngroup::rw-\nmask::rw-\nother::rw-\n",
        "user::rw-\nuser:101:rw-\ngroup::---\ngroup:302:rw-\nmask::rw-\nother::---\n",
    };
    gid_t before[NGROUPS_MAX];
    int nbefore = getgroups(NGROUPS_MAX, before);
    const char *f = at(d, "eqgroups");

    for (int i = 0; i < 8; i++) {
        make(f, "text");
        if (i < 3) {                    /* groups 300, 301, 302 */
            note("group %d", 300 + i);
            (void)chown(f, 0, (gid_t)(300 + i));
            (void)chmod(f, 0640);
        } else {
            acl_t acl = acl_from_text(lists[i - 3]), back;
            note("list %d%s", i - 3, acl ? "" : " is not valid");
            T(acl_set_file(f, ACL_TYPE_ACCESS, acl));
            if ((back = acl_get_file(f, ACL_TYPE_ACCESS)) != NULL) {
                char *text = acl_to_text(back, NULL);
                for (char *p = text; p && *p; p++)
                    *p = *p == '\n' ? ' ' : *p;
                note("is %s", text ? text : "-");
                acl_free(text);
                acl_free(back);
            }
            acl_free(acl);
        }
        stat_of(f);
        (void)setgroups(2, groups);
        (void)setegid(100);
        (void)seteuid(100);
        close(OPEN(f, O_RDONLY));
        close(OPEN(f, O_WRONLY));
        T(access(f, R_OK));
        T(chmod(f, 0666));
        (void)seteuid(0);
        (void)setegid(0);
        (void)setgroups(nbefore > 0 ? nbefore : 0, before);
        T(unlink(f));
    }
}

static void f_chown(const char *d)
{
    const char *f = at(d, "eq");
    make(f, "text");
    (void)seteuid(100);
    T(chown(f, 100, 100));
    (void)seteuid(0);
    T(unlink(f));
}

/* Of the open file. */
static void f_flock(const char *d)
{
    const char *f = at(d, "eq");
    make(f, "0123456789");
    int a = OPEN(f, O_RDWR), b = OPEN(f, O_RDWR);
    T(flock(a, LOCK_EX));
    T(flock(b, LOCK_EX | LOCK_NB));
    T(flock(b, LOCK_SH | LOCK_NB));
    T(flock(a, LOCK_UN));
    T(flock(b, LOCK_EX | LOCK_NB));
    close(b);
    T(flock(a, LOCK_SH | LOCK_NB));
    close(a);
    unlink(f);
}

static void f_locks(const char *d)
{
    const char *f = at(d, "eq");
    make(f, "0123456789");
    int a = OPEN(f, O_RDWR), b = OPEN(f, O_RDWR);
    struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 5 };

    T(fcntl(a, F_SETLK, &l));
    l.l_type = F_WRLCK;
    T(fcntl(b, F_GETLK, &l));
    note("type %d start %lld len %lld", l.l_type, (long long)l.l_start,
         (long long)l.l_len);
    pid_t child = fork();
    if (child == 0) {
        struct flock c = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 5 };
        int fd = open(f, O_RDWR);
        _exit(fcntl(fd, F_SETLK, &c) == 0 ? 0 : errno);
    }
    int status = 0;
    waitpid(child, &status, 0);
    note("another process: %s", strerror(WEXITSTATUS(status)));
    l = (struct flock){ .l_type = F_UNLCK, .l_whence = SEEK_SET };
    T(fcntl(a, F_SETLK, &l));
    T(lockf(a, F_TLOCK, 3));
    close(a);
    close(b);
    unlink(f);
}

static void f_mmap(const char *d)
{
    const char *f = at(d, "eq");
    make(f, "mapped");
    int fd = OPEN(f, O_RDONLY);
    void *p = mmap(NULL, 6, PROT_READ, MAP_SHARED, fd, 0);
    note("mmap: %s", p == MAP_FAILED ? strerror(errno) : "ok");
    if (p != MAP_FAILED) {
        data("mapped", p, 6);
        munmap(p, 6);
    }
    close(fd);
    unlink(f);
}

/* ------------------------------------------------------------------ */
/* FIFOs                                                               */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_pipe;

static void on_pipe(int sig)
{
    (void)sig;
    g_pipe++;
}

static void p_fifo(const char *d)
{
    const char *f = at(d, "eqfifo");
    struct stat st;
    struct pollfd p = { .events = POLLIN | POLLOUT };

    unlink(f);
    T(mkfifo(f, 0640));
    T(mkfifo(f, 0640));
    stat_of(f);
    OPEN(f, O_WRONLY | O_NONBLOCK);
    int r = OPEN(f, O_RDONLY | O_NONBLOCK);
    T(read(r, g_buf, 10));
    int w = OPEN(f, O_WRONLY | O_NONBLOCK);
    T(read(r, g_buf, 10));
    T(write(r, "x", 1));
    T(read(w, g_buf, 1));
    T(write(w, "fifo", 4));
    T(fstat(r, &st));
    note("size %lld", (long long)st.st_size);
    p.fd = r;
    T(poll(&p, 1, 0));
    note("reader: revents %#x", (unsigned)p.revents);
    p.fd = w;
    T(poll(&p, 1, 0));
    note("writer: revents %#x", (unsigned)p.revents);
    T(read(r, g_buf, 2));
    data("read", g_buf, 2);
    T(read(r, g_buf, 10));
    data("read", g_buf, 2);
    T(lseek(r, 0, SEEK_SET));
    T(pread(r, g_buf, 1, 0));
    T(fpathconf(r, _PC_PIPE_BUF));
    /* Until it is full. */
    long total = 0;
    ssize_t n;
    while ((n = write(w, g_buf, 1000)) > 0)
        total += n;
    note("full after %ld: %s", total, strerror(errno));
    p.fd = w;
    T(poll(&p, 1, 0));
    note("full: revents %#x", (unsigned)p.revents);
    close(w);
    while ((n = read(r, g_buf, 100000)) > 0)
        total -= n;
    note("%ld left, then %zd", total, n);
    p.fd = r;
    T(poll(&p, 1, 0));
    note("no writer: revents %#x", (unsigned)p.revents);
    close(r);
    T(unlink(f));
}

static void p_fifo_close(const char *d)
{
    const char *f = at(d, "eqfifo");

    unlink(f);
    T(mkfifo(f, 0640));
    int r = OPEN(f, O_RDONLY | O_NONBLOCK);
    int w = OPEN(f, O_WRONLY | O_NONBLOCK);
    close(r);
    signal(SIGPIPE, on_pipe);
    g_pipe = 0;
    T(write(w, "x", 1));
    note("SIGPIPE: %d", (int)g_pipe);
    signal(SIGPIPE, SIG_DFL);
    close(w);
    T(unlink(f));
}

/* ------------------------------------------------------------------ */
/* /dev/qnot-test                                                      */
/* ------------------------------------------------------------------ */

#define PATTERN 0xa5

static struct test_block g_block;

static void block_fill(void)
{
    g_block.seq = 9;
    for (size_t i = 0; i < TEST_BLOCK; i++)
        g_block.data[i] = (uint8_t)(i * 5 + (i >> 8));
}

static void d_devctl(const char *path)
{
    int fd = OPEN(path, O_RDWR), info;
    uint32_t v;

    info = -5;
    T(devctl(fd, DCMD_TEST_NONE, NULL, 0, &info));
    note("status %d", info);
    block_fill();
    info = -5;
    T(devctl(fd, DCMD_TEST_TO, &g_block, sizeof g_block, &info));
    note("status %d", info);
    data("block", &g_block, sizeof g_block);
    memset(&g_block, PATTERN, sizeof g_block);
    info = -5;
    T(devctl(fd, DCMD_TEST_FROM, &g_block, sizeof g_block, &info));
    note("status %d", info);
    data("block", &g_block, sizeof g_block);
    block_fill();
    T(devctl(fd, (int)DCMD_QNOT_TEST, &g_block, sizeof g_block, NULL));
    data("block", &g_block, sizeof g_block);
    memset(&g_block, PATTERN, sizeof g_block);
    T(devctl(fd, DCMD_TEST_FROM, &g_block, 50, &info));
    data("small buffer", &g_block, 100);
    T(devctl(fd, DCMD_TEST_TO, &g_block, 50, &info));
    v = EDOM;
    info = -5;
    T(devctl(fd, (int)DCMD_TEST_ERROR, &v, sizeof v, &info));
    note("status %d, value %u", info, (unsigned)v);
    T(devctl(fd, __DION(_DCMD_MISC, 0x70), NULL, 0, &info));
    T(devctl(fd, __DIOF(_DCMD_MISC, 0x70, uint32_t), &v, sizeof v, &info));
    T(devctl(fd, DCMD_ALL_GETFLAGS, &info, sizeof info, NULL));
    note("flags %#x", (unsigned)info);
    T(devctl(-1, DCMD_TEST_NONE, NULL, 0, &info));
    T(tcgetattr(fd, (struct termios *)g_buf));
    close(fd);
}

/* A reply that is shorter than the buffer leaves the rest as it was. */
static void d_short(const char *path)
{
    int fd = OPEN(path, O_RDWR), info = -5;
    block_fill();
    T(devctl(fd, (int)DCMD_TEST_SHORT, &g_block, sizeof g_block, &info));
    note("status %d", info);
    data("first 100 bytes", &g_block, 100);
    data("the rest", (char *)&g_block + 100, sizeof g_block - 100);
    memset(g_buf, PATTERN, 2000);
    T(pwrite(fd, "0123456789", 10, 0));
    T(pread(fd, g_buf, 1000, 4));
    data("short read", g_buf, 1000);
    close(fd);
}

static void d_sizes(const char *path)
{
    static const size_t sizes[] = { 0, 1, 2047, 2048, 4096, 65536, 1000000,
                                    (1 << 20) - 100 };
    int fd = OPEN(path, O_RDWR);
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        fill(sizes[i]);
        T(devctl(fd, (int)DCMD_TEST_ANY, g_buf, sizes[i], NULL));
        data("inverted", g_buf, sizes[i]);
    }
    close(fd);
}

static void d_over(const char *path)
{
    int fd = OPEN(path, O_RDWR);
    T(devctl(fd, (int)DCMD_TEST_ANY, g_buf, 1 << 20, NULL));
    close(fd);
}

static void d_devctlv(const char *path)
{
    int fd = OPEN(path, O_RDWR), info = -5;
    uint32_t seq = 9;
    struct test_block out;
    struct iovec s[3], r[3];

    block_fill();
    memset(&out, PATTERN, sizeof out);
    SETIOV(&s[0], &seq, sizeof seq);
    SETIOV(&s[1], g_block.data, 1000);
    SETIOV(&s[2], g_block.data + 1000, TEST_BLOCK - 1000);
    SETIOV(&r[0], &out.seq, sizeof out.seq);
    SETIOV(&r[1], out.data, 5000);
    SETIOV(&r[2], out.data + 5000, TEST_BLOCK - 5000);
    T(devctlv(fd, (int)DCMD_QNOT_TEST, 3, 3, s, r, &info));
    note("status %d", info);
    data("devctlv", &out, sizeof out);
    info = -5;
    T(devctlv(fd, DCMD_TEST_TO, 3, 0, s, NULL, &info));
    note("status %d", info);
    memset(&out, PATTERN, sizeof out);
    T(devctlv(fd, DCMD_TEST_FROM, 0, 3, NULL, r, &info));
    data("devctlv", &out, sizeof out);
    close(fd);
}

static void d_readwrite(const char *path)
{
    static char big[70000];
    struct stat st;
    int fd = OPEN(path, O_RDWR);

    fill(sizeof big);
    memcpy(big, g_buf, sizeof big);
    T(stat(path, &st));
    stats("stat", &st, false);
    T(write(fd, big, sizeof big));
    T(write(fd, big, 1));
    T(lseek(fd, 0, SEEK_CUR));
    T(lseek(fd, 100, SEEK_SET));
    T(write(fd, "abc", 3));
    T(read(fd, big, 10));
    T(lseek(fd, 0, SEEK_SET));
    T(read(fd, big, sizeof big));
    data("read", big, 103);
    T(pwrite(fd, "x", 1, 5000));
    T(fsync(fd));
    T(ftruncate(fd, 0));
    T(fchmod(fd, 0600));
    T(fstat(fd, &st));
    stats("fstat", &st, false);
    T(fchmod(fd, 0666));
    T(sopen(path, O_RDWR, SH_DENYNO) >= 0);
    close(fd);
    OPEN(path, O_RDONLY | O_DIRECTORY);
    OPEN(at(path, "x"), O_RDONLY);
    T(unlink(path));
    T(rename(path, at(path, "x")));
}

/* A message type of one's own, with MsgSend(). */
static void d_msgsend(const char *path)
{
    int fd = OPEN(path, O_RDWR);
    struct _io_msg m = { .type = _IO_MSG, .combine_len = sizeof m,
                         .mgrid = 0x7777, .subtype = 1 };
    struct { uint16_t type; uint16_t x[7]; } odd = { .type = 0x0500 };
    T(MsgSend(fd, &m, sizeof m, g_buf, 100));
    T(MsgSend(fd, &odd, sizeof odd, g_buf, 100));
    T(MsgSend(fd, &odd, 1, g_buf, 100));
    close(fd);
}

/* ------------------------------------------------------------------ */
/* Serial port, /proc, others                                          */
/* ------------------------------------------------------------------ */

static void t_tty(const char *path)
{
    struct termios old, t, u;
    struct winsize ws = { 0 };
    int fd = OPEN(path, O_RDWR | O_NOCTTY), n = -1;

    /* The shells may have left the two ports in different modes. */
    memset(&old, 0, sizeof old);
    T(tcgetattr(fd, &old));
    t = old;
    t.c_iflag = ICRNL | IXON;
    t.c_lflag = ISIG | ICANON | ECHO;
    for (int i = 0; i < NCCS; i++)
        t.c_cc[i] = (cc_t)(i + 1);
    T(tcsetattr(fd, TCSANOW, &t));
    memset(&t, 0, sizeof t);
    T(tcgetattr(fd, &t));
    note("iflag %#x oflag %#x cflag %#x lflag %#x speed %ld", (unsigned)t.c_iflag,
         (unsigned)t.c_oflag, (unsigned)t.c_cflag, (unsigned)t.c_lflag,
         (long)cfgetospeed(&t));
    data("c_cc", t.c_cc, sizeof t.c_cc);
    u = t;
    u.c_cc[VMIN] = 7;
    T(tcsetattr(fd, TCSANOW, &u));
    T(tcgetattr(fd, &u));
    note("VMIN %d", u.c_cc[VMIN]);
    T(tcsetattr(fd, TCSADRAIN, &old));
    T(isatty(fd));
    T(devctl(fd, DCMD_CHR_GETSIZE, &ws, sizeof ws, NULL));
    note("size %d %d", ws.ws_row, ws.ws_col);
    T(devctl(fd, DCMD_CHR_ISCHARS, &n, sizeof n, NULL));
    note("chars %d", n);
    T(devctl(fd, DCMD_CHR_OSSIZE, &n, sizeof n, NULL));
    note("output buffer %d", n);
    T(devctl(fd, DCMD_CHR_LINESTATUS, &n, sizeof n, NULL));
    T(tcdrain(fd));
    T(tcflush(fd, TCIFLUSH));
    T(lseek(fd, 0, SEEK_SET));
    struct stat st;
    T(fstat(fd, &st));
    stats("fstat", &st, false);
    close(fd);
    fd = OPEN(path, O_RDONLY | O_NONBLOCK);
    T(write(fd, "x", 1));
    close(fd);
}

/* Process 1 is procnto on every node. */
static void r_proc(const char *d)
{
    static procfs_info info;
    static procfs_status status;
    struct stat st;

    T(stat(at(d, "1"), &st));
    note("mode %o", (unsigned)st.st_mode);
    int fd = OPEN(at(d, "1/cmdline"), O_RDONLY);
    memset(g_buf, 0, 100);
    T(read(fd, g_buf, 100));
    data("cmdline", g_buf, 100);
    close(fd);
    fd = OPEN(at(d, "1/ctl"), O_RDONLY);
    T(devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL));
    note("pid %d parent %d uid %d", (int)info.pid, (int)info.parent, (int)info.uid);
    status.tid = 1;
    T(devctl(fd, DCMD_PROC_TIDSTATUS, &status, sizeof status, NULL));
    note("tid %d priority %d", (int)status.tid, (int)status.priority);
    status.tid = 9999;
    T(devctl(fd, DCMD_PROC_TIDSTATUS, &status, sizeof status, NULL));
    close(fd);
    OPEN(at(d, "999999"), O_RDONLY);
    OPEN(at(d, "1/none"), O_RDONLY);
}

static void n_null(const char *d)
{
    int fd = OPEN(at(d, "null"), O_RDWR);
    T(write(fd, g_buf, 1000));
    T(read(fd, g_buf, 1000));
    stat_of(at(d, "null"));
    T(lseek(fd, 10, SEEK_SET));
    close(fd);
    fd = OPEN(at(d, "zero"), O_RDONLY);
    memset(g_buf, 1, 1000);
    T(read(fd, g_buf, 1000));
    data("zero", g_buf, 1000);
    close(fd);
    OPEN(at(d, "none"), O_RDWR | O_CREAT, 0644);
    T(mkdir(at(d, "none"), 0755));
    T(unlink(at(d, "null")));
}

/* ------------------------------------------------------------------ */

static const struct {
    const char *kind, *name;
    void      (*run)(const char *path);
    const char *known;
} g_cases[] = {
    { "file", "open", f_open, NULL },
    { "file", "read and write", f_readwrite, NULL },
    { "file", "up to 1 MiB at once", f_large, NULL },
    { "file", "3 MiB at once", f_over, "one call transfers at most 1 MiB" },
    { "file", "names", f_names, NULL },
    { "file", "the name \"..\"", f_dotdot, NULL },
    { "file", "directory", f_list, NULL },
    { "file", "attributes", f_attributes, NULL },
    { "file", "attributes of a link", f_link_attributes, NULL },
    { "file", "permissions", f_permissions, NULL },
    { "file", "groups and access control lists", f_groups, NULL },
    { "file", "errno of chown", f_chown,
      "EPERM, where the QNX6 file system returns EACCES" },
    { "file", "flock", f_flock, NULL },
    { "file", "fcntl locks", f_locks, "fcntl() and lockf() locks fail with ENOLCK" },
    { "file", "mmap", f_mmap, "mmap() does not work" },
    { "fifo", "FIFO", p_fifo, NULL },
    { "fifo", "FIFO, write after the reader's close()", p_fifo_close,
      "close() does not wait for the other node: the next call can overtake it" },
    { "shm", "open", f_open, NULL },
    { "shm", "read and write", f_readwrite, NULL },
    { "device", "devctl", d_devctl, NULL },
    { "device", "short replies", d_short, NULL },
    { "device", "devctl up to 1 MiB", d_sizes, NULL },
    { "device", "devctl over 1 MiB", d_over, "a message is at most 1 MiB" },
    { "device", "devctlv", d_devctlv, NULL },
    { "device", "read and write", d_readwrite, NULL },
    { "device", "MsgSend", d_msgsend, NULL },
    { "tty", "serial port", t_tty, NULL },
    { "proc", "process 1", r_proc, NULL },
    { "null", "null and zero", n_null, NULL },
};

static void on_hang(int sig)
{
    char text[200];
    (void)sig;
    int n = snprintf(text, sizeof text, "FAIL: %s does not end (after: %s)\n",
                     g_case, g_trace->n ? g_trace->line[g_trace->n - 1] : "-");
    (void)write(STDOUT_FILENO, text, (size_t)n);
    _exit(1);
}

int cmd_equal(const char *kind, const char *local, const char *remote)
{
    static struct trace here, there;
    int failed = 0;

    signal(SIGALRM, on_hang);
    umask(022);
    for (size_t i = 0; i < sizeof g_cases / sizeof g_cases[0]; i++) {
        if (strcmp(g_cases[i].kind, kind) != 0)
            continue;
        g_case = g_cases[i].name;
        here.n = there.n = 0;
        alarm(60);
        g_trace = &here;
        g_cases[i].run(local);
        g_trace = &there;
        g_cases[i].run(remote);
        alarm(0);

        int differ = 0, n = here.n > there.n ? here.n : there.n;
        for (int k = 0; k < n; k++) {
            const char *a = k < here.n ? here.line[k] : "-";
            const char *b = k < there.n ? there.line[k] : "-";
            if (strcmp(a, b) != 0) {
                printf("      local:  %s\n      remote: %s\n", a, b);
                differ++;
            }
        }
        if (differ && g_cases[i].known)
            printf("pass: %s: %d of %d results differ, known: %s\n", g_case,
                   differ, n, g_cases[i].known);
        else
            printf("%s: %s: %d of %d results differ\n", differ ? "FAIL" : "pass",
                   g_case, differ, n);
        failed |= differ && !g_cases[i].known;
    }
    return failed;
}
