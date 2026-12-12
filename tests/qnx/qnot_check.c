/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-check: checks files, FIFOs and devices on other nodes. It uses only
 * calls of the C library, so each check can also be run on local paths, to
 * compare.
 *
 *   files <dir> <dir2>   create, read, change and remove files in dir; move a
 *                        file to dir2, which is on another node
 *   notify <dir>         select(), poll() and ionotify() on FIFOs in dir
 *   mixed <dir>...       one poll() on a FIFO in each directory
 *   leak <dir> <n>       n polls that fire, time out or are closed
 *   echo <dir> <id>      answers "pingpong" with the same id, until stopped
 *   pingpong <dir> <id> <n>  n round trips; each waits in poll()
 *   calls <path> <n>     n devctl() without data on a /dev/qnot-test
 *   wait <path> <s>      poll() on path, read it when ready, until s seconds
 *                        pass without input or the read fails
 *   snowball <id>        rolls a 1 MiB file over all nodes in /net and back,
 *                        until stopped; prints a SNOW line every 5 s
 *
 *   interrupt <path> <n> n reads that block and are interrupted
 *   flood <path> <n> <s> n threads open and read at once; after s seconds each
 *                        read is interrupted
 *   hammer <dir> <id> <s>  small operations on a file for s seconds, whatever
 *                        fails
 *   race <addr> <path> <n>  speaks the protocol of qnotd, which must not run on
 *                        this node: n reads of path on another node, each with
 *                        a CANCEL right behind it
 *   equal <kind> <local> <remote>  the same calls on a path of this node and on
 *                        one of another node, see qnot_equal.c
 *   load <path> <s>      devctl() on a /dev/qnot-test for s seconds
 *   watch <path> <s>     opens a /dev/qnot-test and uses it for s seconds;
 *                        prints when the result changes. If it fails, also
 *                        opens it again
 *   records <dir> <id> <s>   appends numbered records to a file for s seconds,
 *                        whatever fails, and then looks for each of them
 *   strain <dir> <path> <s>  many different calls on a directory and on a
 *                        /dev/qnot-test for s seconds. They may fail for lack
 *                        of memory, but not give wrong results
 *   names <n>            announces n nodes one after the other and checks that
 *                        each one appears in /net and disappears again
 *   udp <text>           sends an announcement to the group of qnot-tcp
 *   trickle <addr> <s>   connects to a qnot-tcp and sends a frame, one byte per
 *                        second, for s seconds or until it is disconnected
 *
 * Prints "pass: ..." or "FAIL: ..." per check. Exits with 0 if all pass.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "qnotd/proto.h"
#include "qnot_equal.h"
#include "testrm/qnot_testrm.h"

static int g_failed;

static bool check(bool ok, const char *fmt, ...)
{
    int err = errno;
    char what[300];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    if (ok) {
        printf("pass: %s\n", what);
    } else {
        printf("FAIL: %s (errno: %s)\n", what, strerror(err));
        g_failed = 1;
    }
    errno = 0;
    return ok;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static const char *join(char *out, const char *dir, const char *name)
{
    if (snprintf(out, PATH_MAX, "%s/%s", dir, name) >= PATH_MAX) {
        fprintf(stderr, "path too long\n");
        exit(2);
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

/* Unlike some cp programs, reports every error. Returns an errno value. */
static int copy(const char *from, const char *to)
{
    static char buf[65536];
    ssize_t r = 0, w;
    int err = 0;
    int in = open(from, O_RDONLY);
    if (in < 0)
        return errno;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        err = errno;
        close(in);
        return err;
    }
    while (!err && (r = read(in, buf, sizeof buf)) > 0) {
        for (ssize_t done = 0; done < r && !err; done += w) {
            w = write(out, buf + done, (size_t)(r - done));
            if (w <= 0) {
                err = w < 0 ? errno : EIO;
                break;
            }
        }
    }
    if (!err && r < 0)
        err = errno;
    close(in);
    if (close(out) != 0 && !err)
        err = errno;
    return err;
}

static int put(const char *path, const char *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644), err = 0;
    if (fd < 0)
        return errno;
    for (size_t done = 0; done < len && !err;) {
        ssize_t w = write(fd, data + done, len - done);
        if (w <= 0)
            err = w < 0 ? errno : EIO;
        else
            done += (size_t)w;
    }
    if (close(fd) != 0 && !err)
        err = errno;
    return err;
}

/* Does the file hold exactly this? */
static bool holds(const char *path, const char *data, size_t len)
{
    static char buf[65536];
    size_t done = 0;
    ssize_t r;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    while ((r = read(fd, buf, sizeof buf)) > 0) {
        if (done + (size_t)r > len || memcmp(buf, data + done, (size_t)r) != 0)
            break;
        done += (size_t)r;
    }
    close(fd);
    return r == 0 && done == len;
}

static int cmd_files(const char *dir, const char *dir2)
{
    static char big[3 << 20];
    char d[PATH_MAX], f[PATH_MAX], g[PATH_MAX], other[PATH_MAX], cwd[PATH_MAX];
    char text[16] = "";
    struct stat st, st2;

    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (char)(i * 7 + (i >> 8));
    join(d, dir, "check");
    join(f, d, "file");
    join(g, d, "other");
    join(other, dir2, "check_moved");

    check(mkdir(d, 0755) == 0, "mkdir");
    check(put(f, "one\n", 4) == 0 && holds(f, "one\n", 4), "write and read");
    int fd = open(f, O_WRONLY | O_APPEND);
    check(fd >= 0 && write(fd, "two\n", 4) == 4 && close(fd) == 0 &&
          holds(f, "one\ntwo\n", 8), "append");
    fd = open(f, O_RDONLY);
    check(pread(fd, text, 3, 4) == 3 && memcmp(text, "two", 3) == 0 &&
          lseek(fd, 0, SEEK_CUR) == 0, "pread");
    close(fd);
    check(put(g, big, sizeof big) == 0 && holds(g, big, sizeof big),
          "3 MiB, more than one message");
    check(chmod(f, 0600) == 0 && stat(f, &st) == 0 &&
          (st.st_mode & 0777) == 0600 && st.st_size == 8, "chmod and stat");
    check(truncate(f, 3) == 0 && holds(f, "one", 3), "truncate");
    check(rename(f, g) == 0 && holds(g, "one", 3) && access(f, F_OK) == -1 &&
          errno == ENOENT, "rename over a file");
    check(link(g, f) == 0 && stat(f, &st) == 0 && st.st_nlink == 2, "link");
    check(unlink(f) == 0 && symlink("other", f) == 0 &&
          readlink(f, text, sizeof text) == 5 && holds(f, "one", 3),
          "symbolic link");
    check(getcwd(cwd, sizeof cwd) && chdir(d) == 0 && holds("other", "one", 3) &&
          chdir(cwd) == 0, "working directory");

    int n = 0;
    DIR *dp = opendir(d);
    for (struct dirent *e; dp && (e = readdir(dp)) != NULL;)
        n += strcmp(e->d_name, "file") == 0 || strcmp(e->d_name, "other") == 0;
    if (dp)
        closedir(dp);
    check(n == 2, "directory lists both names");

    check(rename(g, other) == -1 && errno == EXDEV, "rename to another node: EXDEV");
    check(copy(g, other) == 0 && holds(other, "one", 3), "copy to another node");
    check(stat(g, &st) == 0 && stat(other, &st2) == 0 && st.st_dev != st2.st_dev,
          "st_dev differs between nodes");
    check(rmdir(d) == -1 && (errno == ENOTEMPTY || errno == EEXIST),
          "rmdir of a directory in use fails");
    check(open(d, O_WRONLY) == -1 && errno == EISDIR, "writing a directory: EISDIR");
    check(unlink(f) == 0 && unlink(g) == 0 && unlink(other) == 0 && rmdir(d) == 0 &&
          stat(d, &st) == -1 && errno == ENOENT, "remove");
    return g_failed;
}

/* ------------------------------------------------------------------ */
/* select(), poll(), ionotify()                                        */
/* ------------------------------------------------------------------ */

/* An empty FIFO that never reports end of file. */
static int open_fifo(const char *dir, const char *name)
{
    char path[PATH_MAX];
    join(path, dir, name);
    if (mkfifo(path, 0666) != 0 && errno != EEXIST)
        return -1;
    int fd = open(path, O_RDWR | O_NONBLOCK);
    char buf[256];
    while (fd >= 0 && read(fd, buf, sizeof buf) > 0)
        ;
    return fd;
}

/* A child that writes one byte after some time. */
static void write_after(int fd, unsigned ms)
{
    if (fork() == 0) {
        usleep(ms * 1000);
        _exit(write(fd, "x", 1) == 1 ? 0 : 1);
    }
}

static int poll_in(int fd, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int rc = poll(&p, 1, ms);
    return rc == 1 && !(p.revents & POLLIN) ? -1 : rc;
}

static void on_alarm(int sig)
{
    (void)sig;
}

/* ionotify() with every action: the result without and with data, and how
 * many pulses three writes cause. */
static void check_actions(int fd)
{
    static const struct {
        const char *name;
        int         action, empty, error, pulses, full;
    } t[] = {
        { "TRANARM", _NOTIFY_ACTION_TRANARM, 0, 0, 1, 0 },
        { "CONDARM", _NOTIFY_ACTION_CONDARM, -1, EAGAIN, 1, (int)_NOTIFY_COND_INPUT },
        { "POLL", _NOTIFY_ACTION_POLL, 0, 0, 0, (int)_NOTIFY_COND_INPUT },
        { "POLLARM", _NOTIFY_ACTION_POLLARM, 0, 0, 1, (int)_NOTIFY_COND_INPUT },
        { "EDGEARM", _NOTIFY_ACTION_EDGEARM, 0, 0, 1, (int)_NOTIFY_COND_INPUT },
    };
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    char c;

    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        struct sigevent ev;
        struct _pulse p;
        int pulses = 0;

        SIGEV_PULSE_INT_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, 5, 42);
        MsgRegisterEvent(&ev, fd);
        errno = 0;
        int empty = ionotify(fd, t[i].action, (int)_NOTIFY_COND_INPUT, &ev);
        int error = empty == -1 ? errno : 0;
        for (int k = 0; k < 3; k++) {
            uint64_t ns = 100000000;
            (void)write(fd, "x", 1);
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
            if (MsgReceivePulse(chid, &p, sizeof p, NULL) == 0 && p.code == 5 &&
                p.value.sival_int == 42)
                pulses++;
            (void)read(fd, &c, 1);
        }
        (void)write(fd, "x", 1);
        int full = ionotify(fd, t[i].action, (int)_NOTIFY_COND_INPUT, &ev);
        (void)read(fd, &c, 1);
        check(empty == t[i].empty && error == t[i].error && full == t[i].full &&
              pulses == t[i].pulses, "ionotify %s: %#x %d, %d pulses, %#x",
              t[i].name, (unsigned)empty, error, pulses, (unsigned)full);
        /* Disarm: TRANARM may still wait. */
        SIGEV_NONE_INIT(&ev);
        (void)ionotify(fd, _NOTIFY_ACTION_POLL, (int)_NOTIFY_COND_INPUT, &ev);
    }
    ConnectDetach(coid);
    ChannelDestroy(chid);
}

static int cmd_notify(const char *dir)
{
    int fd = open_fifo(dir, "notify");
    char c;

    if (!check(fd >= 0, "mkfifo and open"))
        return 1;

    double t = now();
    int rc = poll_in(fd, 500);
    t = now() - t;
    check(rc == 0 && t > 0.49 && t < 0.8, "poll times out after 0.5 s: %.3f s", t);

    write_after(fd, 300);
    t = now();
    rc = poll_in(fd, 3000);
    t = now() - t;
    check(rc == 1 && read(fd, &c, 1) == 1 && t > 0.29 && t < 0.8,
          "poll wakes after 0.3 s: %.3f s", t);
    wait(NULL);

    fd_set set;
    struct timeval tv = { .tv_sec = 3 };
    FD_ZERO(&set);
    FD_SET(fd, &set);
    write_after(fd, 300);
    t = now();
    rc = select(fd + 1, &set, NULL, NULL, &tv);
    t = now() - t;
    check(rc == 1 && FD_ISSET(fd, &set) && read(fd, &c, 1) == 1 && t < 0.8,
          "select wakes after 0.3 s: %.3f s", t);
    wait(NULL);

    struct sigaction sa = { .sa_handler = on_alarm };
    struct itimerval it = { .it_value = { .tv_usec = 300000 } };
    sigaction(SIGALRM, &sa, NULL);
    setitimer(ITIMER_REAL, &it, NULL);
    t = now();
    rc = poll_in(fd, 3000);
    int err = errno;
    t = now() - t;
    check(rc == -1 && err == EINTR && t < 0.8, "a signal ends poll: %.3f s", t);

    /* Two processes wait on the same open file. Nobody reads before both
     * are awake. */
    for (int i = 0; i < 2; i++) {
        if (fork() == 0) {
            usleep((unsigned)i * 50000);
            _exit(poll_in(fd, 3000) == 1 ? 0 : 1);
        }
    }
    usleep(300000);
    (void)write(fd, "x", 1);
    int ok = 0, status;
    while (wait(&status) > 0)
        ok += status == 0;
    check(ok == 2, "both processes that share an open file wake");
    (void)read(fd, &c, 1);

    check_actions(fd);
    close(fd);
    return g_failed;
}

static int cmd_mixed(int n, char **dirs)
{
    struct pollfd p[8];
    char c;

    if (n > 8)
        return 2;
    for (int i = 0; i < n; i++) {
        p[i] = (struct pollfd){ .fd = open_fifo(dirs[i], "mixed"), .events = POLLIN };
        if (!check(p[i].fd >= 0, "open a FIFO in %s", dirs[i]))
            return 1;
    }
    check(poll(p, (nfds_t)n, 200) == 0, "nothing ready");
    for (int i = 0; i < n; i++) {
        write_after(p[i].fd, 200);
        double t = now();
        int rc = poll(p, (nfds_t)n, 3000);
        t = now() - t;
        bool only = true;
        for (int k = 0; k < n; k++)
            only = only && (p[k].revents != 0) == (k == i);
        check(rc == 1 && only && t < 0.8 && read(p[i].fd, &c, 1) == 1,
              "%s wakes the poll: %.3f s", dirs[i], t);
        wait(NULL);
    }
    return g_failed;
}

static int cmd_leak(const char *dir, int n)
{
    char path[PATH_MAX], c;
    int bad = 0, fd = open_fifo(dir, "leak");

    if (fd < 0)
        return !check(false, "open a FIFO in %s", dir);
    join(path, dir, "leak");
    for (int i = 0; i < n; i++) {
        if (i % 3 == 0) {                       /* times out, stays armed */
            bad += poll_in(fd, 1) != 0;
        } else if (i % 3 == 1) {                /* ready */
            bad += write(fd, "x", 1) != 1 || poll_in(fd, 5000) != 1 ||
                   read(fd, &c, 1) != 1;
        } else {                                /* closed while armed */
            int other = open(path, O_RDWR | O_NONBLOCK);
            bad += other < 0 || poll_in(other, 1) != 0;
            close(other);
        }
    }
    check(bad == 0, "%d polls, %d wrong", n, bad);
    return g_failed;
}

static int open_pair(const char *dir, const char *id, int *ping, int *pong)
{
    char name[64];
    snprintf(name, sizeof name, "ping%s", id);
    *ping = open_fifo(dir, name);
    snprintf(name, sizeof name, "pong%s", id);
    *pong = open_fifo(dir, name);
    return *ping >= 0 && *pong >= 0;
}

static _Noreturn void cmd_echo(const char *dir, const char *id)
{
    int ping, pong;
    char c;

    if (!open_pair(dir, id, &ping, &pong)) {
        check(false, "open FIFOs in %s", dir);
        exit(1);
    }
    for (;;)
        if (poll_in(ping, -1) == 1 && read(ping, &c, 1) == 1)
            (void)write(pong, &c, 1);
}

static int by_time(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Reports the times of count out of n calls, in seconds. */
static void report(double *t, int count, int n, const char *what)
{
    double sum = 0;

    for (int i = 0; i < count; i++)
        sum += t[i];
    qsort(t, (size_t)count, sizeof *t, by_time);
#define PART(p) (count ? t[(int)((count - 1) * (p))] * 1e3 : 0)
    check(count == n, "%d of %d %s: mean %.3f ms, 50%% %.3f, 90%% %.3f, "
          "99%% %.3f, 99.9%% %.3f, longest %.3f ms", count, n, what,
          sum / (count ? count : 1) * 1e3, PART(.5), PART(.9), PART(.99),
          PART(.999), PART(1));
#undef PART
}

static double *times_new(int n)
{
    double *t = calloc((size_t)(n > 0 ? n : 1), sizeof *t);
    if (!t) {
        perror("qnot-check");
        exit(2);
    }
    return t;
}

static int cmd_pingpong(const char *dir, const char *id, int n)
{
    int ping, pong, i;
    double *times = times_new(n);
    char c;

    if (!open_pair(dir, id, &ping, &pong))
        return !check(false, "open FIFOs in %s", dir);
    for (i = 0; i < n; i++) {
        double t = now();
        if (write(ping, "x", 1) != 1 || poll_in(pong, 5000) != 1 ||
            read(pong, &c, 1) != 1)
            break;
        times[i] = now() - t;
    }
    report(times, i, n, "round trips");
    return g_failed;
}

static int cmd_calls(const char *path, int n)
{
    double *times = times_new(n);
    int fd = open(path, O_RDWR), i;

    if (fd < 0)
        return !check(false, "open %s", path);
    for (i = 0; i < n; i++) {
        int info = 0;
        double t = now();
        if (devctl(fd, DCMD_TEST_NONE, NULL, 0, &info) != EOK || info != 77)
            break;
        times[i] = now() - t;
    }
    report(times, i, n, "devctl() calls");
    return g_failed;
}

static int cmd_wait(const char *path, int seconds)
{
    char buf[256];
    int fd = open(path, O_RDWR | O_NONBLOCK);

    if (fd < 0)
        return !check(false, "open %s", path);
    printf("waiting\n");
    for (;;) {
        double t = now();
        int rc = poll_in(fd, seconds * 1000);
        t = now() - t;
        if (rc <= 0) {
            printf("poll returned %d after %.2f s\n", rc, t);
            return rc < 0;
        }
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n < 0) {
            printf("ready after %.2f s, read: errno %d\n", t, errno);
            return 1;
        }
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
            n--;
        buf[n] = '\0';
        printf("ready after %.2f s, read: '%s'\n", t, buf);
    }
}

/* ------------------------------------------------------------------ */
/* Snowball                                                            */
/* ------------------------------------------------------------------ */

#define BALL   (1 << 20)
#define NODES  16

static int list_nodes(char names[NODES][256])
{
    int n = 0;
    DIR *d = opendir("/net");
    for (struct dirent *e; d && n < NODES && (e = readdir(d)) != NULL;)
        if (e->d_name[0] != '.')
            snprintf(names[n++], sizeof names[0], "%s", e->d_name);
    if (d)
        closedir(d);
    return n;
}

static _Noreturn void cmd_snowball(const char *id)
{
    static char ball[BALL], names[NODES][256];
    char from[PATH_MAX], to[PATH_MAX];
    unsigned laps = 0, copies = 0, failed = 0, bad = 0, other = 0;
    double longest = 0, report = now();

    srand((unsigned)time(NULL) ^ (unsigned)getpid() ^ (unsigned)atoi(id) << 16);
    for (;;) {
        int n = list_nodes(names), start = rand(), err;
        if (n < 2) {                            /* alone */
            usleep(200000);
            continue;
        }
        for (size_t i = 0; i < BALL; i++)
            ball[i] = (char)(rand() >> 4);
        snprintf(from, sizeof from, "/tmp/ball%s", id);
        err = put(from, ball, BALL);
        /* To every node in turn, then back to this one. */
        for (int i = 0; i <= n && !err; i++) {
            if (i < n)
                snprintf(to, sizeof to, "/net/%s/tmp/ball%s_%d",
                         names[(unsigned)(start + i) % (unsigned)n], id, i);
            else
                snprintf(to, sizeof to, "/tmp/back%s", id);
            double t = now();
            err = copy(from, to);
            t = now() - t;
            if (t > longest)
                longest = t;
            copies++;
            unlink(from);
            strcpy(from, to);
        }
        if (err) {
            failed++;
            /* ENOENT: the node restarted, and its /tmp is empty. */
            other += err != EHOSTDOWN && err != ENOENT;
            usleep(200000);
        } else {
            laps++;
            bad += !holds(to, ball, BALL);
        }
        if (now() - report > 5) {
            report = now();
            printf("SNOW laps %u copies %u failed %u corrupted %u othererror %u "
                   "longest %.1f\n", laps, copies, failed, bad, other, longest);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Faults and load                                                     */
/* ------------------------------------------------------------------ */

/* A read that a timeout of the kernel interrupts. The timeout starts with the
 * read, so unlike a signal it cannot come before it. */
static ssize_t read_for(int fd, uint64_t ns)
{
    char c;
    struct sigevent ev;
    SIGEV_UNBLOCK_INIT(&ev);
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, &ev,
                 &ns, NULL);
    return read(fd, &c, 1);
}

static int cmd_interrupt(const char *path, int n)
{
    int fd = open(path, O_RDONLY), i, wrong = 0, late = 0;
    double longest = 0;

    if (fd < 0)
        return !check(false, "open %s", path);
    for (i = 0; i < n; i++) {
        /* Up to 1 ms: before, while and after the read reaches the server. */
        uint64_t ns = 1000 + (uint64_t)rand() % 1000000;
        double t = now();
        ssize_t r = read_for(fd, ns);
        t = now() - t - (double)ns / 1e9;
        wrong += r != -1 || (errno != EINTR && errno != ETIMEDOUT);
        late += t > 0.5;
        if (t > longest)
            longest = t;
    }
    errno = 0;
    check(wrong == 0 && late == 0, "%d interrupted reads: %d wrong, %d later than "
          "0.5 s, longest %.3f s", n, wrong, late, longest);
    close(fd);
    return g_failed;
}

static const char *g_path;
static int g_seconds;

/* Returns the errno value of the open or of the read. */
static void *flood_thread(void *arg)
{
    (void)arg;
    int fd = open(g_path, O_RDONLY);
    if (fd < 0)
        return (void *)(intptr_t)errno;
    errno = 0;
    (void)read_for(fd, (uint64_t)g_seconds * 1000000000u);
    int err = errno;
    close(fd);
    return (void *)(intptr_t)err;
}

static int cmd_flood(const char *path, int n, int seconds)
{
    pthread_t *th = calloc((size_t)n, sizeof *th);
    int refused = 0, ended = 0, other = 0;

    g_path = path;
    g_seconds = seconds;
    double t = now();
    for (int i = 0; i < n; i++)
        if (!th || pthread_create(&th[i], NULL, flood_thread, NULL) != 0)
            return !check(false, "start %d threads", n);
    for (int i = 0; i < n; i++) {
        void *err;
        pthread_join(th[i], &err);
        int e = (int)(intptr_t)err;
        refused += e == EAGAIN;
        ended += e == EINTR || e == ETIMEDOUT;
        other += e != EAGAIN && e != EINTR && e != ETIMEDOUT;
    }
    free(th);
    check(other == 0, "%d clients at once: %d refused, %d interrupted, %d other "
          "errors, %.1f s", n, refused, ended, other, now() - t);
    return g_failed;
}

static int cmd_hammer(const char *dir, const char *id, int seconds)
{
    char path[PATH_MAX], name[64], buf[1000];
    unsigned ok = 0, failed = 0, bad = 0;
    double end = now() + seconds, longest = 0;

    snprintf(name, sizeof name, "hammer%s", id);
    join(path, dir, name);
    while (now() < end) {
        struct stat st;
        double t = now();
        memset(buf, 'a' + (int)(ok % 26), sizeof buf);
        char c = buf[0];
        int fd = open(path, O_RDWR | O_CREAT, 0644);
        bool good = fd >= 0;
        for (int i = 0; good && i < 20; i++) {
            good = pwrite(fd, buf, sizeof buf, 0) == sizeof buf &&
                   pread(fd, buf, sizeof buf, 0) == sizeof buf &&
                   stat(path, &st) == 0;
            if (good && (buf[0] != c || buf[sizeof buf - 1] != c))
                bad++;
        }
        if (fd >= 0)
            close(fd);
        t = now() - t;
        if (t > longest)
            longest = t;
        if (good) {
            ok++;
        } else {
            failed++;
            usleep(10000);
        }
    }
    errno = 0;
    check(ok > 0 && bad == 0, "hammer %s: %u rounds, %u failed, %u with wrong "
          "data, longest %.1f s", id, ok, failed, bad, longest);
    return g_failed;
}

static int cmd_load(const char *path, int seconds)
{
    static struct test_block b;
    int fd = open(path, O_RDWR), n = 0, bad = 0, sum, info;
    double end = now() + seconds, longest = 0;

    if (fd < 0)
        return !check(false, "open %s", path);
    for (; now() < end; n++) {
        double t = now();
        uint8_t want[TEST_BLOCK];
        sum = 0;
        b.seq = (uint32_t)n;
        for (int i = 0; i < TEST_BLOCK; i++) {
            b.data[i] = (uint8_t)(i * 3 + n + getpid());
            sum += b.data[i];
            want[TEST_BLOCK - 1 - i] = (uint8_t)~b.data[i];
        }
        bad += devctl(fd, (int)DCMD_QNOT_TEST, &b, sizeof b, &info) != EOK ||
               info != sum || b.seq != (uint32_t)n + 1 ||
               memcmp(want, b.data, sizeof want) != 0;
        t = now() - t;
        if (t > longest)
            longest = t;
    }
    check(n > 0 && bad == 0, "%d devctl() calls on a shared device: %d wrong, "
          "longest %.3f s", n, bad, longest);
    return g_failed;
}

/*
 * A record is "<number>\n". A number is used once, so the file shows which
 * writes were executed, how often, and in which order.
 */
#define RECORD   9
#define RECORDS  2000000

static int cmd_records(const char *dir, const char *id, int seconds)
{
    static bool confirmed[RECORDS];
    static unsigned char found[RECORDS];
    char path[PATH_MAX], name[64], text[RECORD + 1];
    double end = now() + seconds;
    int n = 0, failed = 0, other = 0, last_other = 0;
    int lost = 0, twice = 0, late = 0, done = 0, bad = 0, last = -1;
    int fd = -1;

    snprintf(name, sizeof name, "records%s", id);
    join(path, dir, name);
    unlink(path);
    while (now() < end && n < RECORDS) {
        if (fd < 0 && (fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644)) < 0) {
            usleep(10000);
            continue;
        }
        snprintf(text, sizeof text, "%08d\n", n);
        ssize_t rc = write(fd, text, RECORD);
        confirmed[n++] = rc == RECORD;
        if (rc != RECORD) {
            failed++;
            if (rc != -1 || errno != EHOSTDOWN) {
                other++;
                last_other = rc == -1 ? errno : 0;
            }
            close(fd);
            fd = -1;
        }
    }
    if (fd >= 0)
        close(fd);
    for (end = now() + 30; (fd = open(path, O_RDONLY)) < 0 && now() < end;)
        usleep(100000);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
    if (!f)
        return !check(false, "open %s", path);
    while (fgets(text, sizeof text, f)) {
        char *rest;
        int i = (int)strtol(text, &rest, 10);
        if (rest != text + RECORD - 1 || *rest != '\n' || i < 0 || i >= n) {
            bad++;
            continue;
        }
        twice += found[i] > 0;
        found[i] = 1;
        late += i < last;
        last = i;
    }
    for (int i = 0; i < n; i++) {
        lost += confirmed[i] && !found[i];
        done += !confirmed[i] && found[i];
    }
    errno = last_other;
    check(other == 0, "records %s: %d writes failed, %d of them not with "
          "EHOSTDOWN", id, failed, other);
    check(lost + twice + late + bad == 0, "records %s: %d written, %d confirmed "
          "but missing, %d twice, %d late, %d damaged; of %d failed, %d are in "
          "the file", id, n, lost, twice, late, bad, failed, done);
    return g_failed;
}

/* What the calls of cmd_strain() returned. */
static struct { unsigned good, failed, wrong, other; double longest; } g_strain;

static bool strained(bool good, const char *what)
{
    int err = errno;

    if (good) {
        g_strain.good++;
    } else if (err == 0) {              /* no error, but a wrong result */
        if (g_strain.wrong++ < 10)
            printf("wrong: %s\n", what);
    } else {
        g_strain.failed++;
        /* ENOENT: the node is lost for a moment. */
        if (err != ENOMEM && err != EHOSTDOWN && err != ENOENT &&
            g_strain.other++ < 10)
            printf("other error: %s: %s\n", what, strerror(err));
    }
    errno = 0;
    return good;
}

#define STRAIN_FILES 40

/* poll() reports a failure with POLLERR or POLLNVAL. */
static int strain_poll(int fd, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int rc = poll(&p, 1, ms);

    if (rc == 1 && !(p.revents & POLLIN)) {
        errno = p.revents & (POLLERR | POLLNVAL | POLLHUP) ? ENOMEM : 0;
        if (errno == 0)
            printf("poll: revents %#x\n", (unsigned)p.revents);
        return -1;
    }
    return rc;
}

static void strain_round(const char *dir, const char *device, unsigned round)
{
    char file[PATH_MAX], link[PATH_MAX], buf[3000], back[sizeof buf];
    struct stat st;
    int fd, n = 0;

    join(file, dir, "f0");
    join(link, dir, "link");
    memset(buf, 'a' + (int)(round % 26), sizeof buf);
    errno = 0;
    if (strained((fd = open(file, O_RDWR)) >= 0, "open")) {
        if (strained(pwrite(fd, buf, sizeof buf, 0) == sizeof buf, "pwrite"))
            strained(pread(fd, back, sizeof back, 0) == sizeof back &&
                     memcmp(buf, back, sizeof buf) == 0, "pread");
        st.st_mode = 0;
        strained(fstat(fd, &st) == 0 && S_ISREG(st.st_mode), "fstat");
        strained(lseek(fd, 100, SEEK_SET) == 100, "lseek");
        close(fd);
    }
    errno = 0;
    memset(&st, 0, sizeof st);
    strained(stat(dir, &st) == 0 && S_ISDIR(st.st_mode), "stat");
    strained(readlink(link, back, sizeof back) == 6 &&
             memcmp(back, "target", 6) == 0, "readlink");

    DIR *d = opendir(dir);
    if (strained(d != NULL, "opendir")) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            n += e->d_name[0] == 'f' && e->d_name[1] != 'i';
        strained(n == STRAIN_FILES, "readdir");
        closedir(d);
    }
    errno = 0;
    if (strained((fd = open(dir, O_RDONLY)) >= 0, "open directory")) {
        strained(lseek(fd, 5, SEEK_SET) == 5, "lseek directory");
        strained(lseek(fd, 0, SEEK_CUR) >= 0, "lseek directory 2");
        close(fd);
    }
    errno = 0;
    if (strained((fd = open(device, O_RDWR)) >= 0, "open device")) {
        static struct test_block b;
        int info = 0, sum = 0;
        for (int i = 0; i < TEST_BLOCK; i++)
            sum += b.data[i] = (uint8_t)(i + (int)round);
        b.seq = round;
        errno = devctl(fd, (int)DCMD_QNOT_TEST, &b, sizeof b, &info);
        strained(errno == 0 && info == sum && b.seq == round + 1, "devctl");
        close(fd);
    }
    errno = 0;
    if (strained((fd = open_fifo(dir, "fifo")) >= 0, "open FIFO")) {
        int ready = strain_poll(fd, 20);
        /* On a lost node everything is ready, and the read reports it. */
        if (ready == 1 && read(fd, back, sizeof back) == -1 && errno == EAGAIN)
            errno = 0;
        if (strained(ready == 0, "poll empty") &&
            strained(write(fd, "x", 1) == 1, "write FIFO")) {
            strained(strain_poll(fd, 2000) == 1, "poll full");
            strained(read(fd, back, sizeof back) == 1, "read FIFO");
        }
        close(fd);
    }
}

static int cmd_strain(const char *top, const char *device, int seconds)
{
    char dir[PATH_MAX], path[PATH_MAX], name[16];
    double end = now() + seconds;
    unsigned round;

    join(dir, top, "strain");
    (void)mkdir(dir, 0755);
    for (int i = 0; i < STRAIN_FILES; i++) {
        snprintf(name, sizeof name, "f%d", i);
        int fd = open(join(path, dir, name), O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return !check(false, "create %s", path);
        close(fd);
    }
    (void)symlink("target", join(path, dir, "link"));
    printf("straining\n");
    for (round = 0; now() < end; round++) {
        double t = now();
        strain_round(dir, device, round);
        t = now() - t;
        if (t > g_strain.longest)
            g_strain.longest = t;
    }
    errno = 0;
    check(g_strain.good > 0 && g_strain.wrong == 0 && g_strain.other == 0,
          "strain: %u rounds, %u calls good, %u failed, %u with another error, "
          "%u wrong, longest round %.1f s", round, g_strain.good,
          g_strain.failed, g_strain.other, g_strain.wrong, g_strain.longest);
    return g_failed;
}

static int use(int fd)
{
    int info = 0, rc = devctl(fd, DCMD_TEST_NONE, NULL, 0, &info);
    return rc == EOK && info != 77 ? -1 : rc;
}

static int cmd_watch(const char *path, int seconds)
{
    int fd = open(path, O_RDWR), last = -1, last_new = -1;
    double start = now();

    while (now() - start < seconds) {
        int rc = use(fd);
        if (rc != last)
            printf("watch: open file: %s\n", strerror(rc));
        last = rc;
        if (rc != EOK) {
            int again = open(path, O_RDWR);
            int rc2 = again < 0 ? errno : use(again);
            if (rc2 != last_new)
                printf("watch: opened again: %s\n", strerror(rc2));
            last_new = rc2;
            if (again >= 0)
                close(again);
        }
        usleep(50000);
    }
    printf("watch: end\n");
    return 0;
}

static int cmd_udp(const char *text)
{
    char msg[128];
    unsigned char ttl = 1;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7790) };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int n = snprintf(msg, sizeof msg, "%s\n", text);

    inet_pton(AF_INET, "239.255.42.1", &to.sin_addr);
    /* There is no default route in the lab: name the interface. */
    char host[64] = "";
    struct in_addr own = { 0 };
    gethostname(host, sizeof host - 1);
    snprintf(host, sizeof host, "10.0.0.%c", host[0] ? host[strlen(host) - 1] : '1');
    inet_pton(AF_INET, host, &own);
    if (fd < 0 || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &own, sizeof own) != 0 ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0 ||
        sendto(fd, msg, (size_t)n, 0, (struct sockaddr *)&to, sizeof to) != n)
        return !check(false, "send \"%s\"", text);
    close(fd);
    return 0;
}

static bool listed(const char *path, bool want)
{
    struct stat st;
    for (int i = 0; i < 100; i++) {
        if ((stat(path, &st) == 0) == want)
            return true;
        usleep(10000);
    }
    return false;
}

static int cmd_names(int count)
{
    int missing = 0, left = 0;

    for (int i = 0; i < count; i++) {
        char path[64], text[64];
        snprintf(path, sizeof path, "/net/name%d", i);
        snprintf(text, sizeof text, "QNOT1 HELLO name%d 1", i);
        (void)cmd_udp(text);
        missing += !listed(path, true);
        snprintf(text, sizeof text, "QNOT1 BYE name%d 1", i);
        (void)cmd_udp(text);
        left += !listed(path, false);
    }
    check(missing == 0 && left == 0, "%d nodes, one after the other: %d not listed, "
          "%d not removed", count, missing, left);
    return g_failed;
}

static int cmd_trickle(const char *addr, int seconds)
{
    /* The header of a HELLO frame of 100 bytes. */
    static const unsigned char hdr[8] = { 0, 0, 0, 100, 0, 1, 0, 0 };
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7791) };
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    signal(SIGPIPE, SIG_IGN);
    inet_pton(AF_INET, addr, &to.sin_addr);
    if (fd < 0 || connect(fd, (struct sockaddr *)&to, sizeof to) != 0 ||
        write(fd, hdr, sizeof hdr) != sizeof hdr)
        return !check(false, "connect to %s", addr);
    printf("trickling\n");
    double t = now();
    while (now() - t < seconds) {
        char c;
        sleep(1);
        if (recv(fd, &c, 1, MSG_DONTWAIT) == 0 || write(fd, "x", 1) != 1)
            break;
    }
    t = now() - t;
    errno = 0;
    check(t < seconds, "a frame that trickles is cut off after %.0f s", t);
    close(fd);
    return g_failed;
}

static bool get(int fd, void *buf, size_t len)
{
    return recv(fd, buf, len, MSG_WAITALL) == (ssize_t)len;
}

/* One DATA frame with a request. Returns its size. */
static size_t frame(unsigned char *out, const struct qnot_hdr *h,
                    const void *body, size_t len)
{
    uint32_t n = htonl((uint32_t)(sizeof *h + len));
    uint16_t type[2] = { htons(2), 0 };
    memcpy(out, &n, 4);
    memcpy(out + 4, type, 4);
    memcpy(out + 8, h, sizeof *h);
    if (len)
        memcpy(out + 8 + sizeof *h, body, len);
    return 8 + sizeof *h + len;
}

/* The next reply. Data that comes with it is skipped. */
static bool get_reply(int fd, struct qnot_hdr *h)
{
    unsigned char head[8], rest[256];
    uint32_t n;
    if (!get(fd, head, sizeof head))
        return false;
    memcpy(&n, head, 4);
    n = ntohl(n);
    if (n < sizeof *h || n > sizeof rest || !get(fd, rest, n))
        return false;
    memcpy(h, rest, sizeof *h);
    return true;
}

static int cmd_race(const char *addr, const char *path, int n)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7791) };
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7791) };
    struct timeval tv = { .tv_sec = 5 };
    int one = 1, i, wrong = 0, late = 0, in = -1;
    unsigned char buf[512];
    struct qnot_hdr h = { .type = QNOT_CONNECT, .req_id = 1 };
    double longest = 0, hello = now();

    inet_pton(AF_INET, addr, &to.sin_addr);
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int out = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(out, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (bind(lfd, (struct sockaddr *)&any, sizeof any) != 0 ||
        listen(lfd, 1) != 0 ||
        connect(out, (struct sockaddr *)&to, sizeof to) != 0)
        return !check(false, "connect to %s", addr);

    /* HELLO, and an open for reading. */
    static const char name[] = "racer 1";
    uint32_t len = htonl(sizeof name - 1);
    uint16_t type[2] = { htons(1), 0 };
    memcpy(buf, &len, 4);
    memcpy(buf + 4, type, 4);
    memcpy(buf + 8, name, sizeof name - 1);
    bool ok = write(out, buf, 8 + sizeof name - 1) == 8 + sizeof name - 1;
    unsigned char body[256];
    struct qnot_connect c = { .op = QNOT_C_OPEN, .ioflag = _IO_FLAG_RD };
    size_t plen = strlen(path + 1) + 1;
    memcpy(body, &c, sizeof c);
    memcpy(body + sizeof c, path + 1, plen);
    body[sizeof c + plen] = '\0';
    size_t size = frame(buf, &h, body, sizeof c + plen + 1);
    ok = ok && write(out, buf, size) == (ssize_t)size &&
         (in = accept(lfd, NULL, NULL)) >= 0;
    setsockopt(in, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ok = ok && get(in, buf, 4);         /* the HELLO of the peer */
    memcpy(&len, buf, 4);
    ok = ok && get(in, buf, 4 + ntohl(len)) && get_reply(in, &h) && h.status >= 0;
    if (!ok)
        return !check(false, "open %s on %s: status %d", path, addr, (int)h.status);

    uint32_t handle = h.handle;
    struct _io_read r = { .type = _IO_READ, .combine_len = sizeof r, .nbytes = 1 };
    for (i = 0; i < n; i++) {
        h = (struct qnot_hdr){ .type = QNOT_IO, .req_id = (uint32_t)i + 2,
                               .handle = handle, .status = 1 };
        size = frame(buf, &h, &r, sizeof r);
        if (write(out, buf, size) != (ssize_t)size)
            break;
        /* The CANCEL comes 0 to 60 us later. */
        double t = now(), gap = (i % 61) / 1e6;
        while (now() - t < gap)
            ;
        h.type = QNOT_CANCEL;
        size = frame(buf, &h, NULL, 0);
        t = now();
        if (write(out, buf, size) != (ssize_t)size || !get_reply(in, &h))
            break;                      /* no reply within 5 s */
        t = now() - t;
        wrong += h.req_id != (uint32_t)i + 2 || h.status != -EINTR;
        late += t > 0.5;
        if (t > longest)
            longest = t;
        if (now() - hello > 0.5) {
            hello = now();
            (void)cmd_udp("QNOT1 HELLO racer 1");
        }
    }
    errno = 0;
    check(i == n && wrong == 0 && late == 0, "%d of %d reads with a CANCEL: "
          "%d wrong, %d later than 0.5 s, longest %.3f s", i, n, wrong, late, longest);
    return g_failed;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";

    setvbuf(stdout, NULL, _IOLBF, BUFSIZ);
    if (strcmp(cmd, "files") == 0 && argc == 4)
        return cmd_files(argv[2], argv[3]);
    if (strcmp(cmd, "notify") == 0 && argc == 3)
        return cmd_notify(argv[2]);
    if (strcmp(cmd, "mixed") == 0 && argc > 2)
        return cmd_mixed(argc - 2, argv + 2);
    if (strcmp(cmd, "leak") == 0 && argc == 4)
        return cmd_leak(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "echo") == 0 && argc == 4)
        cmd_echo(argv[2], argv[3]);
    if (strcmp(cmd, "pingpong") == 0 && argc == 5)
        return cmd_pingpong(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "calls") == 0 && argc == 4)
        return cmd_calls(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "records") == 0 && argc == 5)
        return cmd_records(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "strain") == 0 && argc == 5)
        return cmd_strain(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "wait") == 0 && argc == 4)
        return cmd_wait(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "snowball") == 0 && argc == 3)
        cmd_snowball(argv[2]);
    if (strcmp(cmd, "interrupt") == 0 && argc == 4)
        return cmd_interrupt(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "flood") == 0 && argc == 5)
        return cmd_flood(argv[2], atoi(argv[3]), atoi(argv[4]));
    if (strcmp(cmd, "hammer") == 0 && argc == 5)
        return cmd_hammer(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "race") == 0 && argc == 5)
        return cmd_race(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "equal") == 0 && argc == 5)
        return cmd_equal(argv[2], argv[3], argv[4]);
    if (strcmp(cmd, "load") == 0 && argc == 4)
        return cmd_load(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "watch") == 0 && argc == 4)
        return cmd_watch(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "names") == 0 && argc == 3)
        return cmd_names(atoi(argv[2]));
    if (strcmp(cmd, "udp") == 0 && argc == 3)
        return cmd_udp(argv[2]);
    if (strcmp(cmd, "trickle") == 0 && argc == 4)
        return cmd_trickle(argv[2], atoi(argv[3]));
    fprintf(stderr, "usage: qnot-check files <dir> <dir on another node>\n"
                    "       qnot-check notify <dir>\n"
                    "       qnot-check mixed <dir>...\n"
                    "       qnot-check leak <dir> <n>\n"
                    "       qnot-check echo <dir> <id>\n"
                    "       qnot-check pingpong <dir> <id> <n>\n"
                    "       qnot-check calls <path> <n>\n"
                    "       qnot-check records <dir> <id> <seconds>\n"
                    "       qnot-check strain <dir> <path> <seconds>\n"
                    "       qnot-check wait <path> <seconds>\n"
                    "       qnot-check snowball <id>\n"
                    "       qnot-check interrupt <path> <n>\n"
                    "       qnot-check flood <path> <n> <seconds>\n"
                    "       qnot-check hammer <dir> <id> <seconds>\n"
                    "       qnot-check race <address> <path> <n>\n"
                    "       qnot-check equal <kind> <local> <remote>\n"
                    "       qnot-check load <path> <seconds>\n"
                    "       qnot-check watch <path> <seconds>\n"
                    "       qnot-check names <n>\n"
                    "       qnot-check udp <text>\n"
                    "       qnot-check trickle <address> <seconds>\n");
    return 2;
}
