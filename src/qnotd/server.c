/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Server side of qnotd.
 *
 * Requests from peers are executed by worker threads. A request occupies its
 * thread until the local server answers it, which can take long (a read from
 * a serial port, say), so a thread is started whenever none is idle, up to
 * MAX_WORKERS. One peer occupies at most PEER_WORKERS of them, so that its
 * requests to a server that does not answer leave room for the others. Beyond
 * that requests wait, up to a limit per peer.
 *
 *   CONNECT  replays the client's path operation (open, unlink, mkdir,
 *            readlink, rename, link, symlink) after checking the client's
 *            uid and gid against owner and mode. An open returns a handle.
 *   IO     sends the client's raw QNX message to the local file descriptor
 *          with MsgSend() and returns the status and the raw reply.
 *   CLOSE  closes the file descriptor.
 *   CANCEL interrupts a request: its thread gets a signal, which makes
 *          MsgSend() or open() return EINTR.
 *
 * Requests arrive on threads of the transport, which must not send. What is
 * answered without a worker goes through the answer thread.
 *
 * An _IO_NOTIFY message asks the local server for an event. It gets a pulse to
 * a thread of qnotd, which tells the peer with EVENT.
 *
 * Handles belong to the peer that opened them; they are closed when that
 * peer is lost.
 */
#include "server.h"
#include "notify.h"
#include "proto.h"
#include "run.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <sys/dupfd.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#define MAX_WORKERS  256
#define PEER_WORKERS 64
#define PEER_CLOSERS 16              /* more of them, for CLOSE */
#define MAX_IDLE     4              /* idle threads beyond this exit */
#define MAX_HANDLES  1024           /* a power of two */
#define CANCEL_SIG   SIGUSR1
#define CANCEL_MS    100            /* until the signal is repeated */
#define STOP_MS      1000           /* for running requests to end at exit */

/* What one peer can have waiting. Beyond it a request fails with EAGAIN. */
#define MAX_PEERS    64
#define PEER_JOBS    256
#define PEER_BYTES   (16u << 20)
#define PEER_ANSWERS 4096           /* beyond it the session ends */

/*
 * An open file of a peer. The number the peer uses (id) combines the slot
 * with a counter, so that a number from before a CLOSE, a lost peer or a
 * restart of qnotd does not match what was opened later.
 */
struct handle {
    bool     used;
    bool     closing;               /* close when refs drops to 0 */
    struct job *close;              /* for the CLOSE; NULL: it is asked for */
    unsigned refs;                  /* requests using fd now */
    uint32_t id;
    int      fd;
    uid_t    uid;                   /* who opened it */
    gid_t    gid;
    char     peer[QNOT_NAME_MAX + 1];

    /* _IO_NOTIFY. Held from before the local server gets the message until
     * the reply is sent: arms reach it in the order of their numbers, and the
     * peer has the reply before the event. */
    pthread_mutex_t nlock;
    uint32_t        arm_first;      /* g_arm of the slot when this was opened */

    /* A directory, see dir_message(). */
    char           *dirpath;        /* NULL: not a directory */
    struct child   *child;          /* program of qnot-on, see run.h */
    pthread_mutex_t dlock;          /* protects the rest */
    DIR            *dir;            /* opened by the first read */
    struct dirent  *dnext;          /* read, but did not fit in a reply */
    off_t           dpos;           /* entries returned so far */
};

struct job {
    TAILQ_ENTRY(job) link;          /* g_queue or g_running */
    char            peer[QNOT_NAME_MAX + 1];
    struct qnot_hdr h;
    size_t          len;            /* of the whole message */
    unsigned char  *buf;
    unsigned       *slot;           /* while running: what counts it, or NULL */
    bool            cancelled;
    bool            replying;       /* too late to interrupt it */
    bool            later;          /* run.c sends the reply */
    pthread_t       thread;         /* valid while running */
};

TAILQ_HEAD(joblist, job);

/* An answer without data, from the answer thread. */
struct answer {
    TAILQ_ENTRY(answer) link;
    char            peer[QNOT_NAME_MAX + 1];
    struct qnot_hdr h;
};

/* What a peer has waiting and running. Not used if all counters are 0. */
struct load {
    char     peer[QNOT_NAME_MAX + 1];
    unsigned closing;               /* CLOSE, running */
    unsigned running;               /* the others, as the next two */
    unsigned jobs;                  /* in g_queue */
    size_t   bytes;                 /* of these */
    unsigned answers;
};

static void (*g_log)(int level, const char *fmt, ...);

static const struct qnot_transport *g_t;
static void                        *g_tctx;
static pthread_mutex_t              g_tlock = PTHREAD_MUTEX_INITIALIZER;
static unsigned                     g_senders;      /* threads in g_t->send() */
static pthread_cond_t               g_tcond = PTHREAD_COND_INITIALIZER;

static struct handle   g_handles[MAX_HANDLES];
static pthread_mutex_t g_hlock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t        g_hcount;        /* upper part of the next handle id */

/*
 * The number of the last arm per slot of g_handles; not reset when a slot is
 * used again. The value of the pulse holds the slot and the lower bits of the
 * number, and leaves the upper 4 bits to the server, for the conditions.
 */
#define ARM_BITS  18
#define ARM_MASK  ((1u << ARM_BITS) - 1)
_Static_assert(MAX_HANDLES <= 1 << (28 - ARM_BITS), "slot and arm need 28 bits");
static uint32_t        g_arm[MAX_HANDLES];
static struct sigevent g_event;         /* registered; a pulse to notifier() */
static int             g_notify_chid;

/* Waiting requests, oldest first, and running ones. A request is on a list
 * until its reply is sent. */
static struct joblist  g_queue = TAILQ_HEAD_INITIALIZER(g_queue);
static struct joblist  g_running = TAILQ_HEAD_INITIALIZER(g_running);
static TAILQ_HEAD(, answer) g_answers = TAILQ_HEAD_INITIALIZER(g_answers);
static struct load     g_load[MAX_PEERS];
static unsigned        g_waiting;       /* length of g_queue */
static unsigned        g_workers, g_idle;
static bool            g_stopping;
static pthread_mutex_t g_jlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_jcond = PTHREAD_COND_INITIALIZER;  /* a request waits */
static pthread_cond_t  g_acond = PTHREAD_COND_INITIALIZER;  /* an answer waits */
static pthread_cond_t  g_ccond;         /* a request is to be interrupted */
static pthread_cond_t  g_dcond;         /* a request is done */

/* ------------------------------------------------------------------ */
/* Replies                                                             */
/* ------------------------------------------------------------------ */

/* The parts go to the transport as they are: a reply needs no memory, which
 * could be missing just when an error is to be reported. */
static void send_msg(const char *peer, const struct qnot_hdr *h,
                     const void *data, size_t len)
{
    struct iovec iov[2] = {
        { .iov_base = (void *)h, .iov_len = sizeof *h },
        { .iov_base = (void *)data, .iov_len = len },
    };

    pthread_mutex_lock(&g_tlock);
    const struct qnot_transport *t = g_t;
    void *ctx = g_tctx;
    if (t)
        g_senders++;
    pthread_mutex_unlock(&g_tlock);
    if (!t)
        return;

    /* If this fails the peer was lost, and its client has been told so. */
    int rc = t->send(ctx, peer, iov, len ? 2 : 1);
    if (rc)
        g_log(1, "send to %s: %s", peer, strerror(rc));

    pthread_mutex_lock(&g_tlock);
    if (--g_senders == 0)
        pthread_cond_broadcast(&g_tcond);
    pthread_mutex_unlock(&g_tlock);
}

/* From here on the job is not interrupted any more: a signal could break the
 * connection that the reply is sent on. */
static void send_reply(struct job *j, uint32_t handle, int32_t status,
                       const void *data, size_t len)
{
    struct qnot_hdr h = {
        .type = (uint16_t)(j->h.type | QNOT_REPLY),
        .req_id = j->h.req_id,
        .handle = handle,
        .status = status,
    };
    pthread_mutex_lock(&g_jlock);
    j->replying = true;
    pthread_mutex_unlock(&g_jlock);
    send_msg(j->peer, &h, data, len);
}

/* ------------------------------------------------------------------ */
/* Paths and permissions                                               */
/* ------------------------------------------------------------------ */

/* Nested /net paths are refused, and so is any ".." component, which
 * could otherwise lead back into /net. */
static int check_path(const char *path)
{
    const char *p = path;
    if ((strncmp(p, "net", 3) == 0 && (p[3] == '/' || p[3] == '\0')))
        return ENOTSUP;
    while (*p) {
        const char *end = strchr(p, '/');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == 2 && p[0] == '.' && p[1] == '.')
            return EACCES;
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}

/* Checks a path from a request and makes it absolute on this node. */
static int make_path(const char *rel, char *out, size_t size)
{
    int rc = check_path(rel);
    if (rc)
        return rc;
    if (snprintf(out, size, "/%s", rel) >= (int)size)
        return ENAMETOOLONG;
    return 0;
}

/* Permission bits that apply to uid/gid for a file with this owner and mode.
 * Only the owner, group and other bits are used: no supplementary groups,
 * ACLs or secpol. */
static unsigned perm_bits(const struct stat *st, uid_t uid, gid_t gid)
{
    if (uid == st->st_uid)
        return (st->st_mode >> 6) & 7u;
    if (gid == st->st_gid)
        return (st->st_mode >> 3) & 7u;
    return st->st_mode & 7u;
}

/* Search permission on every directory above the last component. */
static int check_search(const char *path, uid_t uid, gid_t gid)
{
    char dir[PATH_MAX];
    struct stat st;

    if (uid == 0)
        return 0;
    for (const char *p = strchr(path, '/'); p && p[1]; p = strchr(p + 1, '/')) {
        size_t len = p == path ? 1 : (size_t)(p - path);
        memcpy(dir, path, len);
        dir[len] = '\0';
        if (stat(dir, &st) != 0)
            return errno;
        if (!S_ISDIR(st.st_mode))
            return ENOTDIR;
        if (!(perm_bits(&st, uid, gid) & 1u))
            return EACCES;
    }
    return 0;
}

/* Creating or removing a name: write and search permission on the directory
 * that holds it. In a sticky directory (S_ISVTX, like /tmp) a name can only be
 * removed by the owner of the file or of the directory. */
static int check_dir_write(const char *path, uid_t uid, gid_t gid, bool removing)
{
    struct stat st;
    char dir[PATH_MAX];

    if (uid == 0)
        return 0;
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == dir)
        slash[1] = '\0';
    else if (slash)
        *slash = '\0';
    if (stat(dir, &st) != 0)
        return errno;
    if ((perm_bits(&st, uid, gid) & 3u) != 3u)
        return EACCES;
    if (removing && (st.st_mode & S_ISVTX) && st.st_uid != uid &&
        lstat(path, &st) == 0 && st.st_uid != uid)
        return EPERM;
    return check_search(path, uid, gid);
}

/* want: rwx bits. nofollow: path may be a symbolic link. Sets *exists and
 * *isdir. */
static int check_open(const char *path, unsigned want, int oflag, bool nofollow,
                      uid_t uid, gid_t gid, bool *exists, bool *isdir)
{
    struct stat st;
    int rc = check_search(path, uid, gid);

    if (rc)
        return rc;
    *exists = (nofollow ? lstat(path, &st) : stat(path, &st)) == 0;
    if (!*exists && (errno != ENOENT || !(oflag & O_CREAT)))
        return errno;
    *isdir = *exists && S_ISDIR(st.st_mode);
    if (uid == 0)                   /* executing needs an x bit even as root */
        return (want & 1) && *exists && !S_ISDIR(st.st_mode) &&
               !(st.st_mode & 0111) ? EACCES : 0;
    if (!*exists)
        return check_dir_write(path, uid, gid, false);
    if (oflag & O_TRUNC)
        want |= 2;
    return (perm_bits(&st, uid, gid) & want) == want ? 0 : EACCES;
}

int server_check_program(const char *path, uid_t uid, gid_t gid)
{
    bool exists, isdir = false;
    int rc = check_open(path, 1, 0, false, uid, gid, &exists, &isdir);
    return rc ? rc : isdir ? EACCES : 0;
}

int server_check_dir(const char *path, uid_t uid, gid_t gid)
{
    bool exists, isdir = false;
    int rc = check_open(path, 1, 0, false, uid, gid, &exists, &isdir);
    return rc ? rc : isdir ? 0 : ENOTDIR;
}

/*
 * The local server sees qnotd's credentials, not the client's, so what it
 * would check per message is checked here: changing mode, owner or times
 * needs the file's owner or root.
 */
static int check_message(int fd, const unsigned char *body, size_t len,
                         uid_t uid, gid_t gid)
{
    struct stat st;

    if (uid == 0)
        return 0;
    for (;;) {
        struct _io_combine c;
        if (len < sizeof c)
            return 0;
        memcpy(&c, body, sizeof c);
        switch (c.type) {
        case _IO_CHMOD:
        case _IO_CHOWN:
        case _IO_UTIME:
        case _IO_UTIME64:
        case _IO_ACL:
            if (fstat(fd, &st) != 0)
                return errno;
            if (c.type == _IO_UTIME) {  /* to the current time */
                struct _io_utime t;
                if (len < sizeof t)
                    return EINVAL;
                memcpy(&t, body, sizeof t);
                if (t.cur_flag && uid != st.st_uid) {
                    if (!(perm_bits(&st, uid, gid) & 2u))
                        return EACCES;
                    break;
                }
            }
            if (uid != st.st_uid)
                return EPERM;
            if (c.type == _IO_CHOWN) {  /* to itself and its group only */
                struct _io_chown o;
                if (len < sizeof o)
                    return EINVAL;
                memcpy(&o, body, sizeof o);
                if ((uid_t)o.uid != uid || (gid_t)o.gid != gid)
                    return EPERM;
            }
            break;
        default:
            break;
        }
        size_t step = c.combine_len & ~_IO_COMBINE_FLAG;
        if (!(c.combine_len & _IO_COMBINE_FLAG) || step < sizeof c || step > len)
            return 0;
        body += step;
        len -= step;
    }
}

/* qnotd runs as root: hand what it creates to the client's uid and gid. */
static void give_to(const char *path, int fd, uid_t uid, gid_t gid)
{
    if (uid == 0)
        return;
    if (fd >= 0)
        (void)fchown(fd, uid, gid);
    else
        (void)lchown(path, uid, gid);
}

/* dirpath: malloc'd path of a directory, or NULL. Taken over on success. */
static int handle_new(const char *peer, int fd, uid_t uid, gid_t gid,
                      char *dirpath, uint32_t *out)
{
    /* Now, so that a lack of memory never keeps a file open. */
    struct job *j = calloc(1, sizeof *j);
    if (!j)
        return ENOMEM;
    j->h.type = QNOT_CLOSE;
    snprintf(j->peer, sizeof j->peer, "%s", peer);

    pthread_mutex_lock(&g_hlock);
    for (uint32_t i = 0; i < MAX_HANDLES; i++) {
        struct handle *h = &g_handles[i];
        if (h->used)
            continue;
        if (++g_hcount >= UINT32_MAX / MAX_HANDLES)
            g_hcount = 1;                                 /* id 0 is never used */
        *h = (struct handle){ .used = true, .fd = fd, .uid = uid, .gid = gid,
                              .id = g_hcount * MAX_HANDLES + i,
                              .dirpath = dirpath, .arm_first = g_arm[i],
                              .close = j };
        j->h.handle = h->id;
        pthread_mutex_init(&h->nlock, NULL);
        if (dirpath)
            pthread_mutex_init(&h->dlock, NULL);
        snprintf(h->peer, sizeof h->peer, "%s", peer);
        *out = h->id;
        pthread_mutex_unlock(&g_hlock);
        return 0;
    }
    pthread_mutex_unlock(&g_hlock);
    free(j);
    return EMFILE;
}

/* The handle with this id, if it belongs to this peer. Its fd stays open
 * until handle_put(). */
static struct handle *handle_get(const char *peer, uint32_t id)
{
    struct handle *h = &g_handles[id % MAX_HANDLES];
    pthread_mutex_lock(&g_hlock);
    if (h->used && !h->closing && h->id == id && strcmp(h->peer, peer) == 0)
        h->refs++;
    else
        h = NULL;
    pthread_mutex_unlock(&g_hlock);
    return h;
}

/*
 * The server may not answer, so never with a lock held. An interrupted close()
 * leaves the file open, and the last one to use a file can be a cancelled
 * request, whose thread gets signals.
 */
static void close_file(int fd, DIR *dir)
{
    sigset_t set, old;

    sigemptyset(&set);
    sigaddset(&set, CANCEL_SIG);
    pthread_sigmask(SIG_BLOCK, &set, &old);
    if (dir)
        closedir(dir);
    close(fd);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

/* Drop a reference; with closing set, close as soon as nobody uses it. */
static void handle_put(struct handle *h, bool closing)
{
    int fd = -1;
    DIR *dir = NULL;
    struct child *child = NULL;

    pthread_mutex_lock(&g_hlock);
    h->refs--;
    h->closing |= closing;
    if (h->closing && h->refs == 0) {
        fd = h->fd;
        dir = h->dir;
        child = h->child;
        if (h->dirpath)
            pthread_mutex_destroy(&h->dlock);
        pthread_mutex_destroy(&h->nlock);
        free(h->dirpath);
        free(h->close);
        h->used = false;
    }
    pthread_mutex_unlock(&g_hlock);
    run_closed(child);
    if (fd >= 0)
        close_file(fd, dir);
}

/* ------------------------------------------------------------------ */
/* Messages to local servers                                           */
/* ------------------------------------------------------------------ */

static void on_cancel(int sig)
{
    (void)sig;                      /* only there to end a blocking call */
}

static bool job_cancelled(struct job *j)
{
    pthread_mutex_lock(&g_jlock);
    bool c = j->cancelled;
    pthread_mutex_unlock(&g_jlock);
    return c;
}

/*
 * What is past the end of a reply must not reach the client: its buffer keeps
 * the old content there. The reply to a devctl() has the length of its data,
 * but a server may have set that wrong. So only zeros, which is what the
 * buffer held before, are cut off.
 */
static size_t devctl_reply_len(const unsigned char *reply, size_t len)
{
    struct _io_devctl_reply r;

    if (len < sizeof r)
        return len;
    memcpy(&r, reply, sizeof r);
    if (r.nbytes == 0 || r.nbytes >= len - sizeof r)
        return len;
    size_t end = sizeof r + r.nbytes;
    while (len > end && reply[len - 1] == 0)
        len--;
    return len;
}

/*
 * Send a raw message to a file descriptor. Returns the status or -errno; on
 * success the reply is in *reply (malloc) with its length in *rlen.
 */
static int32_t send_raw(struct job *j, int fd, uid_t uid, gid_t gid,
                        const unsigned char *body, size_t len,
                        unsigned char **reply, size_t *rlen)
{
    /* The client's reply buffer size travels in the request's status. */
    size_t rmax = j->h.status > 0 ? (size_t)j->h.status : 0;
    uint16_t type;

    *reply = NULL;
    *rlen = 0;
    if (len < sizeof type)
        return -EINVAL;
    int rc = check_message(fd, body, len, uid, gid);
    if (rc)
        return -rc;
    if (rmax > QNOT_MSG_MAX - sizeof(struct qnot_hdr))
        rmax = QNOT_MSG_MAX - sizeof(struct qnot_hdr);
    if (rmax && (*reply = calloc(1, rmax)) == NULL)
        return -ENOMEM;
    if (job_cancelled(j))
        return -EINTR;

    long st = MsgSend(fd, body, len, *reply, rmax);
    if (st < 0)
        return -errno;

    /* MsgSend() does not say how many reply bytes are valid. For a read the
     * status is the byte count; for anything else send the whole buffer. */
    memcpy(&type, body, sizeof type);
    *rlen = rmax;
    if ((type == _IO_READ || type == _IO_READ64) && (size_t)st < rmax)
        *rlen = (size_t)st;
    if (type == _IO_DEVCTL)
        *rlen = devctl_reply_len(*reply, rmax);
    return (int32_t)st;
}

/* ------------------------------------------------------------------ */
/* CONNECT                                                             */
/* ------------------------------------------------------------------ */

static const char *op_name(unsigned op)
{
    static const char *const names[] = {
        "?", "open", "unlink", "mknod", "readlink", "rename", "link", "symlink",
    };
    return op < sizeof names / sizeof names[0] ? names[op] : "?";
}

/*
 * stat() and lstat(): an open without access combined with _IO_STAT. Answered
 * with the same call here, because open() needs read permission, may have side
 * effects on a device, and cannot open a symbolic link itself.
 */
static bool is_stat(const struct qnot_connect *c, const unsigned char *body,
                    size_t len)
{
    struct _io_stat m;
    if (!(c->flags & QNOT_CF_ONCE) || (c->ioflag & _IO_FLAG_MASK) ||
        len < sizeof m)
        return false;
    memcpy(&m, body, sizeof m);
    return m.type == _IO_STAT && !(m.combine_len & _IO_COMBINE_FLAG) &&
           (m.format & _STAT_FORM_MASK) == _STAT_FORM_PREFERRED;
}

/* Returns the status for the reply. body: combined message, if len > 0. */
static int32_t c_open(struct job *j, const struct qnot_connect *c,
                      const char *path, const unsigned char *body, size_t len,
                      uint32_t *handle, unsigned char **reply, size_t *rlen)
{
    /* The low bits of ioflag hold O_ACCMODE + 1: read 1, write 2, execute 4.
     * 0 means no access, as for stat(). */
    unsigned access = c->ioflag & _IO_FLAG_MASK, want = 0;
    int oflag = (int)(c->ioflag & (O_NONBLOCK | O_APPEND | O_DSYNC | O_RSYNC |
                                   O_SYNC | O_CREAT | O_TRUNC | O_EXCL |
                                   O_NOFOLLOW | O_DIRECTORY | O_LARGEFILE |
                                   O_PERMCHECK));
    uid_t uid = (uid_t)c->uid;
    gid_t gid = (gid_t)c->gid;
    bool exists, isdir;

    if (access & _IO_FLAG_RD)
        want |= 4;
    if (access & _IO_FLAG_WR)
        want |= 2;
    if (access & _IO_FLAG_EX)
        want |= 1;

    if (is_stat(c, body, len)) {
        struct stat st = { 0 };
        int rc = check_search(path, uid, gid);
        if (rc)
            return -rc;
        if ((S_ISLNK((mode_t)c->mode) ? lstat(path, &st) : stat(path, &st)) != 0)
            return -errno;
        if ((*reply = malloc(sizeof st)) == NULL)
            return -ENOMEM;
        memcpy(*reply, &st, sizeof st);
        *rlen = sizeof st;
        /* The status tells the client library which fields are valid. */
        return _STAT_FORM_PREFERRED;
    }

    if (access & _IO_FLAG_WR)
        oflag |= access & _IO_FLAG_RD ? O_RDWR : O_WRONLY;
    if (access == 0)
        oflag |= O_NONBLOCK;            /* do not wait for a FIFO's writer */
    int rc = check_open(path, want, oflag, S_ISLNK((mode_t)c->mode), uid, gid,
                        &exists, &isdir);
    if (rc)
        return -rc;
    /* access(), and the client library resolving a path: only the check. */
    if ((c->flags & QNOT_CF_ONCE) && len == 0 && exists)
        return 0;
    if (job_cancelled(j))
        return -EINTR;
    int fd = open(path, oflag | O_NOCTTY | O_CLOEXEC, (mode_t)(c->mode & 07777));
    if (fd < 0)
        return -errno;
    if (!exists)
        give_to(path, fd, uid, gid);

    int32_t st = 0;
    if (len > 0)
        st = send_raw(j, fd, uid, gid, body, len, reply, rlen);
    if (st < 0 || (c->flags & QNOT_CF_ONCE)) {
        close_file(fd, NULL);
        return st;
    }
    char *dirpath = isdir ? strdup(path) : NULL;
    rc = isdir && !dirpath ? ENOMEM
                           : handle_new(j->peer, fd, uid, gid, dirpath, handle);
    if (rc) {
        free(dirpath);
        close_file(fd, NULL);
        return -rc;
    }
    /* Cancelled meanwhile: nobody will use the handle. If the peer was lost,
     * this also closes a handle that server_peer_down() did not see. */
    if (job_cancelled(j)) {
        struct handle *h = handle_get(j->peer, *handle);
        if (h)
            handle_put(h, true);
        *handle = 0;
        return -EINTR;
    }
    return st;
}

/* An open file of a qnot-on on this node, for the program that it runs on the peer.
 * name: what follows QNOT_FD_PATH. */
static int32_t c_open_dup(struct job *j, const struct qnot_connect *c,
                          const char *name, uint32_t *handle)
{
    unsigned long long dup;

    if (sscanf(name, "%llx", &dup) != 1)
        return -ENOENT;
    /* The client library resolves the path first. The handle is valid once. */
    if (c->flags & QNOT_CF_ONCE)
        return 0;
    int fd = dupfd((dupfd_handle_t)dup, _NTO_COF_CLOEXEC);
    if (fd < 0)
        return -errno;
    int rc = handle_new(j->peer, fd, (uid_t)c->uid, (gid_t)c->gid, NULL,
                        handle);
    if (rc) {
        close_file(fd, NULL);
        return -rc;
    }
    if (job_cancelled(j)) {             /* as in c_open() */
        struct handle *h = handle_get(j->peer, *handle);
        if (h)
            handle_put(h, true);
        *handle = 0;
        return -EINTR;
    }
    return 0;
}

static int c_mknod(const struct qnot_connect *c, const char *path)
{
    mode_t mode = (mode_t)c->mode;
    int rc = check_dir_write(path, (uid_t)c->uid, (gid_t)c->gid, false);
    if (rc)
        return rc;
    if (S_ISDIR(mode))
        rc = mkdir(path, mode & 07777);
    else if (S_ISFIFO(mode))
        rc = mkfifo(path, mode & 07777);
    else
        rc = mknod(path, mode, 0);
    if (rc)
        return errno;
    give_to(path, -1, (uid_t)c->uid, (gid_t)c->gid);
    return 0;
}

static void do_connect(struct job *j, const unsigned char *body, size_t len)
{
    const char *peer = j->peer;
    struct qnot_connect c;
    char path[PATH_MAX], path2[PATH_MAX], ltext[PATH_MAX];
    const void *data = NULL;
    unsigned char *reply = NULL;
    size_t dlen = 0;
    uint32_t handle = 0;
    int32_t status = 0;
    int rc = 0;

    /* Two NUL-terminated strings after the fixed part. */
    const char *end = (const char *)body + len, *nul = NULL;
    const char *rel = (const char *)body + sizeof c, *rel2 = NULL;
    if (len > sizeof c && (nul = memchr(rel, '\0', (size_t)(end - rel))) != NULL) {
        rel2 = nul + 1;
        nul = memchr(rel2, '\0', (size_t)(end - rel2));
    }
    if (!nul) {
        send_reply(j, 0, -EINVAL, NULL, 0);
        return;
    }
    const unsigned char *msg = (const unsigned char *)nul + 1;
    size_t mlen = (size_t)(end - nul) - 1;
    memcpy(&c, body, sizeof c);
    uid_t uid = (uid_t)c.uid;
    gid_t gid = (gid_t)c.gid;

    path[0] = '\0';
    rc = make_path(rel, path, sizeof path);
    if (rc == 0 && (c.op == QNOT_C_RENAME || c.op == QNOT_C_LINK))
        rc = make_path(rel2, path2, sizeof path2);

    if (rc == 0) {
        switch (c.op) {
        case QNOT_C_OPEN:
            if (strncmp(rel, QNOT_FD_PATH, sizeof QNOT_FD_PATH - 1) == 0)
                status = c_open_dup(j, &c, rel + sizeof QNOT_FD_PATH - 1, &handle);
            else
                status = c_open(j, &c, path, msg, mlen, &handle, &reply, &dlen);
            if (status < 0)
                rc = -status;
            data = reply;
            break;
        case QNOT_C_UNLINK:
            if ((rc = check_dir_write(path, uid, gid, true)) == 0 &&
                (S_ISDIR((mode_t)c.mode) ? rmdir(path) : unlink(path)) != 0)
                rc = errno;
            break;
        case QNOT_C_MKNOD:
            rc = c_mknod(&c, path);
            break;
        case QNOT_C_READLINK: {
            ssize_t n = 0;
            if ((rc = check_search(path, uid, gid)) != 0)
                break;
            if ((n = readlink(path, ltext, sizeof ltext)) < 0)
                rc = errno;
            else {
                data = ltext;
                dlen = (size_t)n;
            }
            break;
        }
        case QNOT_C_RENAME:
            if ((rc = check_dir_write(path, uid, gid, true)) == 0 &&
                (rc = check_dir_write(path2, uid, gid, true)) == 0 &&
                rename(path, path2) != 0)
                rc = errno;
            break;
        case QNOT_C_LINK:
            if ((rc = check_search(path, uid, gid)) == 0 &&
                (rc = check_dir_write(path2, uid, gid, false)) == 0 &&
                link(path, path2) != 0)
                rc = errno;
            break;
        case QNOT_C_SYMLINK:
            /* path2 is the link's text, not a path on this node. */
            if ((rc = check_dir_write(path, uid, gid, false)) == 0) {
                if (symlink(rel2, path) != 0)
                    rc = errno;
                else
                    give_to(path, -1, uid, gid);
            }
            break;
        default:
            rc = ENOSYS;
        }
    }
    g_log(2, "%s: %s /%s -> %s", peer, op_name(c.op), rel,
          rc ? strerror(rc) : "ok");
    send_reply(j, handle, rc ? -rc : status, data, rc ? 0 : dlen);
    free(reply);
}

/* ------------------------------------------------------------------ */
/* IO and CLOSE                                                        */
/* ------------------------------------------------------------------ */

/*
 * Reading a directory. Several servers can have entries in one directory ("/"
 * and /dev are the usual cases); opendir() and readdir() of the C library
 * merge them, but a file descriptor reaches only one server. So the messages
 * that read or rewind a directory are answered here with readdir(). The
 * offset is the number of the entry.
 * Returns false if the message is another one.
 */
static bool dir_message(struct job *j, struct handle *h,
                        const unsigned char *body, size_t len,
                        int32_t *status, unsigned char **reply, size_t *rlen)
{
    size_t rmax = j->h.status > 0 ? (size_t)j->h.status : 0, used = 0;
    uint16_t type;
    io_read_t r;
    struct _io_lseek s;

    if (!h->dirpath || len < sizeof type)
        return false;
    memcpy(&type, body, sizeof type);
    bool read = (type == _IO_READ || type == _IO_READ64) && len >= sizeof r;
    if (!read && (type != _IO_LSEEK || len < sizeof s))
        return false;

    pthread_mutex_lock(&h->dlock);
    if (!h->dir)
        h->dir = opendir(h->dirpath);
    if (!h->dir) {
        *status = -errno;
    } else if (read) {
        memcpy(&r, body, sizeof r);
        if ((r.i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_READDIR) {
            pthread_mutex_unlock(&h->dlock);
            *status = -EISDIR;
            return true;
        }
        if (r.i.nbytes < rmax)          /* nbytes_hi: 0, see client.c */
            rmax = r.i.nbytes;
        *reply = malloc(rmax ? rmax : 1);
        *status = *reply ? 0 : -ENOMEM;
        while (*reply) {
            struct dirent *d = h->dnext ? h->dnext : readdir(h->dir);
            h->dnext = d;
            if (!d)
                break;
            size_t rec = dirent_calc_reclen(strlen(d->d_name) + 1);
            if (used + rec > rmax) {
                if (used == 0)
                    *status = -EINVAL;  /* not even one fits */
                break;
            }
            struct dirent *o = (struct dirent *)(*reply + used);
            memset(o, 0, rec);
            o->d_ino = d->d_ino;
            o->d_offset = h->dpos++;
            o->d_reclen = (int16_t)rec;
            o->d_namelen = (int16_t)strlen(d->d_name);
            memcpy(o->d_name, d->d_name, (size_t)o->d_namelen);
            used += rec;
            h->dnext = NULL;
        }
        if (*status == 0)
            *status = (int32_t)used;
        *rlen = used;
    } else {
        memcpy(&s, body, sizeof s);
        off_t to = (off_t)s.offset;
        if (s.whence == SEEK_CUR)
            to += h->dpos;
        if (s.whence == SEEK_END || to < 0) {
            *status = -EINVAL;
        } else if (rmax >= sizeof(uint64_t) &&
                   (*reply = malloc(sizeof(uint64_t))) == NULL) {
            *status = -ENOMEM;
        } else {
            if (to != h->dpos) {
                rewinddir(h->dir);
                h->dnext = NULL;
                for (h->dpos = 0; h->dpos < to && readdir(h->dir); h->dpos++)
                    ;
            }
            uint64_t pos = (uint64_t)h->dpos;
            *status = 0;
            if (*reply) {
                memcpy(*reply, &pos, sizeof pos);
                *rlen = sizeof pos;
            }
        }
    }
    pthread_mutex_unlock(&h->dlock);
    return true;
}

/* select(), poll() and ionotify(). Sends the reply itself, see nlock. */
static void do_notify(struct job *j, struct handle *h,
                      const unsigned char *body, size_t len)
{
    size_t rmax = j->h.status > 0 ? (size_t)j->h.status : 0, rlen = 0;
    unsigned char *msg = NULL, *reply = NULL;
    struct _io_notify m;
    uint32_t arm = 0;
    int32_t status;

    memcpy(&m, body, sizeof m);
    if (h->dirpath) {                   /* can always be read */
        io_notify_t out;
        out.i = m;
        out.o.zero = 0;
        out.o.flags = notify_flags(notify_wanted(&m), m.flags);
        rlen = sizeof out < rmax ? sizeof out : rmax;
        send_reply(j, 0, 0, &out, rlen);
        return;
    }
    if ((msg = malloc(len)) == NULL) {
        send_reply(j, 0, -ENOMEM, NULL, 0);
        return;
    }
    memcpy(msg, body, len);
    if (notify_has_array(&m, len)) {    /* one entry, for this handle */
        struct pollfd fd;
        memcpy(&fd, msg + sizeof m, sizeof fd);
        fd.fd = h->fd;
        memcpy(msg + sizeof m, &fd, sizeof fd);
    }

    pthread_mutex_lock(&h->nlock);
    if (notify_arms(&m)) {
        uint32_t slot = h->id % MAX_HANDLES;
        arm = ++g_arm[slot];
        m.event = g_event;
        m.event.sigev_value.sival_int =
            (int)(slot << ARM_BITS | (arm & ARM_MASK));
        memcpy(msg, &m, sizeof m);
    }
    status = send_raw(j, h->fd, h->uid, h->gid, msg, len, &reply, &rlen);
    g_log(3, "%s: notify %u action %d flags %#x arm %u -> %d", j->peer,
          (unsigned)j->h.handle, (int)m.action, (unsigned)m.flags,
          (unsigned)arm, (int)status);
    send_reply(j, arm, status, reply, status < 0 ? 0 : rlen);
    pthread_mutex_unlock(&h->nlock);
    free(reply);
    free(msg);
}

/* Receives the pulses of local servers. */
static void *notifier(void *arg)
{
    struct _pulse p;

    (void)arg;
    for (;;) {
        if (MsgReceivePulse(g_notify_chid, &p, sizeof p, NULL) != 0)
            continue;
        uint32_t v = (uint32_t)p.value.sival_int;
        uint32_t slot = (v & _NOTIFY_DATA_MASK) >> ARM_BITS;
        struct handle *h = &g_handles[slot];

        pthread_mutex_lock(&g_hlock);
        bool ok = h->used && !h->closing;
        if (ok)
            h->refs++;
        pthread_mutex_unlock(&g_hlock);
        if (!ok)
            continue;

        pthread_mutex_lock(&h->nlock);
        uint32_t last = g_arm[slot];
        uint32_t arm = last - ((last - v) & ARM_MASK);
        uint32_t met = notify_conditions(v & _NOTIFY_COND_MASK &
                                         ~_NOTIFY_COND_EXTEN);
        if ((v & _NOTIFY_COND_EXTEN) && p.code < 0)
            met |= (uint32_t)-p.code;
        struct qnot_hdr ev = {
            .type = QNOT_EVENT, .req_id = arm, .handle = h->id,
            .status = (int32_t)met,
        };
        /* Not from before the slot was used again. */
        if ((int32_t)(arm - h->arm_first) > 0) {
            g_log(3, "%s: event %u arm %u value %#x code %d", h->peer,
                  (unsigned)h->id, (unsigned)arm, (unsigned)v, p.code);
            send_msg(h->peer, &ev, NULL, 0);
        }
        pthread_mutex_unlock(&h->nlock);
        handle_put(h, false);
    }
    return NULL;
}

static int notifier_start(void)
{
    pthread_t th;

    g_notify_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (g_notify_chid == -1)
        return errno;
    int coid = ConnectAttach(0, 0, g_notify_chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1)
        return errno;
    SIGEV_PULSE_INT_INIT(&g_event, coid, SIGEV_PULSE_PRIO_INHERIT, SI_NOTIFY, 0);
    g_event.sigev_notify |= SIGEV_FLAG_UPDATEABLE | SIGEV_FLAG_CODE_UPDATEABLE;
    if (MsgRegisterEvent(&g_event, _NTO_REGEVENT_ALLOW_ANY_SERVER) == -1)
        return errno;
    int rc = pthread_create(&th, NULL, notifier, NULL);
    if (rc == 0)
        pthread_detach(th);
    return rc;
}

static void do_io(struct job *j, const unsigned char *body, size_t len)
{
    unsigned char *reply = NULL;
    size_t rlen = 0;
    int32_t status = -EBADF;
    uint16_t type = 0;
    struct handle *h = handle_get(j->peer, j->h.handle);

    if (len >= sizeof type)
        memcpy(&type, body, sizeof type);
    if (h && (type == _IO_NOTIFY || type == _IO_NOTIFY64) &&
        len >= sizeof(struct _io_notify)) {
        do_notify(j, h, body, len);
        handle_put(h, false);
        return;
    }
    struct run_request q = { .peer = j->peer, .h = &j->h, .body = body, .len = len };
    if (h) {
        q.uid = h->uid;
        q.gid = h->gid;
    }
    if (h && h->dirpath && run_message(&q, &h->child, &status, &reply, &rlen,
                                       &j->later)) {
        handle_put(h, false);
        if (j->later)
            return;
    } else if (h) {
        if (!dir_message(j, h, body, len, &status, &reply, &rlen))
            status = send_raw(j, h->fd, h->uid, h->gid, body, len, &reply, &rlen);
        handle_put(h, false);
    }
    g_log(3, "%s: message %#x on %u -> %d", j->peer, (unsigned)type,
          (unsigned)j->h.handle, (int)status);
    send_reply(j, j->h.handle, status, reply, status < 0 ? 0 : rlen);
    free(reply);
}

static void do_close(struct job *j)
{
    struct handle *h = handle_get(j->peer, j->h.handle);
    if (h)
        handle_put(h, true);
}

/* ------------------------------------------------------------------ */
/* Queue and workers                                                   */
/* ------------------------------------------------------------------ */

static void execute(struct job *j)
{
    const unsigned char *body = j->buf + sizeof j->h;
    size_t blen = j->len - sizeof j->h;

    switch (j->h.type) {
    case QNOT_CONNECT: do_connect(j, body, blen); break;
    case QNOT_IO:      do_io(j, body, blen);      break;
    case QNOT_CLOSE:   do_close(j);               break;
    default:
        g_log(1, "%s: unknown request type %u", j->peer, (unsigned)j->h.type);
    }
}

static void job_free(struct job *j)
{
    free(j->buf);
    free(j);
}

/* The counters of a peer, or NULL if the table is full. Caller holds g_jlock. */
static struct load *load_of(const char *peer)
{
    struct load *unused = NULL;
    for (int i = 0; i < MAX_PEERS; i++) {
        struct load *l = &g_load[i];
        if (l->jobs == 0 && l->answers == 0 && l->running == 0 &&
            l->closing == 0)
            unused = unused ? unused : l;
        else if (strcmp(l->peer, peer) == 0)
            return l;
    }
    if (unused) {
        *unused = (struct load){ 0 };
        snprintf(unused->peer, sizeof unused->peer, "%s", peer);
    }
    return unused;
}

/* Take a waiting job off the queue. Caller holds g_jlock. */
static void job_dequeue(struct job *j)
{
    TAILQ_REMOVE(&g_queue, j, link);
    g_waiting--;
    if (j->h.type != QNOT_CLOSE) {
        struct load *l = load_of(j->peer);
        l->jobs--;
        l->bytes -= j->len;
    }
}

/* The oldest waiting job whose peer may have one more running. Caller holds
 * g_jlock. */
static struct job *job_next(void)
{
    struct job *j;
    TAILQ_FOREACH(j, &g_queue, link) {
        struct load *l = load_of(j->peer);
        if (!l || (j->h.type == QNOT_CLOSE ? l->closing < PEER_CLOSERS
                                           : l->running < PEER_WORKERS))
            break;
    }
    return j;
}

static bool answer(const char *peer, const struct qnot_hdr *req, int err);

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_jlock);
    for (;;) {
        struct job *j = job_next();
        if (!j) {
            if (g_idle >= MAX_IDLE)
                break;
            g_idle++;
            pthread_cond_wait(&g_jcond, &g_jlock);
            g_idle--;
            continue;
        }
        struct load *l = load_of(j->peer);
        if (l) {
            j->slot = j->h.type == QNOT_CLOSE ? &l->closing : &l->running;
            ++*j->slot;
        }
        job_dequeue(j);
        j->thread = pthread_self();
        TAILQ_INSERT_TAIL(&g_running, j, link);
        pthread_mutex_unlock(&g_jlock);

        execute(j);

        /* After this no CANCEL finds the job or this thread any more. */
        pthread_mutex_lock(&g_jlock);
        TAILQ_REMOVE(&g_running, j, link);
        if (j->later && j->cancelled)   /* since then cancel() answers */
            (void)answer(j->peer, &j->h, EINTR);
        if (j->slot)
            --*j->slot;
        job_free(j);
        if (g_stopping)
            pthread_cond_signal(&g_dcond);
    }
    g_workers--;
    pthread_mutex_unlock(&g_jlock);
    return NULL;
}

static int thread_new(void *(*run)(void *))
{
    pthread_t th;
    int rc = pthread_create(&th, NULL, run, NULL);
    if (rc == 0)
        pthread_detach(th);
    return rc;
}

/* Caller holds g_jlock. */
static int worker_new(void)
{
    int rc = thread_new(worker);
    if (rc == 0)
        g_workers++;
    return rc;
}

/* Interrupt a running job. Caller holds g_jlock. */
static void job_interrupt(struct job *j)
{
    j->cancelled = true;
    pthread_cond_signal(&g_ccond);
}

static void wait_ms(pthread_cond_t *cond, unsigned ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    ts.tv_sec += (time_t)(ms / 1000) + ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    (void)pthread_cond_timedwait(cond, &g_jlock, &ts);
}

/*
 * Signals the threads of cancelled jobs. A signal that arrives just before
 * the thread blocks, after its last check of cancelled, has no effect. So it is
 * repeated until the job has its result.
 */
static void *interrupter(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_jlock);
    for (;;) {
        struct job *j;
        bool again = false;
        TAILQ_FOREACH(j, &g_running, link) {
            if (j->cancelled && !j->replying) {
                pthread_kill(j->thread, CANCEL_SIG);
                again = true;
            }
        }
        if (again)
            wait_ms(&g_ccond, CANCEL_MS);
        else
            pthread_cond_wait(&g_ccond, &g_jlock);
    }
    return NULL;
}

/* Sends the answers. All workers can be busy when a request is refused, and
 * the thread it arrived on must not send. */
static void *answerer(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_jlock);
    for (;;) {
        struct answer *a = TAILQ_FIRST(&g_answers);
        if (!a) {
            pthread_cond_wait(&g_acond, &g_jlock);
            continue;
        }
        TAILQ_REMOVE(&g_answers, a, link);
        load_of(a->peer)->answers--;
        pthread_mutex_unlock(&g_jlock);
        send_msg(a->peer, &a->h, NULL, 0);
        free(a);
        pthread_mutex_lock(&g_jlock);
    }
    return NULL;
}

/* Answer a request with an error. Returns false if that is not possible; the
 * client would wait forever, so the session must end. Caller holds g_jlock. */
static bool answer(const char *peer, const struct qnot_hdr *req, int err)
{
    struct load *l = load_of(peer);
    struct answer *a;

    if (!l || l->answers >= PEER_ANSWERS || (a = malloc(sizeof *a)) == NULL)
        return false;
    a->h = (struct qnot_hdr){
        .type = (uint16_t)(req->type | QNOT_REPLY),
        .req_id = req->req_id,
        .status = -err,
    };
    snprintf(a->peer, sizeof a->peer, "%s", peer);
    l->answers++;
    TAILQ_INSERT_TAIL(&g_answers, a, link);
    pthread_cond_signal(&g_acond);
    return true;
}

static bool cancel(const char *peer, const struct qnot_hdr *h)
{
    struct qnot_hdr req = { .type = QNOT_IO, .req_id = h->req_id };
    struct job *j;
    bool ok = true;

    pthread_mutex_lock(&g_jlock);
    TAILQ_FOREACH(j, &g_running, link)
        if (j->h.req_id == h->req_id && j->h.type != QNOT_CLOSE &&
            strcmp(j->peer, peer) == 0)
            break;
    if (j) {
        job_interrupt(j);               /* its worker answers */
    } else {
        TAILQ_FOREACH(j, &g_queue, link)
            if (j->h.req_id == h->req_id && j->h.type != QNOT_CLOSE &&
                strcmp(j->peer, peer) == 0)
                break;
        if (j) {
            req = j->h;
            job_dequeue(j);
            job_free(j);
        }
        ok = answer(peer, &req, EINTR);
    }
    pthread_mutex_unlock(&g_jlock);
    return ok;
}

/* The job that closes a file. NULL if there is no such file, or if its CLOSE is
 * already waiting or running. */
static struct job *close_job(const char *peer, uint32_t id)
{
    struct handle *h = &g_handles[id % MAX_HANDLES];
    struct job *j = NULL;

    pthread_mutex_lock(&g_hlock);
    if (h->used && !h->closing && h->id == id && strcmp(h->peer, peer) == 0) {
        j = h->close;
        h->close = NULL;
    }
    pthread_mutex_unlock(&g_hlock);
    return j;
}

/* The error for a request that is refused. EAGAIN would tell the client of an
 * _IO_NOTIFY that its event is armed. */
static int refusal(const struct qnot_hdr *h, const void *buf, size_t len)
{
    uint16_t type = 0;
    if (h->type == QNOT_IO && len >= sizeof *h + sizeof type)
        memcpy(&type, (const char *)buf + sizeof *h, sizeof type);
    return type == _IO_NOTIFY || type == _IO_NOTIFY64 ? ENOMEM : EAGAIN;
}

static struct job *job_new(const char *peer, const void *buf, size_t len)
{
    struct job *j = calloc(1, sizeof *j);
    if (!j || (j->buf = malloc(len)) == NULL) {
        free(j);
        return NULL;
    }
    memcpy(j->buf, buf, len);
    memcpy(&j->h, buf, sizeof j->h);
    j->len = len;
    snprintf(j->peer, sizeof j->peer, "%s", peer);
    return j;
}

/* Caller holds g_jlock. */
static void job_queue(struct job *j)
{
    struct load *l = load_of(j->peer);

    TAILQ_INSERT_TAIL(&g_queue, j, link);
    g_waiting++;
    if (j->h.type != QNOT_CLOSE) {
        l->jobs++;
        l->bytes += j->len;
    }
    if (g_waiting > g_idle && g_workers < MAX_WORKERS &&
        (j->h.type == QNOT_CLOSE || l->running < PEER_WORKERS))
        (void)worker_new();             /* failed: an existing one takes it */
    pthread_cond_signal(&g_jcond);
}

bool server_request(const char *peer, const void *buf, size_t len)
{
    struct qnot_hdr h;
    bool ok = true;

    if (len < sizeof h)
        return false;
    memcpy(&h, buf, sizeof h);
    if (h.type == QNOT_CANCEL)
        return cancel(peer, &h);

    /* A CLOSE is never refused. One per open file is enough, which bounds them. */
    struct job *j = h.type == QNOT_CLOSE ? close_job(peer, h.handle)
                                         : job_new(peer, buf, len);
    if (!j && h.type == QNOT_CLOSE)
        return true;

    pthread_mutex_lock(&g_jlock);
    struct load *l = h.type == QNOT_CLOSE ? NULL : load_of(peer);
    int err = !j ? ENOMEM : 0;
    if (!err && h.type != QNOT_CLOSE &&
        (!l || l->jobs >= PEER_JOBS || l->bytes + len > PEER_BYTES))
        err = refusal(&h, buf, len);
    if (g_stopping || err) {
        if (!g_stopping)
            ok = answer(peer, &h, err);
        if (j)
            job_free(j);
    } else {
        job_queue(j);
    }
    pthread_mutex_unlock(&g_jlock);
    return ok;
}

/* Drop the waiting requests and interrupt the running ones, of one peer or
 * (NULL) of all. A CLOSE of a lost peer stays: the file must still be closed,
 * and close() must not be interrupted. Caller holds g_jlock. */
static void jobs_end(const char *peer)
{
    struct job *j, *next;

    for (j = TAILQ_FIRST(&g_queue); j; j = next) {
        next = TAILQ_NEXT(j, link);
        if (!peer || (j->h.type != QNOT_CLOSE && strcmp(j->peer, peer) == 0)) {
            job_dequeue(j);
            job_free(j);
        }
    }
    TAILQ_FOREACH(j, &g_running, link)
        if (!peer || (j->h.type != QNOT_CLOSE && strcmp(j->peer, peer) == 0))
            job_interrupt(j);
}

void server_peer_down(const char *peer)
{
    /* First the requests, so that none of them opens something new. */
    pthread_mutex_lock(&g_jlock);
    jobs_end(peer);
    for (struct answer *a = TAILQ_FIRST(&g_answers), *next; a; a = next) {
        next = TAILQ_NEXT(a, link);
        if (strcmp(a->peer, peer) == 0) {
            TAILQ_REMOVE(&g_answers, a, link);
            load_of(peer)->answers--;
            free(a);
        }
    }
    pthread_mutex_unlock(&g_jlock);

    /* Not here: a server that does not answer its close() would block the
     * thread of the transport, and with it all peers. */
    for (int i = 0; i < MAX_HANDLES; i++) {
        struct handle *h = &g_handles[i];

        pthread_mutex_lock(&g_hlock);
        uint32_t id = h->id;
        pthread_mutex_unlock(&g_hlock);
        struct job *j = close_job(peer, id);
        if (j) {
            pthread_mutex_lock(&g_jlock);
            job_queue(j);
            pthread_mutex_unlock(&g_jlock);
        }
    }
}

void server_stop(void)
{
    struct timespec from, t;

    run_stop();
    clock_gettime(CLOCK_MONOTONIC, &from);
    pthread_mutex_lock(&g_jlock);
    g_stopping = true;
    jobs_end(NULL);
    /* A local server may never answer; what is left then sends nothing,
     * because there is no transport any more. */
    while (!TAILQ_EMPTY(&g_running)) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        long ms = (t.tv_sec - from.tv_sec) * 1000 +
                  (t.tv_nsec - from.tv_nsec) / 1000000;
        if (ms >= STOP_MS)
            break;
        wait_ms(&g_dcond, (unsigned)(STOP_MS - ms));
    }
    pthread_mutex_unlock(&g_jlock);
    server_set_transport(NULL, NULL);
}

void server_set_transport(const struct qnot_transport *t, void *ctx)
{
    pthread_mutex_lock(&g_tlock);
    g_t = t;
    g_tctx = ctx;
    while (!t && g_senders > 0)
        pthread_cond_wait(&g_tcond, &g_tlock);
    pthread_mutex_unlock(&g_tlock);
}

int server_start(void (*log)(int level, const char *fmt, ...))
{
    struct sigaction sa;
    int rc = 0;

    g_log = log;
    umask(0);               /* modes arrive with the client's umask applied */
    g_hcount = (uint32_t)time(NULL) % (UINT32_MAX / MAX_HANDLES / 2);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_cancel;
    if (sigaction(CANCEL_SIG, &sa, NULL) != 0)
        return errno;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_ccond, &attr);
    pthread_cond_init(&g_dcond, &attr);
    pthread_condattr_destroy(&attr);
    if ((rc = run_init(log, send_msg)) != 0 || (rc = notifier_start()) != 0 || (rc = thread_new(interrupter)) != 0 ||
        (rc = thread_new(answerer)) != 0)
        return rc;
    pthread_mutex_lock(&g_jlock);
    for (int i = 0; i < MAX_IDLE && rc == 0; i++)
        rc = worker_new();
    pthread_mutex_unlock(&g_jlock);
    return rc;
}
