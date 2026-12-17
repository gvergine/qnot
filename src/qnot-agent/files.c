/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Executes requests for files and devices.
 *
 *   CONNECT  replays the client's path operation (open, unlink, mkdir,
 *            readlink, rename, link, symlink) after checking the path against
 *            the list of the configuration. An open returns a handle.
 *   IO     sends the client's raw QNX message to the local file descriptor
 *          with MsgSend() and returns the status and the raw reply.
 *   CLOSE  closes the file descriptor.
 *
 * The process has the rights of the user that the configuration of qnotd gives to
 * the client. Apart from the list, the kernel and the local servers decide.
 *
 * An _IO_NOTIFY message asks the local server for an event. It gets a pulse to
 * a thread of this process, which tells the peer with EVENT.
 */
#include "agent.h"
#include "notify.h"
#include "paths.h"
#include "run.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <sys/dupfd.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#define MAX_HANDLES  AGENT_HANDLES

/* An open file of the peer. qnotd has chosen its number, and with that the slot
 * in g_handles. */
struct handle {
    bool     used;
    bool     closing;               /* a CLOSE waits until refs is 0 */
    unsigned refs;                  /* requests using fd now */
    uint32_t id;
    int      fd;
    bool     readonly;              /* the list of paths does not allow writing */

    /* _IO_NOTIFY. Held from before the local server gets the message until
     * the reply is sent: arms reach it in the order of their numbers, and the
     * peer has the reply before the event. */
    pthread_mutex_t nlock;
    uint32_t        arm_first;      /* g_arm of the slot when this was opened */
    uint16_t        arm_prio;       /* of the client that armed last */

    /* A directory, see dir_message(). */
    char           *dirpath;        /* NULL: not a directory */
    struct child   *child;          /* program of qnot-on, see run.h */
    pthread_mutex_t dlock;          /* protects the rest */
    DIR            *dir;            /* opened by the first read */
    struct dirent  *dnext;          /* read, but did not fit in a reply */
    off_t           dpos;           /* entries returned so far */
};

static struct handle   g_handles[MAX_HANDLES];
static pthread_mutex_t g_hlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_hcond = PTHREAD_COND_INITIALIZER;  /* refs is 0 */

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

/* ------------------------------------------------------------------ */
/* Paths and messages                                                  */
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

/*
 * Looks at a message for a file, with those that are combined with it. Returns 0
 * or an errno value.
 *
 * An open file leads to its server, and the messages below _IO_BASE are for the
 * process manager: with them the peer could start programs. _IO_CONNECT opens
 * another path of the same server.
 *
 * With readonly the configuration does not let the peer change attributes. An
 * _IO_OPENFD could open the file for writing.
 */
static int check_message(const unsigned char *body, size_t len, bool readonly)
{
    for (;;) {
        struct _io_combine c;
        struct _io_acl acl;
        if (len < sizeof c.type)
            return EINVAL;
        memcpy(&c.type, body, sizeof c.type);
        if (c.type <= _IO_CONNECT)
            return ENOSYS;
        if (len < sizeof c)
            return 0;
        memcpy(&c, body, sizeof c);
        switch (c.type) {
        case _IO_CHMOD:
        case _IO_CHOWN:
        case _IO_UTIME:
        case _IO_UTIME64:
        case _IO_SPACE:
        case _IO_OPENFD:
            if (readonly)
                return EACCES;
            break;
        case _IO_ACL:
            if (len < sizeof acl)
                return EINVAL;
            memcpy(&acl, body, sizeof acl);
            if (readonly && acl.subtype != _IO_ACL_GET && acl.subtype != _IO_ACL_CHK)
                return EACCES;
            break;
        default:
            break;
        }
        size_t step = c.combine_len & ~_IO_COMBINE_FLAG;
        if (c.type > _IO_MAX || !(c.combine_len & _IO_COMBINE_FLAG))
            return 0;
        if (step < sizeof c || step > len)
            return EINVAL;
        body += step;
        len -= step;
    }
}

/* For the file that a CONNECT opens. dirpath: malloc'd path of a directory, or
 * NULL. Taken over on success. */
static int handle_new(const struct job *j, int fd, bool readonly, char *dirpath)
{
    uint32_t slot = j->h.handle % MAX_HANDLES;
    struct handle *h = &g_handles[slot];
    int rc = EMFILE;

    pthread_mutex_lock(&g_hlock);
    if (j->h.handle && !h->used) {      /* always, see agent_msg.h */
        *h = (struct handle){ .used = true, .fd = fd, .readonly = readonly,
                              .id = j->h.handle, .dirpath = dirpath,
                              .arm_first = g_arm[slot] };
        pthread_mutex_init(&h->nlock, NULL);
        if (dirpath)
            pthread_mutex_init(&h->dlock, NULL);
        rc = 0;
    }
    pthread_mutex_unlock(&g_hlock);
    return rc;
}

/* The handle with this id. Its fd stays open until handle_put(). */
static struct handle *handle_get(uint32_t id)
{
    struct handle *h = &g_handles[id % MAX_HANDLES];
    pthread_mutex_lock(&g_hlock);
    if (h->used && !h->closing && h->id == id)
        h->refs++;
    else
        h = NULL;
    pthread_mutex_unlock(&g_hlock);
    return h;
}

static void handle_put(struct handle *h)
{
    pthread_mutex_lock(&g_hlock);
    if (--h->refs == 0 && h->closing)
        pthread_cond_broadcast(&g_hcond);
    pthread_mutex_unlock(&g_hlock);
}

/*
 * The server may not answer, so never with a lock held. An interrupted close()
 * leaves the file open, and a cancelled request gets signals.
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

/* Closes the file as soon as nobody uses it. When this returns, qnotd can give
 * the number to another file. */
void files_close(uint32_t id)
{
    struct handle *h = handle_get(id);

    if (!h)
        return;
    pthread_mutex_lock(&g_hlock);
    h->closing = true;
    h->refs--;
    while (h->refs > 0)
        pthread_cond_wait(&g_hcond, &g_hlock);
    pthread_mutex_unlock(&g_hlock);

    run_closed(h->child);
    close_file(h->fd, h->dir);
    if (h->dirpath)
        pthread_mutex_destroy(&h->dlock);
    pthread_mutex_destroy(&h->nlock);
    free(h->dirpath);
    pthread_mutex_lock(&g_hlock);
    h->used = false;
    pthread_mutex_unlock(&g_hlock);
}

/* ------------------------------------------------------------------ */
/* Messages to local servers                                           */
/* ------------------------------------------------------------------ */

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
static int32_t send_raw(struct job *j, int fd, bool readonly,
                        const unsigned char *body, size_t len,
                        unsigned char **reply, size_t *rlen)
{
    /* The client's reply buffer size travels in the request's status. */
    size_t rmax = j->h.status > 0 ? (size_t)j->h.status : 0;
    uint16_t type;

    *reply = NULL;
    *rlen = 0;
    int rc = check_message(body, len, readonly);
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

/*
 * Calls that change the attributes of a symbolic link itself: lchown() and those
 * with AT_SYMLINK_NOFOLLOW. They arrive as an open combined with a message, but
 * open() cannot open a link. Returns the status for the reply.
 */
static int32_t link_message(const char *path, const unsigned char *body, size_t len)
{
    uint16_t type;
    struct _io_chown o;
    struct _io_chmod m;
    struct _io_utime t;
    struct _io_utime64 t64;
    int rc;

    memcpy(&type, body, sizeof type);
    if (type == _IO_CHOWN && len >= sizeof o) {
        memcpy(&o, body, sizeof o);
        rc = lchown(path, (uid_t)o.uid, (gid_t)o.gid);
    } else if (type == _IO_CHMOD && len >= sizeof m) {
        memcpy(&m, body, sizeof m);
        rc = fchmodat(AT_FDCWD, path, m.mode & 07777, AT_SYMLINK_NOFOLLOW);
    } else if (type == _IO_UTIME && len >= sizeof t) {
        memcpy(&t, body, sizeof t);
        struct timespec ts[2] = { { .tv_sec = t.times._actime },
                                  { .tv_sec = t.times._modtime } };
        rc = utimensat(AT_FDCWD, path, t.cur_flag ? NULL : ts, AT_SYMLINK_NOFOLLOW);
    } else if (type == _IO_UTIME64 && len >= sizeof t64) {
        memcpy(&t64, body, sizeof t64);
        struct timespec ts[2] = { { (time_t)t64.atime_s, (long)t64.atime_ns },
                                  { (time_t)t64.mtime_s, (long)t64.mtime_ns } };
        rc = utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
    } else {
        return -ELOOP;
    }
    return rc ? -errno : 0;
}

/* Returns the status for the reply. body: combined message, if len > 0. path can
 * change. */
static int32_t c_open(struct job *j, const struct qnot_connect *c,
                      char *path, const unsigned char *body, size_t len,
                      uint32_t *handle, unsigned char **reply, size_t *rlen)
{
    /* The low bits of ioflag hold O_ACCMODE + 1: read 1, write 2, execute 4.
     * 0 means no access, as for stat(); open() knows that, too. */
    unsigned access_bits = c->ioflag & _IO_FLAG_MASK;
    int oflag = (int)(c->ioflag & (O_NONBLOCK | O_APPEND | O_DSYNC | O_RSYNC |
                                   O_SYNC | O_CREAT | O_TRUNC | O_EXCL |
                                   O_NOFOLLOW | O_DIRECTORY | O_LARGEFILE |
                                   O_PERMCHECK));
    bool once = c->flags & QNOT_CF_ONCE, readonly;
    bool nofollow = S_ISLNK((mode_t)c->mode) || (oflag & O_NOFOLLOW) ||
                    ((oflag & O_CREAT) && (oflag & O_EXCL));
    struct stat st = { 0 };

    int rc = paths_check(path, !nofollow, (access_bits & _IO_FLAG_WR) ||
                         (oflag & (O_CREAT | O_TRUNC)), &readonly);
    if (rc == 0 && len > 0)
        rc = check_message(body, len, readonly);
    if (rc)
        return -rc;

    if (is_stat(c, body, len)) {
        if ((nofollow ? lstat(path, &st) : stat(path, &st)) != 0)
            return -errno;
        if ((*reply = malloc(sizeof st)) == NULL)
            return -ENOMEM;
        memcpy(*reply, &st, sizeof st);
        *rlen = sizeof st;
        /* The status tells the client library which fields are valid. */
        return _STAT_FORM_PREFERRED;
    }
    if (nofollow && once && !(oflag & (O_CREAT | O_TRUNC))) {
        if (lstat(path, &st) != 0)
            return -errno;
        if (S_ISLNK(st.st_mode))
            return len > 0 ? link_message(path, body, len) : 0;
    }
    /* access(), and the client library resolving a path: opening could have an
     * effect on a device. */
    if (once && len == 0 && !(oflag & (O_CREAT | O_TRUNC))) {
        int want = (access_bits & _IO_FLAG_RD ? R_OK : 0) |
                   (access_bits & _IO_FLAG_WR ? W_OK : 0) |
                   (access_bits & _IO_FLAG_EX ? X_OK : 0);
        return access(path, want ? want : F_OK) != 0 ? -errno : 0;
    }

    oflag |= (int)((access_bits - 1) & O_ACCMODE);
    if (access_bits == 0) {
        oflag |= O_NONBLOCK;            /* do not wait for a FIFO's writer */
        oflag &= ~O_DIRECTORY;          /* would fail with EISDIR */
    }
    if (S_ISLNK((mode_t)c->mode))
        oflag |= O_NOFOLLOW;
    if (job_cancelled(j))
        return -EINTR;
    int fd = open(path, oflag | O_NOCTTY | O_CLOEXEC, (mode_t)(c->mode & 07777));
    if (fd < 0)
        return -errno;

    int32_t status = 0;
    if (len > 0)
        status = send_raw(j, fd, readonly, body, len, reply, rlen);
    if (status < 0 || once) {
        close_file(fd, NULL);
        return status;
    }
    bool isdir = fstat(fd, &st) == 0 && S_ISDIR(st.st_mode);
    char *dirpath = isdir ? strdup(path) : NULL;
    rc = isdir && !dirpath ? ENOMEM : handle_new(j, fd, readonly, dirpath);
    if (rc) {
        free(dirpath);
        close_file(fd, NULL);
        return -rc;
    }
    if (job_cancelled(j)) {             /* nobody will use the handle */
        files_close(j->h.handle);
        return -EINTR;
    }
    *handle = j->h.handle;
    return status;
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
    int rc = handle_new(j, fd, false, NULL);
    if (rc) {
        close_file(fd, NULL);
        return -rc;
    }
    if (job_cancelled(j)) {             /* as in c_open() */
        files_close(j->h.handle);
        return -EINTR;
    }
    *handle = j->h.handle;
    return 0;
}

static int c_mknod(const struct qnot_connect *c, const char *path)
{
    mode_t mode = (mode_t)c->mode;
    int rc;

    if (S_ISDIR(mode))
        rc = mkdir(path, mode & 07777);
    else if (S_ISFIFO(mode))
        rc = mkfifo(path, mode & 07777);
    else
        rc = mknod(path, mode, 0);
    return rc ? errno : 0;
}

/* Checks the paths of all requests but OPEN. path2 is only for two names. */
static int check_names(unsigned op, char *path, char *path2)
{
    bool readonly;
    int rc;

    if (op == QNOT_C_LINK) {            /* link() follows a link */
        char target[PATH_MAX];
        strcpy(target, path);
        if ((rc = paths_check(target, true, true, &readonly)) != 0)
            return rc;
    }
    rc = paths_check(path, false, op != QNOT_C_READLINK, &readonly);
    if (rc == 0 && (op == QNOT_C_RENAME || op == QNOT_C_LINK))
        rc = paths_check(path2, false, true, &readonly);
    return rc;
}

void files_connect(struct job *j, const unsigned char *body, size_t len)
{
    struct qnot_connect c;
    char path[PATH_MAX], path2[PATH_MAX];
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
        job_reply(j, 0, -EINVAL, NULL, 0);
        return;
    }
    const unsigned char *msg = (const unsigned char *)nul + 1;
    size_t mlen = (size_t)(end - nul) - 1;
    memcpy(&c, body, sizeof c);
    bool dup = c.op == QNOT_C_OPEN &&
               strncmp(rel, QNOT_FD_PATH, sizeof QNOT_FD_PATH - 1) == 0;

    rc = dup != g_only_fds ? EACCES : make_path(rel, path, sizeof path);
    if (rc == 0 && (c.op == QNOT_C_RENAME || c.op == QNOT_C_LINK))
        rc = make_path(rel2, path2, sizeof path2);
    if (rc == 0 && c.op != QNOT_C_OPEN)
        rc = check_names(c.op, path, path2);

    if (rc == 0) {
        switch (c.op) {
        case QNOT_C_OPEN:
            if (dup)
                status = c_open_dup(j, &c, rel + sizeof QNOT_FD_PATH - 1, &handle);
            else
                status = c_open(j, &c, path, msg, mlen, &handle, &reply, &dlen);
            if (status < 0)
                rc = -status;
            break;
        case QNOT_C_UNLINK:
            if ((S_ISDIR((mode_t)c.mode) ? rmdir(path) : unlink(path)) != 0)
                rc = errno;
            break;
        case QNOT_C_MKNOD:
            rc = c_mknod(&c, path);
            break;
        case QNOT_C_READLINK: {
            ssize_t n = 0;
            if ((reply = malloc(PATH_MAX)) == NULL)
                rc = ENOMEM;
            else if ((n = readlink(path, (char *)reply, PATH_MAX)) < 0)
                rc = errno;
            else
                dlen = (size_t)n;
            break;
        }
        case QNOT_C_RENAME:
            if (rename(path, path2) != 0)
                rc = errno;
            break;
        case QNOT_C_LINK:
            if (link(path, path2) != 0)
                rc = errno;
            break;
        case QNOT_C_SYMLINK:
            /* path2 is the link's text, not a path on this node. */
            if (symlink(rel2, path) != 0)
                rc = errno;
            break;
        default:
            rc = ENOSYS;
        }
    }
    agent_log(2, "%s /%s -> %s", op_name(c.op), rel, rc ? strerror(rc) : "ok");
    job_reply(j, handle, rc ? -rc : status, reply, rc ? 0 : dlen);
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

/* select(), poll() and ionotify(). Sends the reply at once, see nlock. */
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
        job_send(j, 0, 0, &out, rlen);
        return;
    }
    if ((msg = malloc(len)) == NULL) {
        job_send(j, 0, -ENOMEM, NULL, 0);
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
        h->arm_prio = j->h.prio;
        m.event = g_event;
        m.event.sigev_value.sival_int =
            (int)(slot << ARM_BITS | (arm & ARM_MASK));
        memcpy(msg, &m, sizeof m);
    }
    status = send_raw(j, h->fd, h->readonly, msg, len, &reply, &rlen);
    agent_log(3, "notify %u action %d flags %#x arm %u -> %d",
              (unsigned)j->h.handle, (int)m.action, (unsigned)m.flags,
              (unsigned)arm, (int)status);
    job_send(j, arm, status, reply, status < 0 ? 0 : rlen);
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
            .type = QNOT_EVENT, .prio = h->arm_prio, .req_id = arm,
            .handle = h->id, .status = (int32_t)met,
        };
        /* Not from before the slot was used again. */
        if ((int32_t)(arm - h->arm_first) > 0) {
            agent_log(3, "event %u arm %u value %#x code %d",
                      (unsigned)h->id, (unsigned)arm, (unsigned)v, p.code);
            agent_post(&ev, NULL, 0);
        }
        pthread_mutex_unlock(&h->nlock);
        handle_put(h);
    }
    return NULL;
}

int files_start(void)
{
    pthread_t th;

    /* The thread keeps its priority, whatever that of the local server is. */
    g_notify_chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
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

void files_io(struct job *j, const unsigned char *body, size_t len)
{
    unsigned char *reply = NULL;
    size_t rlen = 0;
    int32_t status = -EBADF;
    uint16_t type = 0;
    struct handle *h = handle_get(j->h.handle);

    if (len >= sizeof type)
        memcpy(&type, body, sizeof type);
    if (h && (type == _IO_NOTIFY || type == _IO_NOTIFY64) &&
        len >= sizeof(struct _io_notify)) {
        do_notify(j, h, body, len);
        handle_put(h);
        return;
    }
    struct run_request q = { .h = &j->h, .body = body, .len = len };
    if (h && h->dirpath && run_message(&q, &h->child, &status, &reply, &rlen,
                                       &j->later)) {
        handle_put(h);
        if (j->later)
            return;
    } else if (h) {
        if (!dir_message(j, h, body, len, &status, &reply, &rlen))
            status = send_raw(j, h->fd, h->readonly, body, len, &reply, &rlen);
        handle_put(h);
    }
    agent_log(3, "message %#x on %u -> %d", (unsigned)type,
              (unsigned)j->h.handle, (int)status);
    job_reply(j, j->h.handle, status, reply, status < 0 ? 0 : rlen);
}
