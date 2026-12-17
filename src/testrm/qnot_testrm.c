/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-testrm: a small resource manager to test qnot with.
 *
 *   qnot-testrm            serves /dev/qnot-test until it is stopped
 *   qnot-testrm -s         serves /dev/qnot-stall, where a read blocks until the
 *                          client is interrupted
 *   qnot-testrm -c <path>  checks such a device, locally or on another node
 *                          (/net/<node>/dev/qnot-test); exits 0 if it passes
 *
 * The device returns on read what was last written to it. Its devctl,
 * DCMD_QNOT_TEST, takes a block of data and returns it changed, so that both
 * directions are checked.
 *
 * For select(), poll() and ionotify() it can be read while there is data after
 * the offset, and written while the store is not full. Every write signals
 * input.
 */
#include "qnot_testrm.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#define DEVICE     "/dev/qnot-test"
#define STALLED    "/dev/qnot-stall"
#define STORE_MAX  65536
#define DCMD_UNKNOWN    __DIOTF(_DCMD_MISC, 0x52, uint32_t)

static iofunc_attr_t g_attr;            /* nbytes: how much of g_store is used */
static uint8_t       g_store[STORE_MAX];
static iofunc_notify_t g_notify[3];
static bool            g_stall;

/* What the device does to a block. Returns the sum of the input bytes. */
static int transform(const struct test_block *in, struct test_block *out)
{
    int sum = 0;
    out->seq = in->seq + 1;
    for (size_t i = 0; i < TEST_BLOCK; i++) {
        sum += in->data[i];
        out->data[TEST_BLOCK - 1 - i] = (uint8_t)~in->data[i];
    }
    return sum;
}

/* ------------------------------------------------------------------ */
/* Resource manager (one thread)                                       */
/* ------------------------------------------------------------------ */

/* Where a read or write starts: the offset of the open file, or the one in
 * the message for pread() and pwrite(). hdr: length of the message header. */
static int get_offset(resmgr_context_t *ctp, uint32_t xtype, off_t current,
                      size_t *hdr, off_t *off)
{
    struct _xtype_offset x;

    switch (xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
        *off = current;
        break;
    case _IO_XTYPE_OFFSET:
        if (resmgr_msgget(ctp, &x, sizeof x, *hdr) != sizeof x)
            return EINVAL;
        *hdr += sizeof x;
        *off = (off_t)x.offset;
        break;
    default:
        return ENOSYS;
    }
    return *off < 0 ? EINVAL : EOK;
}

static int t_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    size_t hdr = sizeof msg->i, n = _IO_READ_GET_NBYTES(msg), left;
    off_t off;
    int rc = iofunc_read_verify(ctp, msg, ocb, NULL);

    if (rc == EOK && g_stall)
        return _RESMGR_NOREPLY;         /* t_unblock() answers */
    if (rc == EOK)
        rc = get_offset(ctp, msg->i.xtype, ocb->offset, &hdr, &off);
    if (rc != EOK)
        return rc;
    left = off < (off_t)g_attr.nbytes ? (size_t)(g_attr.nbytes - off) : 0;
    if (n > left)
        n = left;
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE)
        ocb->offset += (off_t)n;
    MsgReply(ctp->rcvid, (long)n, n ? g_store + off : NULL, n);
    return _RESMGR_NOREPLY;
}

/* The device then holds what is before the offset, and the new data. */
static int t_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    size_t hdr = sizeof msg->i, n = _IO_WRITE_GET_NBYTES(msg);
    off_t off, current = ocb->ioflag & O_APPEND ? (off_t)g_attr.nbytes : ocb->offset;
    int rc = iofunc_write_verify(ctp, msg, ocb, NULL);

    if (rc == EOK)
        rc = get_offset(ctp, msg->i.xtype, current, &hdr, &off);
    if (rc != EOK)
        return rc;
    if (off > (off_t)g_attr.nbytes)
        return EINVAL;
    if (off == STORE_MAX && n > 0)
        return ENOSPC;
    if (n > STORE_MAX - (size_t)off)
        n = STORE_MAX - (size_t)off;
    if (n && resmgr_msgget(ctp, g_store + off, n, hdr) != (ssize_t)n)
        return EFAULT;
    g_attr.nbytes = off + (off_t)n;
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE)
        ocb->offset = off + (off_t)n;
    iofunc_notify_trigger(g_notify, 1, IOFUNC_NOTIFY_INPUT);
    if (g_attr.nbytes < STORE_MAX)
        iofunc_notify_trigger(g_notify, 1, IOFUNC_NOTIFY_OUTPUT);
    _IO_SET_WRITE_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}

static int t_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    static struct test_block in, out;
    struct _io_devctl_reply h = { 0 };
    size_t n = msg->i.nbytes;
    const void *data = &out;
    uint8_t *any = NULL;
    iov_t iov[2];

    switch ((unsigned)msg->i.dcmd) {
    case DCMD_TEST_NONE:
        h.ret_val = 77;
        break;
    case DCMD_TEST_PRIO:
        h.ret_val = ctp->info.priority;
        break;
    case DCMD_TEST_FROM:
        out.seq = 1;
        for (size_t i = 0; i < TEST_BLOCK; i++)
            out.data[i] = (uint8_t)(3 * i);
        h.nbytes = sizeof out;
        break;
    case DCMD_QNOT_TEST:
    case DCMD_TEST_TO:
    case DCMD_TEST_SHORT:
        if (n != sizeof in ||
            resmgr_msgget(ctp, &in, sizeof in, sizeof msg->i) != sizeof in)
            return EINVAL;
        h.ret_val = transform(&in, &out);
        h.nbytes = msg->i.dcmd == (int)DCMD_QNOT_TEST ? sizeof out
                 : msg->i.dcmd == (int)DCMD_TEST_SHORT ? 100 : 0;
        break;
    case DCMD_TEST_ANY:
        if ((any = malloc(n ? n : 1)) == NULL)
            return ENOMEM;
        if (resmgr_msgget(ctp, any, n, sizeof msg->i) != (ssize_t)n) {
            free(any);
            return EINVAL;
        }
        for (size_t i = 0; i < n; i++)
            any[i] = (uint8_t)~any[i];
        data = any;
        h.nbytes = (uint32_t)n;
        break;
    case DCMD_TEST_ERROR: {
        uint32_t err = 0;
        if (resmgr_msgget(ctp, &err, sizeof err, sizeof msg->i) != sizeof err)
            return EINVAL;
        return (int)err;
    }
    default: {
        int rc = iofunc_devctl_default(ctp, msg, ocb);
        return rc == _RESMGR_DEFAULT ? ENOTTY : rc;
    }
    }
    SETIOV(&iov[0], &h, sizeof h);
    SETIOV(&iov[1], (void *)data, h.nbytes);
    MsgReplyv(ctp->rcvid, EOK, iov, 2);
    free(any);
    return _RESMGR_NOREPLY;
}

static int t_notify(resmgr_context_t *ctp, io_notify_t *msg, RESMGR_OCB_T *ocb)
{
    int trig = 0;
    if (ocb->offset < (off_t)g_attr.nbytes)
        trig |= (int)_NOTIFY_COND_INPUT;
    if (g_attr.nbytes < STORE_MAX)
        trig |= (int)_NOTIFY_COND_OUTPUT;
    return iofunc_notify(ctp, msg, g_notify, trig, NULL, NULL);
}

static int t_close_dup(resmgr_context_t *ctp, io_close_t *msg, RESMGR_OCB_T *ocb)
{
    iofunc_notify_remove(ctp, g_notify);
    return iofunc_close_dup_default(ctp, msg, ocb);
}

/* Only reads of the stalled device are ever blocked here. */
static int t_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    (void)msg;
    (void)ocb;
    MsgError(ctp->rcvid, EINTR);
    return _RESMGR_NOREPLY;
}

static int serve(const char *device)
{
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    resmgr_attr_t rattr;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("qnot-testrm: dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = t_read;
    io_funcs.read64 = t_read;
    io_funcs.write = t_write;
    io_funcs.write64 = t_write;
    io_funcs.devctl = t_devctl;
    io_funcs.notify = t_notify;
    io_funcs.notify64 = t_notify;
    io_funcs.close_dup = t_close_dup;
    if (g_stall)
        io_funcs.unblock = t_unblock;
    IOFUNC_NOTIFY_INIT(g_notify);
    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);

    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, device, _FTYPE_ANY, 0, &connect_funcs,
                      &io_funcs, &g_attr) == -1) {
        fprintf(stderr, "qnot-testrm: resmgr_attach %s: %s\n", device,
                strerror(errno));
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        dispatch_context_t *got = dispatch_block(ctp);
        if (!got) {
            if (errno == EINTR)
                continue;
            perror("qnot-testrm: dispatch_block");
            return 1;
        }
        ctp = got;
        dispatch_handler(ctp);
    }
}

/* ------------------------------------------------------------------ */
/* Check                                                               */
/* ------------------------------------------------------------------ */

static int g_failed;

static void result(const char *what, bool ok, const char *detail)
{
    printf("%s: %s%s%s\n", ok ? "pass" : "FAIL", what, ok ? "" : ": ",
           ok ? "" : detail);
    if (!ok)
        g_failed = 1;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* After 0.2 s, leave the device with four bytes: input, and room. */
static void *write_later(void *arg)
{
    usleep(200000);
    (void)pwrite(*(int *)arg, "ping", 4, 0);
    return NULL;
}

struct waiter {
    int  fd;
    int  condition;
    bool armed;
    bool woken;
};

/* ionotify() with a pulse. */
static void *wait_pulse(void *arg)
{
    struct waiter *w = arg;
    struct sigevent ev;
    struct _pulse p;
    uint64_t timeout = 2000000000;
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    SIGEV_PULSE_INT_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, 7, 42);
    w->armed = MsgRegisterEvent(&ev, w->fd) == 0 &&
               ionotify(w->fd, _NOTIFY_ACTION_POLLARM, w->condition, &ev) == 0;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &timeout, NULL);
    w->woken = w->armed && MsgReceivePulse(chid, &p, sizeof p, NULL) == 0 &&
               p.code == 7 && p.value.sival_int == 42;
    MsgUnregisterEvent(&ev);
    ConnectDetach(coid);
    ChannelDestroy(chid);
    return NULL;
}

/* fd: another descriptor of the device, for writing. */
static void check_notify(const char *path, int fd)
{
    static uint8_t full[STORE_MAX];
    struct pollfd p = { .events = POLLIN };
    pthread_t th, in, out;
    char detail[80];

    /* Full, and read to the end: neither input nor output. */
    bool ok = pwrite(fd, full, sizeof full, 0) == sizeof full &&
              (p.fd = open(path, O_RDWR)) >= 0 &&
              lseek(p.fd, 0, SEEK_END) == STORE_MAX;
    result("prepare for poll", ok, strerror(errno));
    if (!ok)
        return;

    double t = now();
    int rc = poll(&p, 1, 300);
    t = now() - t;
    snprintf(detail, sizeof detail, "returned %d after %.3f s", rc, t);
    result("poll times out after 0.3 s", rc == 0 && t > 0.29 && t < 0.5, detail);

    p.events = POLLOUT;
    pthread_create(&th, NULL, write_later, &fd);
    t = now();
    rc = poll(&p, 1, 2000);
    t = now() - t;
    pthread_join(th, NULL);
    snprintf(detail, sizeof detail, "returned %d, events %#x after %.3f s", rc,
             (unsigned)p.revents, t);
    result("poll wakes when the device has room",
           rc == 1 && p.revents == POLLOUT && t > 0.19 && t < 0.5, detail);
    (void)lseek(p.fd, 0, SEEK_SET);
    p.events = POLLIN;
    rc = poll(&p, 1, 0);
    snprintf(detail, sizeof detail, "returned %d, events %#x", rc, (unsigned)p.revents);
    result("poll finds input", rc == 1 && (p.revents & POLLIN), detail);

    struct waiter a = { .fd = p.fd, .condition = (int)_NOTIFY_COND_INPUT };
    struct waiter b = { .fd = p.fd, .condition = (int)_NOTIFY_COND_OUTPUT };
    (void)pwrite(fd, full, sizeof full, 0);
    (void)lseek(p.fd, 0, SEEK_END);
    pthread_create(&in, NULL, wait_pulse, &a);
    pthread_create(&out, NULL, wait_pulse, &b);
    (void)write_later(&fd);
    pthread_join(in, NULL);
    pthread_join(out, NULL);
    snprintf(detail, sizeof detail, "input armed %d woken %d, output armed %d woken %d",
             a.armed, a.woken, b.armed, b.woken);
    result("ionotify for input and output in two threads", a.woken && b.woken, detail);
    close(p.fd);
}

static int check(const char *path)
{
    static uint8_t a[STORE_MAX], b[STORE_MAX];
    static struct test_block in, want, got;

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "qnot-testrm: %s: %s\n", path, strerror(errno));
        return 1;
    }

    /* The whole store in one message, and a part of it. */
    for (size_t i = 0; i < sizeof a; i++)
        a[i] = (uint8_t)(i * 31 + (i >> 8));
    errno = 0;
    bool ok = write(fd, a, sizeof a) == sizeof a &&
              lseek(fd, 0, SEEK_SET) == 0 &&
              read(fd, b, sizeof b) == sizeof b && memcmp(a, b, sizeof a) == 0;
    result("write and read 65536 bytes", ok, errno ? strerror(errno) : "data differs");

    errno = 0;
    ok = pwrite(fd, "ping", 4, 1000) == 4 && pread(fd, b, 100, 996) == 8 &&
         memcmp(b, a + 996, 4) == 0 && memcmp(b + 4, "ping", 4) == 0;
    result("pwrite and pread", ok, errno ? strerror(errno) : "data differs");

    /* devctl() returns the error instead of setting errno. */
    int rc = 0, info = 0, sum = 0;
    ok = true;
    for (uint32_t n = 0; n < 100 && ok; n++) {
        in.seq = n;
        for (size_t i = 0; i < TEST_BLOCK; i++)
            in.data[i] = (uint8_t)(i * 7 + n + (i >> 8));
        sum = transform(&in, &want);
        got = in;
        info = 0;
        rc = devctl(fd, (int)DCMD_QNOT_TEST, &got, sizeof got, &info);
        ok = rc == EOK && info == sum && memcmp(&got, &want, sizeof got) == 0;
    }
    result("devctl, 8 KiB in both directions, 100 times", ok,
           rc ? strerror(rc) : info != sum ? "status differs" : "data differs");

    uint32_t v = 0;
    rc = devctl(fd, (int)DCMD_UNKNOWN, &v, sizeof v, NULL);
    result("unknown devctl fails with ENOTTY", rc == ENOTTY, strerror(rc));
    check_notify(path, fd);
    close(fd);
    return g_failed;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return serve(DEVICE);
    if (argc == 2 && strcmp(argv[1], "-s") == 0) {
        g_stall = true;
        return serve(STALLED);
    }
    if (argc == 3 && strcmp(argv[1], "-c") == 0)
        return check(argv[2]);
    fprintf(stderr, "usage: qnot-testrm            serve " DEVICE "\n"
                    "       qnot-testrm -s         serve " STALLED ", which never answers a read\n"
                    "       qnot-testrm -c <path>  check such a device\n");
    return 1;
}
