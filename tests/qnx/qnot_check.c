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
 *   places <path> <path2>  reads of path occupy all places of this node on
 *                        another one. A read of path2 waits, and must start when
 *                        one of them ends, although nothing else happens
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
 *   steady <path> <s>    calls every 2 ms for s seconds, on the test device: how
 *                        many fail, and the longest wait
 *   records <dir> <id> <s>   appends numbered records to a file for s seconds,
 *                        whatever fails, and then looks for each of them
 *   strain <dir> <path> <s>  many different calls on a directory and on a
 *                        /dev/qnot-test for s seconds. They may fail for lack
 *                        of memory, but not give wrong results
 *   raw <addr> <path>    acts as a node that sends messages for the process
 *                        manager, and those that change a file, to a path that
 *                        it may only read. No server may get them
 *   grant <node> <path> <s>  offers path to a program on this node like qnot-on
 *                        its input, twice; prints the two keys; ends after s
 *                        seconds
 *   take <node> <key>    prints what a key of that node gives
 *   greet <addr> <name> <greeting> <s>
 *                        is the node name with this greeting for the qnotd at
 *                        addr, for s seconds
 *   fake <addr> <name> <cert> accepted|refused
 *                        is the node name with the key and certificate
 *                        /lab/pki/<cert>.* for the qnotd at addr, opens / there,
 *                        and checks that it is accepted or refused
 *   sink <s>             accepts and reads the connections to fake nodes of this
 *                        node for s seconds; its own qnotd must not run
 *   names <n> <addr>...  is n nodes one after the other for the qnotd at these
 *                        addresses; its own qnotd must not run
 *   stall <addr> <n>     is n nodes that greet and then stay silent
 *   fuzz <addr> <s> <seed>  is a node that sends random and damaged blocks,
 *                        before, during and after the handshake, for s seconds
 *   begin <addr> <n> <s> is a node that begins n messages of 1 MiB, does not
 *                        end them, and waits s seconds
 *   middle <own> <addr> <port> <addr> <port> watch|change <s> <text>
 *                        is a computer between two nodes, see qnot_middle.c
 *   udp <text>           sends an announcement to the group of qnotd
 *   trickle <addr> <s>   connects to a qnotd and sends a frame, one byte per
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
#include <netinet/in_systm.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/dupfd.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sys/uio.h>

#include "lab_net.h"
#include "qnotd/proto.h"
#include "qnot_equal.h"
#include "qnot_middle.h"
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

static int set_priority(int priority)
{
    struct sched_param param = { .sched_priority = priority };
    return pthread_setschedparam(pthread_self(), SCHED_RR, &param);
}

/* Each argument is <priority>:<priority that the server must see>. */
static int cmd_priority(const char *path, int count, char **pairs)
{
    int fd = open(path, O_RDWR);

    if (fd < 0)
        return !check(false, "open %s", path);
    for (int i = 0; i < count; i++) {
        int own = 0, expected = 0, seen = 0;
        sscanf(pairs[i], "%d:%d", &own, &expected);
        errno = set_priority(own);
        if (!check(errno == 0, "priority %d", own))
            continue;
        errno = devctl(fd, DCMD_TEST_PRIO, NULL, 0, &seen);
        check(errno == 0 && seen == expected,
              "a caller at %d is served at %d, expected %d", own, seen, expected);
    }
    return g_failed;
}

/* Reads or writes blocks of 1 MiB, one after the other. */
static int cmd_stream(const char *path, const char *how, int seconds)
{
    bool in = how[0] == 'r';
    size_t size = 1 << 20, sum = 0;
    char *buf = calloc(1, size);
    int fd = open(path, in ? O_RDONLY : O_WRONLY);

    if (fd < 0 || !buf)
        return !check(false, "open %s", path);
    double start = now(), t;
    while ((t = now() - start) < seconds) {
        ssize_t n = in ? read(fd, buf, size) : write(fd, buf, size);
        if (n <= 0)
            return !check(false, "%s %s", how, path);
        sum += (size_t)n;
    }
    check(true, "%s: %.1f MB/s", in ? "read" : "write", (double)sum / t / 1e6);
    return 0;
}

/* Writes of 1 MiB that are interrupted at any time, and one whose data is
 * missing in part. */
static int cmd_long(const char *path, int n)
{
    size_t size = 1 << 20;
    char *buf = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                     -1, 0);
    int fd = open(path, O_WRONLY), full = 0, ended = 0, other = 0;
    struct sigaction sa = { .sa_handler = on_alarm };
    double longest = 0;

    if (fd < 0 || buf == MAP_FAILED)
        return !check(false, "open %s", path);
    sigaction(SIGALRM, &sa, NULL);
    for (int i = 0; i < n; i++) {
        struct itimerval it = { .it_value.tv_usec = 20 + rand() % 10000 };
        double t = now();
        setitimer(ITIMER_REAL, &it, NULL);
        ssize_t rc = write(fd, buf, size);
        t = now() - t;
        it.it_value.tv_usec = 0;
        setitimer(ITIMER_REAL, &it, NULL);
        if (rc > 0)                     /* the label takes 16 bytes */
            full++;
        else if (rc < 0 && errno == EINTR)
            ended++;
        else
            other++;
        if (t > longest)
            longest = t;
    }
    errno = 0;
    check(other == 0 && ended > 0 && longest < 1, "%d writes of 1 MiB: %d done, "
          "%d interrupted, %d other, longest %.3f s", n, full, ended, other,
          longest);
    munmap(buf + size / 2, size / 2);
    ssize_t rc = write(fd, buf, size);
    check(rc == -1 && errno == EFAULT, "a write with half of the data: %zd", rc);
    rc = write(fd, buf, size / 2);
    check(rc == (ssize_t)size / 2, "the next write");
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

#define PLACES 56                       /* PEER_WORKERS - PEER_RESERVED */

struct place {
    pthread_t   thread;
    int         fd;
    uint64_t    ns;
    atomic_bool done;
};

static void *place_thread(void *arg)
{
    struct place *p = arg;
    (void)read_for(p->fd, p->ns);
    p->done = true;
    return NULL;
}

static int cmd_places(const char *path, const char *path2)
{
    static struct place p[PLACES + 1];
    struct place *last = &p[PLACES];
    int extra[100];

    for (int i = 0; i <= PLACES; i++) {
        p[i].fd = open(i < PLACES ? path : path2, O_RDONLY);
        p[i].ns = (i == 0 ? 4 : 10) * 1000000000ull;
        if (p[i].fd < 0)
            return !check(false, "open %s", i < PLACES ? path : path2);
    }
    for (int i = 0; i < 100; i++)
        extra[i] = open(path2, O_RDONLY);
    for (int i = 0; i < PLACES; i++)
        pthread_create(&p[i].thread, NULL, place_thread, &p[i]);
    sleep(1);
    pthread_create(&last->thread, NULL, place_thread, last);
    sleep(1);
    /* They leave idle threads on the other node. */
    for (int i = 0; i < 100; i++)
        close(extra[i]);
    sleep(1);
    check(!last->done && !p[0].done, "a read waits for a place");
    pthread_join(p[0].thread, NULL);
    double t = now();
    while (!last->done && now() - t < 3)
        usleep(1000);
    check(last->done, "it starts %.3f s after another one ended", now() - t);
    for (int i = 1; i <= PLACES; i++)
        pthread_join(p[i].thread, NULL);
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

static int cmd_steady(const char *path, int seconds)
{
    double end = now() + seconds, longest = 0;
    int fd = -1, calls = 0, failed = 0, last = 0;

    printf("steady\n");
    while (now() < end) {
        int info = 0, rc;
        double t = now();
        if (fd < 0)
            fd = open(path, O_RDWR);
        rc = fd < 0 ? errno : devctl(fd, DCMD_TEST_NONE, NULL, 0, &info);
        t = now() - t;
        if (t > longest)
            longest = t;
        calls++;
        if (rc != EOK) {
            failed++;
            last = rc;
            if (fd >= 0)
                close(fd);
            fd = -1;
        }
        usleep(2000);
    }
    printf("steady: %d calls, %d failed (%d), longest %.0f ms\n", calls, failed, last,
           longest * 1e3);
    return 0;
}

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
    int again = -1;
    end = now() + 30;
reopen:                                 /* the node may go away even now */
    again++;
    while ((fd = open(path, O_RDONLY)) < 0 && now() < end)
        usleep(100000);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
    if (!f)
        return !check(false, "open %s", path);
    memset(found, 0, sizeof found);
    twice = late = bad = 0;
    last = -1;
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
    if (ferror(f) && now() < end) {
        fclose(f);
        goto reopen;
    }
    if (!check(!ferror(f), "records %s: read the file, %d times again", id, again))
        return g_failed;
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

/* Of the last call with a number as result, for the message. */
static long g_detail;

/* What the calls of cmd_strain() returned. */
static struct { unsigned good, failed, busy, wrong, other; double longest; } g_strain;

static bool strained(bool good, const char *what)
{
    int err = errno;

    if (good) {
        g_strain.good++;
    } else if (err == 0) {              /* no error, but a wrong result */
        if (g_strain.wrong++ < 10)
            printf("\nwrong: %s, %ld\n", what, g_detail);
    } else if (err == EBUSY && (strcmp(what, "readdir") == 0 ||
                                strncmp(what, "lseek directory", 15) == 0)) {
        /* opendir() of qnot-agent, sometimes, once it was without memory. See
         * the limitations in the README. */
        g_strain.busy++;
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
        g_detail = n;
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
        g_detail = ready == 1 ? (long)read(fd, back, sizeof back) : ready;
        if (ready == 1 && g_detail == -1 && errno == EAGAIN)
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
          "strain: %u rounds, %u calls good, %u failed, %u EBUSY for a "
          "directory, %u with another error, "
          "%u wrong, longest round %.1f s", round, g_strain.good,
          g_strain.failed, g_strain.busy, g_strain.other, g_strain.wrong, g_strain.longest);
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
    char msg[192];
    unsigned char ttl = 1;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7790) };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct in_addr own = lab_own();
    int n = (int)strlen(lab_announcement(text, own, msg, sizeof msg));

    inet_pton(AF_INET, "239.255.42.1", &to.sin_addr);
    /* There is no default route in the lab: name the interface. */
    if (fd < 0 || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &own, sizeof own) != 0 ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0 ||
        sendto(fd, msg, (size_t)n, 0, (struct sockaddr *)&to, sizeof to) != n)
        return !check(false, "send \"%s\"", text);
    close(fd);
    return 0;
}

static int cmd_grant(const char *node, const char *path, int seconds)
{
    char dir[PATH_MAX];
    struct qnot_fds fds = { { 0 } };
    int32_t agent = 0;

    int fd = open(join(dir, "/net", node), O_RDONLY), file = open(path, O_RDONLY);
    int rc = devctl(fd, QNOT_DCMD_AGENT, &agent, sizeof agent, NULL);
    for (int i = 0; rc == EOK && i < 2; i++) {
        dupfd_handle_t handle;
        if (dupfd_register(agent, file, 0, &handle) != 0)
            rc = errno;
        fds.fd[i] = handle;
    }
    if (rc == EOK)
        rc = devctl(fd, QNOT_DCMD_FDS, &fds, sizeof fds, NULL);
    errno = rc;
    if (!check(rc == EOK, "offer %s", path))
        return 1;
    printf("keys %016llx %016llx\n", (unsigned long long)fds.fd[0],
           (unsigned long long)fds.fd[1]);
    sleep((unsigned)seconds);
    return 0;
}

static int cmd_take(const char *node, const char *key)
{
    char path[PATH_MAX], text[64];

    snprintf(path, sizeof path, "/net/%s/" QNOT_FD_PATH "%s", node, key);
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof text - 1);
    if (n < 0) {
        printf("%s\n", strerror(errno));
        return 1;
    }
    text[n] = '\0';
    printf("%s", text);
    return 0;
}

static int cmd_trickle(const char *addr, int seconds)
{
    /* The header of a HELLO frame of 100 bytes. */
    static const unsigned char hdr[8] = { 0, 0, 0, 100, 0, 1, 0, 0 };
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7791) };
    int fd = lab_socket();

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
    return lab_read(fd, buf, len);
}

/* A frame of the transport: type 1 HELLO, 2 DATA. */
static bool put_frame(int fd, unsigned type, const void *data, size_t len)
{
    uint32_t n = htonl((uint32_t)len);
    uint16_t t[2] = { htons((uint16_t)type), 0 };
    unsigned char head[8];

    memcpy(head, &n, 4);
    memcpy(head + 4, t, 4);
    struct iovec iov[2] = { { .iov_base = head, .iov_len = sizeof head },
                            { .iov_base = (void *)data, .iov_len = len } };
    return writev(fd, iov, 2) == (ssize_t)(sizeof head + len);
}

static bool get_frame(int fd, void *buf, size_t size, size_t *len)
{
    unsigned char head[8];
    uint32_t n;

    if (!get(fd, head, sizeof head))
        return false;
    memcpy(&n, head, 4);
    *len = ntohl(n);
    return *len <= size && get(fd, buf, *len);
}

/* The connection of a fake node to the qnotd at this address, with the HELLO
 * "<name> <instance>" and a greeting. Returns it, or -1. */
static int fake_connect(const char *addr, const char *hello, const char *greeting)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7791) };
    int fd = lab_socket();
    char text[160];

    hello = lab_hello(hello, lab_own(), text, sizeof text);
    inet_pton(AF_INET, addr, &to.sin_addr);
    if (connect(fd, (struct sockaddr *)&to, sizeof to) != 0 ||
        !put_frame(fd, 1, hello, strlen(hello)) ||
        (*greeting && !put_frame(fd, 2, greeting, strlen(greeting)))) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The port of the fake nodes. The qnotd of this node must not run. */
static int fake_listen(void)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7791) };
    int one = 1, fd = lab_socket();

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&any, sizeof any) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#define PKI       "/lab/pki/"
#define GREETING  "QNOT5 tls"

/* A fake node with a certificate of the lab: two connections with a qnotd, and
 * TLS over them. */
struct fake {
    int  out, in;
    SSL *ssl;
    char peer[64];                      /* the name of the qnotd */
    char why[160];                      /* of a failure */
    int  damage;                        /* one of so many frames is damaged */
};

static void damage(unsigned char *buf, size_t len)
{
    for (int i = rand() % 4; len && i >= 0; i--)
        buf[(size_t)rand() % len] ^= (unsigned char)(1 + rand() % 255);
}

/* The connection of the qnotd to the fake node, after its HELLO and its
 * greeting. */
static bool fake_accept(struct fake *f, int lfd)
{
    struct timeval tv = { .tv_sec = 5 };
    char buf[128];
    size_t len;

    /* The qnotd does not come if it has ended the session already. */
    struct pollfd p = { .fd = lfd, .events = POLLIN };
    if (poll(&p, 1, 5000) <= 0)
        return false;
    f->in = accept(lfd, NULL, NULL);
    setsockopt(f->in, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (f->in < 0 || !get_frame(f->in, buf, sizeof buf - 1, &len))
        return false;
    buf[len] = '\0';
    sscanf(buf, "%63s", f->peer);
    return get_frame(f->in, buf, sizeof buf, &len) && len == strlen(GREETING) &&
           memcmp(buf, GREETING, len) == 0;
}

/* Bytes of TLS to the qnotd. */
static bool fake_flush(struct fake *f)
{
    static unsigned char buf[16384];
    int n;

    while ((n = BIO_read(SSL_get_wbio(f->ssl), buf, sizeof buf)) > 0) {
        if (f->damage && rand() % f->damage == 0)
            damage(buf, (size_t)n);
        if (!put_frame(f->out, 2, buf, (size_t)n))
            return false;
    }
    return true;
}

/* One frame of the qnotd into TLS. */
static bool fake_feed(struct fake *f)
{
    static unsigned char buf[16384];
    size_t len;

    return get_frame(f->in, buf, sizeof buf, &len) &&
           BIO_write(SSL_get_rbio(f->ssl), buf, (int)len) == (int)len;
}

static void fake_reason(struct fake *f)
{
    long v = SSL_get_verify_result(f->ssl);
    unsigned long e = ERR_peek_last_error();

    snprintf(f->why, sizeof f->why, "%s", v != X509_V_OK ? X509_verify_cert_error_string(v)
             : e ? ERR_reason_error_string(e) : "the connection ended");
}

/* Be the node of this "<name> <instance>", with the key and certificate PKI/cert,
 * for the qnotd at this address. */
static bool fake_start(struct fake *f, int lfd, const char *addr, const char *hello,
                       const char *cert)
{
    char file[128], name[64];

    *f = (struct fake){ .out = -1, .in = -1, .damage = f->damage };
    snprintf(f->why, sizeof f->why, "no connection");
    f->out = fake_connect(addr, hello, GREETING);
    if (f->out < 0 || !fake_accept(f, lfd))
        return false;

    SSL_CTX *ctx = SSL_CTX_new(TLS_method());
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_num_tickets(ctx, 0);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    snprintf(file, sizeof file, PKI "%s.crt", cert);
    SSL_CTX_use_certificate_chain_file(ctx, file);
    snprintf(file, sizeof file, PKI "%s.key", cert);
    SSL_CTX_use_PrivateKey_file(ctx, file, SSL_FILETYPE_PEM);
    SSL_CTX_load_verify_locations(ctx, PKI "ca.crt", NULL);
    f->ssl = SSL_new(ctx);
    SSL_CTX_free(ctx);
    SSL_set_bio(f->ssl, BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
    SSL_set_hostflags(f->ssl, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    SSL_set1_host(f->ssl, f->peer);
    sscanf(hello, "%63s", name);
    if (strcmp(name, f->peer) < 0)
        SSL_set_connect_state(f->ssl);
    else
        SSL_set_accept_state(f->ssl);
    for (;;) {
        int rc = SSL_do_handshake(f->ssl);
        if (!fake_flush(f))
            break;
        if (rc == 1)
            return true;
        if (SSL_get_error(f->ssl, rc) != SSL_ERROR_WANT_READ || !fake_feed(f))
            break;
    }
    fake_reason(f);
    return false;
}

static void fake_stop(struct fake *f)
{
    SSL_free(f->ssl);
    if (f->out >= 0)
        close(f->out);
    if (f->in >= 0)
        close(f->in);
    *f = (struct fake){ .out = -1, .in = -1 };
}

/* One block with a message to the qnotd. */
static bool fake_send(struct fake *f, const struct qnot_hdr *h, const void *body,
                      size_t len)
{
    static uint32_t number;
    unsigned char buf[512];
    struct qnot_block b = { .number = ++number, .total = (uint32_t)(sizeof *h + len) };

    memcpy(buf, &b, sizeof b);
    memcpy(buf + sizeof b, h, sizeof *h);
    if (len)
        memcpy(buf + sizeof b + sizeof *h, body, len);
    int n = (int)(sizeof b + sizeof *h + len);
    return SSL_write(f->ssl, buf, n) == n && fake_flush(f);
}

/* The next reply. Data that comes with it is skipped. */
static bool get_reply(struct fake *f, struct qnot_hdr *h)
{
    static unsigned char buf[16384];

    for (;;) {
        int n = SSL_read(f->ssl, buf, sizeof buf);
        if (n >= (int)(sizeof(struct qnot_block) + sizeof *h)) {
            memcpy(h, buf + sizeof(struct qnot_block), sizeof *h);
            return true;
        }
        if (n > 0 || SSL_get_error(f->ssl, n) != SSL_ERROR_WANT_READ ||
            !fake_flush(f) || !fake_feed(f)) {
            fake_reason(f);
            return false;
        }
    }
}

/* Open a path on the qnotd for reading. */
static bool fake_open(struct fake *f, const char *path, uint32_t *handle)
{
    unsigned char body[256];
    struct qnot_hdr h = { .type = QNOT_CONNECT, .req_id = 1 };
    struct qnot_connect c = { .op = QNOT_C_OPEN, .ioflag = _IO_FLAG_RD };
    size_t plen = strlen(path + 1) + 1;

    memcpy(body, &c, sizeof c);
    memcpy(body + sizeof c, path + 1, plen);
    body[sizeof c + plen] = '\0';
    if (!fake_send(f, &h, body, sizeof c + plen + 1) || !get_reply(f, &h))
        return false;
    *handle = h.handle;
    if (h.status < 0)
        snprintf(f->why, sizeof f->why, "status %d", (int)h.status);
    return h.status >= 0;
}

/* Be the node "racer" for the qnotd at this address, and open a path there for
 * reading. The qnotd of this node must not run. */
static bool racer(struct fake *f, const char *addr, const char *path, uint32_t *handle)
{
    char hello[32];

    snprintf(hello, sizeof hello, "racer %d", (int)getpid());
    int lfd = fake_listen();
    bool ok = lfd >= 0 && fake_start(f, lfd, addr, hello, "racer") &&
              fake_open(f, path, handle);
    if (lfd >= 0)
        close(lfd);
    return ok || check(false, "open %s on %s: %s", path, addr, f->why);
}

/* Accept the connections of qnotds to the fake nodes of this node, and read
 * them, for some seconds. */
static int cmd_sink(int seconds)
{
    struct pollfd p[16] = { { .fd = fake_listen(), .events = POLLIN } };
    int n = 1;
    double end = now() + seconds;

    if (!check(p[0].fd >= 0, "port 7791"))
        return g_failed;
    while (now() < end && poll(p, (nfds_t)n, 100) >= 0) {
        if ((p[0].revents & POLLIN) && n < 16)
            p[n++] = (struct pollfd){ .fd = accept(p[0].fd, NULL, NULL),
                                      .events = POLLIN };
        for (int i = 1; i < n; i++) {
            char buf[512];
            if ((p[i].revents & (POLLIN | POLLHUP)) && read(p[i].fd, buf, sizeof buf) <= 0) {
                close(p[i].fd);
                p[i--] = p[--n];
            }
        }
    }
    return g_failed;
}

/* Without a certificate, try to end the sessions of the node name for some
 * seconds: learn its instance from its HELLO, then announce that it stopped,
 * that it restarted and that it moved, and connect to addr in its name. The
 * qnotd of this node must not run. */
static int cmd_forge(const char *addr, const char *name, int seconds)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7790) };
    struct ip_mreq mreq = { .imr_interface = lab_own() };
    char buf[192], word[24], verb[16], who[64], inst[24] = "", text[160];
    int one = 1, fd = socket(AF_INET, SOCK_DGRAM, 0);
    double end = now() + 10;

    inet_pton(AF_INET, "239.255.42.1", &mreq.imr_multiaddr);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (!check(fd >= 0 && bind(fd, (struct sockaddr *)&any, sizeof any) == 0 &&
               setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) == 0,
               "join the group"))
        return g_failed;
    while (!inst[0] && now() < end) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0)
            continue;
        ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
        buf[n > 0 ? n : 0] = '\0';
        if (sscanf(buf, "%23s %15s %63s %23s", word, verb, who, inst) != 4 ||
            strcmp(verb, "HELLO") != 0 || strcmp(who, name) != 0)
            inst[0] = '\0';
    }
    close(fd);
    if (!check(inst[0], "a HELLO of %s", name))
        return g_failed;
    printf("forging %s %s\n", name, inst);
    fflush(stdout);

    end = now() + seconds;
    for (int i = 0; now() < end; i++) {
        snprintf(text, sizeof text, "QNOT5 BYE %s %s", name, inst);
        (void)cmd_udp(text);
        snprintf(text, sizeof text, "QNOT5 HELLO %s %s", name, inst);   /* moved */
        (void)cmd_udp(text);
        snprintf(text, sizeof text, "QNOT5 HELLO %s %d", name, 900000 + i);
        (void)cmd_udp(text);
        snprintf(text, sizeof text, "%s %s", name, inst);
        int c = fake_connect(addr, text, "");
        usleep(100000);
        if (c >= 0)
            close(c);
        usleep(200000);
    }
    printf("forged\n");
    return g_failed;
}

/* Wait for an announcement of name, then send copies of it with the source
 * address addr for some seconds, also after name has stopped. */
static int cmd_haunt(const char *name, const char *addr, int seconds)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7790) };
    struct sockaddr_in to = { .sin_family = AF_INET };
    struct ip_mreq mreq = { .imr_interface = lab_own() };
    struct ip ip = { .ip_v = 4, .ip_hl = 5, .ip_ttl = 1, .ip_p = IPPROTO_UDP };
    struct udphdr udp = { .uh_sport = htons(7790), .uh_dport = htons(7790) };
    char buf[192], last[192] = "", word[24], verb[16], who[64];
    unsigned char packet[sizeof ip + sizeof udp + sizeof last];
    int one = 1, fd = socket(AF_INET, SOCK_DGRAM, 0);
    double end = now() + 10;

    inet_pton(AF_INET, "239.255.42.1", &mreq.imr_multiaddr);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (!check(fd >= 0 && bind(fd, (struct sockaddr *)&any, sizeof any) == 0 &&
               setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) == 0,
               "join the group"))
        return g_failed;
    while (!last[0] && now() < end) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0)
            continue;
        ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
        buf[n > 0 ? n : 0] = '\0';
        if (sscanf(buf, "%23s %15s %63s", word, verb, who) == 3 &&
            strcmp(verb, "HELLO") == 0 && strcmp(who, name) == 0)
            snprintf(last, sizeof last, "%s", buf);
    }
    close(fd);
    if (!check(last[0], "a HELLO of %s", name))
        return g_failed;

    /* A raw packet: the source address is anybody's choice. */
    size_t n = strlen(last), len = sizeof ip + sizeof udp + n;
    ip.ip_len = htons((uint16_t)len);
    ip.ip_dst = mreq.imr_multiaddr;
    inet_pton(AF_INET, addr, &ip.ip_src);
    udp.uh_ulen = htons((uint16_t)(sizeof udp + n));
    memcpy(packet, &ip, sizeof ip);
    memcpy(packet + sizeof ip, &udp, sizeof udp);
    memcpy(packet + sizeof ip + sizeof udp, last, n);
    to.sin_addr = mreq.imr_multiaddr;
    fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    if (!check(fd >= 0 &&
               setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one, sizeof one) == 0 &&
               setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &mreq.imr_interface,
                          sizeof mreq.imr_interface) == 0, "a raw socket"))
        return g_failed;
    printf("haunting %s from %s\n", name, addr);
    fflush(stdout);
    int sent = 0;
    for (end = now() + seconds; now() < end; usleep(200000))
        sent += sendto(fd, packet, len, 0, (struct sockaddr *)&to, sizeof to) ==
                (ssize_t)len;
    close(fd);
    check(sent > 0, "send the announcements");
    printf("haunted: %d sent\n", sent);
    return g_failed;
}

/* Be a node with this greeting, or none if it is empty, for some seconds. */
static int cmd_greet(const char *addr, const char *name, const char *greeting,
                     int seconds)
{
    char hello[80], text[96];

    snprintf(hello, sizeof hello, "%s 1", name);
    snprintf(text, sizeof text, "QNOT5 HELLO %s", hello);
    int fd = fake_connect(addr, hello, greeting);
    if (!check(fd >= 0, "connect to %s", addr))
        return g_failed;
    for (int i = 0; i < 2 * seconds; i++) {
        (void)cmd_udp(text);
        usleep(500000);
    }
    close(fd);
    return g_failed;
}

/* Be the node name with the certificate cert for the qnotd at this address,
 * and open / there. want: accepted or refused. */
static int cmd_fake(const char *addr, const char *name, const char *cert,
                    const char *want)
{
    struct fake f = { .damage = 0 };
    uint32_t handle;
    char hello[80];

    snprintf(hello, sizeof hello, "%s %d", name, (int)getpid());
    int lfd = fake_listen();
    bool ok = lfd >= 0 && fake_start(&f, lfd, addr, hello, cert) &&
              fake_open(&f, "/", &handle);
    errno = 0;
    check(ok == (strcmp(want, "accepted") == 0), "%s with the certificate %s: %s",
          name, cert, ok ? "accepted" : f.why);
    fake_stop(&f);
    if (lfd >= 0)
        close(lfd);
    return g_failed;
}

/* Nodes name0, name1, ... come and go, one after the other, for the qnotd at
 * these addresses. Each opens / there, so that it is surely accepted. */
static int cmd_names(int count, int naddr, char **addr)
{
    int failed = 0, lfd = fake_listen();
    char why[160] = "";

    if (!check(lfd >= 0, "port 7791"))
        return g_failed;
    for (int i = 0; i < count; i++) {
        char hello[64], text[80];
        struct fake f[8] = { { .damage = 0 } };
        uint32_t handle;
        int ok = 0;
        snprintf(hello, sizeof hello, "name%d 1", i);
        for (int j = 0; j < naddr && j < 8; j++) {
            if (fake_start(&f[j], lfd, addr[j], hello, "names") &&
                fake_open(&f[j], "/", &handle))
                ok++;
            else
                snprintf(why, sizeof why, "%s: %s", hello, f[j].why);
        }
        failed += ok != naddr;
        snprintf(text, sizeof text, "QNOT5 BYE %s", hello);
        (void)cmd_udp(text);
        usleep(50000);
        for (int j = 0; j < naddr && j < 8; j++)
            fake_stop(&f[j]);
    }
    errno = 0;
    check(failed == 0, "%d nodes, one after the other: %d not accepted%s%s", count,
          failed, *why ? ", the last " : "", why);
    return g_failed;
}

/* Sessions of fake nodes that greet, announce themselves, and else stay silent.
 * The qnotd at this address takes 8 of them into the handshake and refuses the
 * others at once; it ends the 8 after 10 s. */
static int cmd_stall(const char *addr, int count)
{
    struct pollfd p[64];
    double closed[64], start = now();
    int n = 0, lfd = fake_listen();

    if (!check(lfd >= 0, "port 7791") || count > 32)
        return g_failed;
    for (int i = 0; i < count; i++) {
        char hello[32];
        snprintf(hello, sizeof hello, "stall%d 1", i);
        closed[i] = -1;
        p[n++] = (struct pollfd){ .fd = fake_connect(addr, hello, GREETING),
                                  .events = POLLIN };
        if (p[i].fd < 0)
            closed[i] = 0;
    }
    p[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
    double announced = 0;
    for (int open = count; open > 0 && now() < start + 20;) {
        if (now() - announced >= 0.5) {
            announced = now();
            for (int i = 0; i < count; i++) {
                char text[64];
                snprintf(text, sizeof text, "QNOT5 HELLO stall%d 1", i);
                (void)cmd_udp(text);
            }
        }
        if (poll(p, (nfds_t)n, 100) < 0)
            break;
        if ((p[count].revents & POLLIN) && n < 64)
            p[n++] = (struct pollfd){ .fd = accept(lfd, NULL, NULL), .events = POLLIN };
        for (int i = 0; i < n; i++) {
            char buf[512];
            if (i == count || p[i].fd < 0 || !(p[i].revents & (POLLIN | POLLHUP | POLLERR)) ||
                read(p[i].fd, buf, sizeof buf) > 0)
                continue;
            close(p[i].fd);
            p[i].fd = -1;               /* poll() skips it */
            if (i < count) {
                closed[i] = now() - start;
                open--;
            }
        }
    }
    int fast = 0, late = 0;
    double first = 99, last = 0;
    for (int i = 0; i < count; i++) {
        if (closed[i] >= 0 && closed[i] < 2) {
            fast++;
        } else if (closed[i] >= 2) {
            late++;
            first = closed[i] < first ? closed[i] : first;
            last = closed[i] > last ? closed[i] : last;
        }
    }
    errno = 0;
    check(fast == count - 8, "%d of %d silent nodes refused at once", fast, count);
    check(late == 8 && first >= 9 && last <= 13,
          "%d silent nodes in the handshake, ended after %.1f to %.1f s", late,
          late ? first : 0, last);
    for (int i = 0; i < n; i++)
        if (p[i].fd >= 0)
            close(p[i].fd);
    return g_failed;
}

static void random_bytes(unsigned char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (unsigned char)rand();
}

/* Connections that wait in the queue of the port belong to older sessions. */
static void drain_port(int lfd)
{
    struct pollfd p = { .fd = lfd, .events = POLLIN };

    while (poll(&p, 1, 0) > 0) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0)
            break;
        close(fd);
    }
}

/* A block that looks like one of qnot, with some random fields. Returns its
 * length. */
static size_t random_block(unsigned char *buf, size_t size)
{
    static const uint16_t types[] = {
        QNOT_CONNECT, QNOT_IO, QNOT_CLOSE, QNOT_CANCEL, QNOT_EVENT,
        QNOT_CONNECT | QNOT_REPLY, QNOT_IO | QNOT_REPLY, 0, 6, 0xffff };
    static const char *const paths[] = {
        "", "lab/pub/f", "lab/pub", "lab/pub/../secret/f", "..", "lab/pub/new",
        "//", "lab/pub/f/", "proc/1/as" };
    struct qnot_block b = { .number = (uint32_t)rand() % 8 };
    struct qnot_hdr h = { .type = types[rand() % 10], .prio = (uint16_t)rand(),
                          .req_id = (uint32_t)rand() % 16,
                          .handle = (uint32_t)rand() % 16,
                          .status = rand() % 3 ? rand() % 4096 : (int32_t)rand() * 2 };
    size_t len = sizeof b + sizeof h, body = (size_t)rand() % 300;

    if (rand() % 8 == 0) {              /* nothing but noise */
        len = (size_t)rand() % size;
        random_bytes(buf, len);
        return len;
    }
    random_bytes(buf + len, body);
    if (h.type == QNOT_CONNECT && rand() % 4) {
        struct qnot_connect c;
        random_bytes((void *)&c, sizeof c);
        c.op = (uint16_t)(rand() % 9);
        if (rand() % 2)
            c.flags &= QNOT_CF_ONCE;
        const char *path = paths[rand() % 9], *path2 = paths[rand() % 9];
        memcpy(buf + len, &c, sizeof c);
        body = sizeof c;
        memcpy(buf + len + body, path, strlen(path) + 1);
        body += strlen(path) + 1;
        memcpy(buf + len + body, path2, strlen(path2) + 1);
        body += strlen(path2) + (size_t)(rand() % 4 != 0);
        body += (size_t)rand() % 64;
    } else if (h.type == QNOT_IO) {
        uint16_t type = (uint16_t)(_IO_CONNECT + rand() % 0x30);
        memcpy(buf + len, &type, sizeof type);
    }
    len += body;
    b.total = (uint32_t)(len - sizeof b);
    switch (rand() % 8) {
    case 0: b.total += (uint32_t)rand() % 2000; break;
    case 1: b.offset = (uint32_t)rand() % 2000; break;
    case 2: b.total = (uint32_t)rand() * 2; break;
    case 3: b.flags = (uint32_t)rand() % 4; break;
    }
    memcpy(buf, &b, sizeof b);
    memcpy(buf + sizeof b, &h, sizeof h);
    return len;
}

/* Is this node accepted, and does the qnotd answer it? Some sessions before may
 * still be ending. */
static int g_again;

static bool accepted(struct fake *f, int lfd, const char *addr, const char *name)
{
    static unsigned instance;
    uint32_t handle;

    for (int i = 0; i < 20; i++) {
        char hello[64];
        snprintf(hello, sizeof hello, "%s %d.%u", name, (int)getpid(), ++instance);
        drain_port(lfd);
        if (fake_start(f, lfd, addr, hello, *name == 'n' ? "names" : name) &&
            fake_open(f, "/lab/pub/f", &handle))
            return true;
        fake_stop(f);
        g_again++;
        usleep(200000);
    }
    return false;
}

/* Random and damaged input for the qnotd at this address. name0 is the client
 * of TLS, racer the server. */
static int cmd_fuzz(const char *addr, int seconds, unsigned seed)
{
    enum { Z_NOISE, Z_FRAMES, Z_HANDSHAKE, Z_DAMAGED, Z_RECORDS, Z_BLOCKS, Z_KINDS };
    static unsigned char buf[16384];
    int count[Z_KINDS] = { 0 }, blocks = 0, refused = 0, lfd = fake_listen();
    double end = now() + seconds;
    struct fake f = { .damage = 0 };

    signal(SIGPIPE, SIG_IGN);
    srand(seed);
    if (!check(lfd >= 0, "port 7791"))
        return g_failed;
    for (unsigned i = 0; now() < end; i++) {
        const char *name = rand() % 2 ? "name0" : "racer";
        int kind = (int)(i % Z_KINDS);
        char hello[64];
        snprintf(hello, sizeof hello, "%s %u.%u", name, seed, i);
        count[kind]++;
        drain_port(lfd);
        if (kind <= Z_HANDSHAKE) {
            int fd = fake_connect(addr, kind == Z_NOISE ? "" : hello,
                                  kind == Z_HANDSHAKE ? GREETING : "");
            for (int n = 1 + rand() % 5; fd >= 0 && n > 0; n--) {
                size_t len = (size_t)rand() % (rand() % 4 ? 300 : sizeof buf);
                random_bytes(buf, len);
                if (kind == Z_NOISE) {
                    if (write(fd, buf, len) < 0)
                        break;
                    continue;
                }
                if (kind == Z_HANDSHAKE && len > 5 && rand() % 2) {
                    /* The header of a TLS record */
                    buf[0] = (unsigned char)(20 + rand() % 5);
                    buf[1] = buf[2] = 3;
                    buf[3] = (unsigned char)((len - 5) >> 8);
                    buf[4] = (unsigned char)(len - 5);
                }
                if (!put_frame(fd, rand() % 8 ? 2 : (unsigned)rand(), buf, len))
                    break;
            }
            usleep(5000);
            if (fd >= 0)
                close(fd);
            continue;
        }
        f.damage = kind == Z_DAMAGED ? 2 : 0;
        bool ok = kind == Z_DAMAGED
                      ? fake_start(&f, lfd, addr, hello, *name == 'n' ? "names" : name)
                      : accepted(&f, lfd, addr, name);
        f.damage = 0;
        if (!ok) {
            refused += kind != Z_DAMAGED;
            fake_stop(&f);
            continue;
        }
        if (kind == Z_RECORDS) {
            size_t len = random_block(buf, 2000);
            if (len > 0)
                SSL_write(f.ssl, buf, (int)len);
            f.damage = 1;
            (void)fake_flush(&f);
            f.damage = 0;
        }
        for (int n = kind == Z_BLOCKS ? 1 + rand() % 60 : 0; n > 0; n--) {
            size_t len = random_block(buf, 2000);
            if (len > 0 && (SSL_write(f.ssl, buf, (int)len) <= 0 || !fake_flush(&f)))
                break;
            blocks++;
        }
        usleep(5000);
        fake_stop(&f);
    }
    errno = 0;
    check(refused == 0, "%d times noise, %d frames, %d handshakes of noise, "
          "%d damaged handshakes, %d damaged records, %d sessions with %d random "
          "blocks; %d times not accepted, %d times only later", count[Z_NOISE], count[Z_FRAMES],
          count[Z_HANDSHAKE], count[Z_DAMAGED], count[Z_RECORDS], count[Z_BLOCKS], blocks,
          refused, g_again);
    bool ok = accepted(&f, lfd, addr, "racer");
    check(ok, "a good session after them: %s", ok ? "accepted" : f.why);
    fake_stop(&f);
    return g_failed;
}

/* Messages that begin and do not end. */
static int cmd_begin(const char *addr, int n, int seconds)
{
    static unsigned char buf[200];
    struct fake f = { .damage = 0 };
    int i, lfd = fake_listen();

    signal(SIGPIPE, SIG_IGN);
    if (!check(lfd >= 0 && accepted(&f, lfd, addr, "racer"), "a session"))
        return g_failed;
    for (i = 0; i < n; i++) {
        struct qnot_block b = { .number = 1000u + (uint32_t)i, .total = QNOT_MSG_MAX };
        struct qnot_hdr h = { .type = QNOT_IO, .prio = 10,
                              .req_id = 1000u + (uint32_t)i };
        memcpy(buf, &b, sizeof b);
        memcpy(buf + sizeof b, &h, sizeof h);
        if (SSL_write(f.ssl, buf, sizeof buf) != (int)sizeof buf || !fake_flush(&f))
            break;
    }
    printf("begun %d\n", i);
    fflush(stdout);
    sleep((unsigned)seconds);
    fake_stop(&f);
    return g_failed;
}

/* Messages that no qnotd sends, on a file that is open for reading. */
static int cmd_raw(const char *addr, const char *path)
{
    struct fake f = { .damage = 0 };
    int passed = 0;
    uint32_t handle;
    uint16_t msg[64] = { 0 };

    alarm(30);
    if (!racer(&f, addr, path, &handle))
        return g_failed;
    for (unsigned i = 0; i <= _IO_CONNECT + 5; i++) {
        static const uint16_t change[] = { _IO_CHMOD, _IO_CHOWN, _IO_UTIME,
                                           _IO_SPACE, _IO_OPENFD };
        struct qnot_hdr h = { .type = QNOT_IO, .req_id = i + 2, .handle = handle,
                              .status = 64 };
        bool system = i <= _IO_CONNECT;
        msg[0] = system ? (uint16_t)i : change[i - _IO_CONNECT - 1];
        msg[1] = system ? 0xffff : sizeof msg;
        if (!fake_send(&f, &h, msg, sizeof msg) || !get_reply(&f, &h))
            return !check(false, "message type %#x: no reply", msg[0]);
        if (system ? h.status != -ENOSYS : h.status != -EACCES) {
            printf("type %#x: %d\n", msg[0], (int)h.status);
            passed++;
        }
    }
    errno = 0;
    check(passed == 0, "%s: %d of %d messages reach a server", path, passed,
          _IO_CONNECT + 6);
    return g_failed;
}

static int cmd_race(const char *addr, const char *path, int n)
{
    struct fake f = { .damage = 0 };
    int i, wrong = 0, late = 0;
    struct qnot_hdr h;
    double longest = 0, hello = now();
    char announcement[48];
    uint32_t handle;

    snprintf(announcement, sizeof announcement, "QNOT5 HELLO racer %d", (int)getpid());
    if (!racer(&f, addr, path, &handle))
        return g_failed;
    struct _io_read r = { .type = _IO_READ, .combine_len = sizeof r, .nbytes = 1 };
    for (i = 0; i < n; i++) {
        h = (struct qnot_hdr){ .type = QNOT_IO, .req_id = (uint32_t)i + 2,
                               .handle = handle, .status = 1 };
        if (!fake_send(&f, &h, &r, sizeof r))
            break;
        /* The CANCEL comes 0 to 60 us later. */
        double t = now(), gap = (i % 61) / 1e6;
        while (now() - t < gap)
            ;
        h.type = QNOT_CANCEL;
        t = now();
        if (!fake_send(&f, &h, NULL, 0) || !get_reply(&f, &h))
            break;                      /* no reply within 5 s */
        t = now() - t;
        wrong += h.req_id != (uint32_t)i + 2 || h.status != -EINTR;
        late += t > 0.5;
        if (t > longest)
            longest = t;
        if (now() - hello > 0.5) {
            hello = now();
            (void)cmd_udp(announcement);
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
    if (strcmp(cmd, "priority") == 0 && argc > 3)
        return cmd_priority(argv[2], argc - 3, argv + 3);
    if (strcmp(cmd, "stream") == 0 && argc == 5)
        return cmd_stream(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "long") == 0 && argc == 4)
        return cmd_long(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "steady") == 0 && argc == 4)
        return cmd_steady(argv[2], atoi(argv[3]));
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
    if (strcmp(cmd, "places") == 0 && argc == 4)
        return cmd_places(argv[2], argv[3]);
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
    if (strcmp(cmd, "grant") == 0 && argc == 5)
        return cmd_grant(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "take") == 0 && argc == 4)
        return cmd_take(argv[2], argv[3]);
    if (strcmp(cmd, "fake") == 0 && argc == 6)
        return cmd_fake(argv[2], argv[3], argv[4], argv[5]);
    if (strcmp(cmd, "forge") == 0 && argc == 5)
        return cmd_forge(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "haunt") == 0 && argc == 5)
        return cmd_haunt(argv[2], argv[3], atoi(argv[4]));
    if (strcmp(cmd, "greet") == 0 && argc == 6)
        return cmd_greet(argv[2], argv[3], argv[4], atoi(argv[5]));
    if (strcmp(cmd, "sink") == 0 && argc == 3)
        return cmd_sink(atoi(argv[2]));
    if (strcmp(cmd, "names") == 0 && argc > 3)
        return cmd_names(atoi(argv[2]), argc - 3, argv + 3);
    if (strcmp(cmd, "stall") == 0 && argc == 4)
        return cmd_stall(argv[2], atoi(argv[3]));
    if (strcmp(cmd, "fuzz") == 0 && argc == 5)
        return cmd_fuzz(argv[2], atoi(argv[3]), (unsigned)atoi(argv[4]));
    if (strcmp(cmd, "begin") == 0 && argc == 5)
        return cmd_begin(argv[2], atoi(argv[3]), atoi(argv[4]));
    if (strcmp(cmd, "middle") == 0 && argc == 10)
        return cmd_middle(argv + 2);
    if (strcmp(cmd, "raw") == 0 && argc == 4)
        return cmd_raw(argv[2], argv[3]);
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
                    "       qnot-check priority <path> <own>:<expected>...\n"
                    "       qnot-check stream <path> read|write <seconds>\n"
                    "       qnot-check long <path> <n>\n"
                    "       qnot-check steady <path> <seconds>\n"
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
                    "       qnot-check grant <node> <path> <seconds>\n"
                    "       qnot-check take <node> <key>\n"
                    "       qnot-check greet <address> <name> <greeting> <seconds>\n"
                    "       qnot-check fake <address> <name> <cert> accepted|refused\n"
                    "       qnot-check forge <address> <name> <seconds>\n"
                    "       qnot-check haunt <name> <address> <seconds>\n"
                    "       qnot-check sink <seconds>\n"
                    "       qnot-check names <n> <addr>...\n"
                    "       qnot-check stall <address> <n>\n"
                    "       qnot-check fuzz <address> <seconds> <seed>\n"
                    "       qnot-check begin <address> <n> <seconds>\n"
                    "       qnot-check middle <own> <address> <port> <address> "
                    "<port> watch|change <seconds> <text>\n"
                    "       qnot-check raw <address> <path>\n"
                    "       qnot-check udp <text>\n"
                    "       qnot-check trickle <address> <seconds>\n");
    return 2;
}
