/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client side of qnotd.
 *
 * The connect and I/O handlers run on qnotd's dispatch thread. They send a
 * request to the peer, remember the client's rcvid in the list of pending
 * requests and return _RESMGR_NOREPLY, so that a request that takes long does
 * not hold up the others. The client stays blocked until the reply arrives.
 *
 * Replies arrive on a receive thread of the transport, which answers the client
 * directly. The exception is an open that leaves something open: the new OCB
 * must be bound to the client's connection, which is done on the dispatch
 * thread. The receive thread hands it over with a pulse.
 *
 * I/O messages are forwarded as they are, whatever their type, except
 * _IO_NOTIFY.
 *
 * select(), poll() and ionotify() leave an event with the server. It stays
 * here, in the list of armed events of the open file, and is delivered when
 * the peer sends EVENT.
 */
#include "client.h"
#include "link.h"
#include "policy.h"
#include "notify.h"
#include "proto.h"
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sys/dcmd_chr.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* Largest amount of data that follows the label. */
#define DATA_MAX  (QNOT_MSG_MAX - sizeof(struct qnot_hdr))

/* How much of a message is copied from the client. The rest of a longer one is
 * read when it is sent. */
#define HEAD_MAX  8192

/* An event that a client left for when a condition is met. */
struct armed {
    struct armed   *next;
    uint32_t        arm;                /* its number on the peer */
    uint32_t        conditions;         /* _NOTIFY_CONDE_*, not fired yet */
    int32_t         flags;              /* of the message */
    rcvid_t         rcvid;
    int             scoid, coid;        /* the client's connection */
    struct sigevent event;
};

/* An open file on a peer. */
struct rocb {
    iofunc_ocb_t base;                  /* must be first */
    struct rocb *next, **pprev;         /* g_ocbs */
    bool         lost;                  /* the peer was lost since the open */
    bool         node;                  /* it is /net/<node> */
    uint32_t     handle;
    unsigned     number;                /* of the peer, for st_dev */
    struct armed *armed;
    unsigned     prio;                  /* of the last message */
    struct out   close;                 /* the CLOSE: needs no memory then */
    char         peer[QNOT_NAME_MAX + 1];
};

/* A client waiting for a reply. */
struct pending {
    struct pending    *next;
    uint32_t           req_id;
    uint32_t           session;
    unsigned           prio;
    unsigned           op;              /* QNOT_C_*, 0 for I/O */
    rcvid_t            rcvid;
    char               peer[QNOT_NAME_MAX + 1];
    struct _io_connect connect;         /* READLINK: needed for the reply */
    bool               is_stat;         /* the reply is a struct stat */
    bool               is_write;
    pid_t              pid;
    int                tid;
    unsigned           number;

    /* _IO_NOTIFY: the message as it came, and the event to be armed. */
    io_notify_t       *notify;
    size_t             notify_len;
    struct armed      *arm;
    uint32_t           handle;
    size_t             room;            /* for the reply */

    /* An open that binds an OCB. */
    struct rocb       *ocb;
    struct _msg_info   info;
    int                id;
    /* Its result, once it is in g_opened. */
    int32_t            status;
    size_t             len;
    unsigned char     *data;
};

static void (*g_log)(int level, const char *fmt, ...);

/* Protects everything below. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pending *g_pending;       /* sent, no reply yet */
static struct pending *g_opened;        /* opened, OCB not bound yet */
static struct rocb    *g_ocbs;
static uint32_t        g_next_id;       /* of the last request */

static int g_coid = -1;                 /* to the dispatch channel */
static iofunc_attr_t g_attr;            /* of every OCB: the resource manager
                                         * library wants one */
static int g_open_code;                 /* pulse: look at g_opened */

static resmgr_io_funcs_t g_io_funcs;

/* ------------------------------------------------------------------ */
/* Requests                                                            */
/* ------------------------------------------------------------------ */

/* A request that is sent: the label, and the data after the structure. */
struct request {
    struct out    m;                    /* must be first */
    char          peer[QNOT_NAME_MAX + 1];
    unsigned char data[];
};

static struct pending *pending_take(uint32_t req_id, const char *peer);
static void pending_free(struct pending *p);

static void request_done(struct out *m, int err)
{
    struct request *r = (struct request *)m;

    /* If the peer was lost, client_peer_down() answers the client. */
    if (err && err != ENOTCONN) {
        struct pending *p = pending_take(m->h.req_id, r->peer);
        if (p) {
            MsgError(p->rcvid, err);
            pending_free(p);
        }
    }
    free(r);
}

static struct request *request_new(size_t len)
{
    struct request *r = malloc(sizeof *r + len);
    if (r)
        r->m = (struct out){ .data = r->data, .len = len, .done = request_done };
    return r;
}

static void pending_free(struct pending *p)
{
    free(p->ocb);
    free(p->notify);
    free(p->arm);
    free(p->data);
    free(p);
}

/* Take a request off the list. NULL if it was answered already. */
static struct pending *pending_take(uint32_t req_id, const char *peer)
{
    struct pending *p = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct pending **pp = &g_pending; *pp; pp = &(*pp)->next) {
        if ((*pp)->req_id == req_id && strcmp((*pp)->peer, peer) == 0) {
            p = *pp;
            *pp = p->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return p;
}

/*
 * Send a request. Takes over p and r, and returns what the handler returns:
 * _RESMGR_NOREPLY, or an errno value if the request was not sent.
 */
static int request(struct pending *p, struct request *r)
{
    char peer[QNOT_NAME_MAX + 1];
    uint32_t session = p->session;

    memcpy(peer, p->peer, sizeof peer);
    memcpy(r->peer, peer, sizeof peer);
    r->m.h.prio = (uint16_t)p->prio;

    /* On the list before it is sent: the reply may arrive at any time. */
    pthread_mutex_lock(&g_lock);
    if (++g_next_id == 0)               /* 0: none */
        g_next_id = 1;
    uint32_t req_id = r->m.h.req_id = p->req_id = g_next_id;
    p->next = g_pending;
    g_pending = p;
    pthread_mutex_unlock(&g_lock);

    int rc = session ? link_post(peer, session, &r->m) : ENOTCONN;
    if (rc == 0)
        return _RESMGR_NOREPLY;
    free(r);
    /* Not found: the peer was lost meanwhile and the client is answered. */
    p = pending_take(req_id, peer);
    if (!p)
        return _RESMGR_NOREPLY;
    pending_free(p);
    return rc == ENOTCONN ? EHOSTDOWN : rc;
}

static struct pending *pending_new(const resmgr_context_t *ctp,
                                   const char *peer, unsigned op)
{
    struct pending *p = calloc(1, sizeof *p);
    if (p) {
        p->op = op;
        p->rcvid = ctp->rcvid;
        p->pid = ctp->info.pid;
        p->tid = ctp->info.tid;
        p->prio = (unsigned)ctp->info.priority;
        p->session = link_session(peer);
        snprintf(p->peer, sizeof p->peer, "%s", peer);
    }
    return p;
}

static int32_t reply_room(const resmgr_context_t *ctp)
{
    size_t room = ctp->info.dstmsglen > 0 ? (size_t)ctp->info.dstmsglen : 0;
    return (int32_t)(room < DATA_MAX ? room : DATA_MAX);
}

/* The reply to this _IO_STAT message goes through set_dev(). */
static void expect_stat(struct pending *p, const struct _io_stat *m, unsigned number)
{
    p->is_stat = !(m->combine_len & _IO_COMBINE_FLAG);
    p->number = number;
}

/*
 * Files on different nodes can have the same st_dev and st_ino, and cp, for
 * one, then takes them for the same file. Put the number of the peer where
 * makedev() has the node.
 */
static void set_dev(const struct pending *p, unsigned char *st, size_t len)
{
    /* The same in every form of the structure (_STAT_FORM_*). */
    const size_t off = offsetof(struct stat, st_dev);
    dev_t dev;

    if (off + sizeof dev > len)
        return;
    memcpy(&dev, st + off, sizeof dev);
    dev = makedev(p->number, major(dev), minor(dev));
    memcpy(st + off, &dev, sizeof dev);
}

/* ------------------------------------------------------------------ */
/* Connect messages                                                    */
/* ------------------------------------------------------------------ */

/*
 * Where the I/O message combined with an open starts: after the path, on the
 * next multiple of 8. extra_len is then the length of that message, not of
 * extra data in front of it (seen with stat() on QNX 8.0). 0 if the open is
 * not combined; there may still be no message, as for access().
 */
static size_t combined_offset(const struct _io_connect *c)
{
    if (c->subtype != _IO_CONNECT_COMBINE &&
        c->subtype != _IO_CONNECT_COMBINE_CLOSE)
        return 0;
    return (offsetof(struct _io_connect, path) + c->path_len + 7) & ~(size_t)7;
}

unsigned client_combined_type(resmgr_context_t *ctp, const io_open_t *msg)
{
    size_t off = combined_offset(&msg->connect);
    uint16_t type = 0;
    if (off == 0 || resmgr_msgget(ctp, &type, sizeof type, off) != sizeof type)
        return 0;
    return type;
}

static int connect_request(resmgr_context_t *ctp, io_open_t *msg,
                           struct pending *p, const char *path,
                           const char *path2)
{
    const struct _io_connect *c = &msg->connect;
    struct qnot_hdr h = { .type = QNOT_CONNECT, .status = reply_room(ctp) };
    struct qnot_connect q = { .op = (uint16_t)p->op, .ioflag = c->ioflag,
                              .mode = c->mode };
    struct _client_info info;
    size_t plen = strlen(path), plen2 = strlen(path2) + 1, tail = 0;
    size_t off = p->op == QNOT_C_OPEN ? combined_offset(c) : 0;
    int rc = iofunc_client_info(ctp, (int)c->ioflag, &info);

    if (rc != EOK) {
        pending_free(p);
        return rc;
    }
    q.uid = (uint32_t)info.cred.euid;
    q.gid = (uint32_t)info.cred.egid;
    q.ngroups = info.cred.ngroups < QNOT_GROUPS ? info.cred.ngroups : QNOT_GROUPS;
    for (unsigned i = 0; i < q.ngroups; i++)
        q.groups[i] = (uint32_t)info.cred.grouplist[i];
    const char *type = policy_type_name(ctp->info.type_id);
    if (type && strlen(type) < sizeof q.type)
        strcpy(q.type, type);
    if (c->subtype == _IO_CONNECT_COMBINE_CLOSE)
        q.flags |= QNOT_CF_ONCE;
    if (off && (size_t)ctp->info.srcmsglen > off)
        tail = (size_t)ctp->info.srcmsglen - off;

    /* "dir/" arrives as "dir" with a flag: put the slash back. */
    bool slash = plen && (c->eflag & _IO_CONNECT_EFLAG_DIR) &&
                 path[plen - 1] != '/';
    size_t len = sizeof q + plen + slash + 1 + plen2 + tail;
    if (len > DATA_MAX) {
        pending_free(p);
        return EMSGSIZE;
    }
    struct request *r = request_new(len);
    if (!r) {
        pending_free(p);
        return ENOMEM;
    }
    unsigned char *w = r->data;
    r->m.h = h;
    memcpy(w, &q, sizeof q);
    w += sizeof q;
    memcpy(w, path, plen);
    w += plen;
    if (slash)
        *w++ = '/';
    *w++ = '\0';
    memcpy(w, path2, plen2);
    w += plen2;
    if (tail && resmgr_msgget(ctp, w, tail, off) != (ssize_t)tail) {
        pending_free(p);
        free(r);
        return EFAULT;
    }
    return request(p, r);
}

int client_open(resmgr_context_t *ctp, io_open_t *msg, const char *peer,
                unsigned number, const char *path)
{
    const struct _io_connect *c = &msg->connect;
    unsigned combined = client_combined_type(ctp, msg);

    g_log(2, "open %s:/%s subtype %u ioflag %#x mode %#o access %#x eflag %#x "
          "extra %u combined %#x", peer, path, (unsigned)c->subtype,
          (unsigned)c->ioflag, (unsigned)c->mode, (unsigned)c->access,
          (unsigned)c->eflag, (unsigned)c->extra_type,
          combined);
    /* Message queues, semaphores, sockets. */
    if (c->extra_type != _IO_CONNECT_EXTRA_NONE)
        return ENOSYS;

    struct pending *p = pending_new(ctp, peer, QNOT_C_OPEN);
    if (!p)
        return ENOMEM;
    struct _io_stat m;
    if (combined == _IO_STAT &&
        resmgr_msgget(ctp, &m, sizeof m, combined_offset(c)) == sizeof m)
        expect_stat(p, &m, number);
    if (c->subtype != _IO_CONNECT_COMBINE_CLOSE) {
        p->info = ctp->info;
        p->id = ctp->id;
        p->ocb = calloc(1, sizeof *p->ocb);
        if (!p->ocb) {
            pending_free(p);
            return ENOMEM;
        }
        p->ocb->base.attr = &g_attr;
        p->ocb->number = number;
        p->ocb->node = path[0] == '\0';
        p->ocb->prio = p->prio;
        p->ocb->base.ioflag = (int32_t)c->ioflag;
        snprintf(p->ocb->peer, sizeof p->ocb->peer, "%s", peer);
    }
    return connect_request(ctp, msg, p, path, "");
}

int client_path_op(resmgr_context_t *ctp, io_open_t *msg, const char *peer,
                   unsigned op, const char *path, const char *path2)
{
    g_log(2, "path op %u %s:/%s \"%s\" mode %#o", op, peer, path, path2,
          (unsigned)msg->connect.mode);
    struct pending *p = pending_new(ctp, peer, op);
    if (!p)
        return ENOMEM;
    p->connect = msg->connect;
    return connect_request(ctp, msg, p, path, path2);
}

/*
 * The client library expects struct _io_connect_link_reply with no server
 * entries, followed by the path.
 */
int client_reply_link(rcvid_t rcvid, const struct _io_connect *c, long status,
                      const char *path, size_t len)
{
    struct _io_connect_link_reply h;
    iov_t iov[3];

    if (len >= PATH_MAX || sizeof h + len + 1 > c->reply_max)
        return ENAMETOOLONG;
    memset(&h, 0, sizeof h);
    h.file_type = c->file_type;
    h.eflag = c->eflag;
    /* Counts the NUL for a redirection, but not for readlink(), which returns
     * it. There status is the length. */
    h.path_len = (uint16_t)(status == (long)len ? len : len + 1);
    SETIOV(&iov[0], &h, sizeof h);
    SETIOV(&iov[1], (void *)path, len);
    SETIOV(&iov[2], (void *)"", 1);
    MsgReplyv(rcvid, status, iov, 3);
    return _RESMGR_NOREPLY;
}

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/* Caller holds g_lock. */
static struct rocb *find_ocb(const char *peer, uint32_t handle)
{
    for (struct rocb *o = g_ocbs; o; o = o->next)
        if (o->handle == handle && !o->lost && strcmp(o->peer, peer) == 0)
            return o;
    return NULL;
}

/*
 * A server keeps one event per condition and connection: take these
 * conditions from what the connection armed before. Also bounds the list, as
 * poll() does not disarm after a timeout.
 * Caller holds g_lock.
 */
static void disarm(struct rocb *o, int scoid, int coid, uint32_t conditions)
{
    for (struct armed **ap = &o->armed; *ap;) {
        struct armed *a = *ap;
        if (a->scoid == scoid && a->coid == coid &&
            (a->conditions &= ~conditions) == 0) {
            *ap = a->next;
            free(a);
        } else {
            ap = &a->next;
        }
    }
}

/* Deliver an event. With the code SI_NOTIFY it gets the conditions, as from
 * iofunc_notify_trigger(). 0: the server did not tell. */
static void deliver(const struct armed *a, uint32_t met)
{
    struct sigevent ev = a->event;

    if (ev.sigev_code != SI_NOTIFY)
        met = 0;
    if (met && (ev.sigev_notify & SIGEV_FLAG_UPDATEABLE))
        ev.sigev_value.sival_int |=
            (int)(notify_flags(met, a->flags) & _NOTIFY_COND_MASK);
    if (met && (a->flags & (int)_NOTIFY_COND_EXTEN) &&
        (ev.sigev_notify & SIGEV_FLAG_CODE_UPDATEABLE))
        ev.sigev_code = (short)-(int)met;
    if (MsgDeliverEvent(a->rcvid, &ev) != 0)
        g_log(2, "deliver event: %s", strerror(errno));
}

/*
 * An event fired on a peer. All descriptors and processes that share the open
 * file are one connection there, where a later arm replaces an earlier one.
 * So the event is for that arm and for earlier ones that wait for the same
 * condition, but not for later ones: those have an event of their own.
 */
void client_event(const char *peer, const struct qnot_hdr *h)
{
    uint32_t met = (uint32_t)h->status;

    pthread_mutex_lock(&g_lock);
    struct rocb *o = find_ocb(peer, h->handle);
    for (struct armed **ap = o ? &o->armed : NULL; ap && *ap;) {
        struct armed *a = *ap;
        uint32_t hit = met ? met & a->conditions : a->conditions;
        if (hit && (int32_t)(a->arm - h->req_id) <= 0) {
            deliver(a, met ? hit : 0);
            a->conditions &= ~hit;
        }
        if (a->conditions == 0) {
            *ap = a->next;
            free(a);
        } else {
            ap = &a->next;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/*
 * poll() and select() put an array of descriptors after the message. For such
 * a message the resource manager library answers the client itself when the
 * handler returns, even with _RESMGR_NOREPLY. So the flag that announces the
 * array is hidden from it; the handler reads the message again from the client.
 *
 * For _IO_PATHCONF the library wants the answer from the handler at once, and
 * does not give it the rcvid. So the library gets to see another type of
 * message, which the handler answers in the same way.
 */
void client_prepare(resmgr_context_t *ctp)
{
    struct _io_notify *m = &ctp->msg->notify.i;

    if (ctp->rcvid > 0 && (size_t)ctp->info.msglen >= sizeof *m &&
        (m->type == _IO_NOTIFY || m->type == _IO_NOTIFY64))
        m->flags &= (int)~_NOTIFY_COND_EXTEN;
    if (ctp->rcvid > 0 && m->type == _IO_PATHCONF)
        ctp->msg->type = _IO_SYNC;
}

/*
 * Answer an _IO_NOTIFY. With an array, the message was for the descriptor at
 * fd_first. What the resource manager library does after the handler is then
 * done here (found by comparing messages and replies on QNX 8.0):
 * - Store the result in the array. POLLRESERVED marks what is still to do.
 * - fd_first and nfds become the first descriptor still to do and the end of
 *   the last one. poll() sends the message again for those, to the same or
 *   another server, if the reply still starts with the type of the message.
 * - Each descriptor has its own value in the event, counting up.
 */
static void reply_notify(rcvid_t rcvid, io_notify_t *msg, size_t len,
                         uint32_t met, size_t room)
{
    struct _io_notify m = msg->i;

    if (notify_has_array(&m, len)) {
        struct pollfd *fds = (struct pollfd *)(msg + 1);
        int first = m.fd_first, end = m.nfds;
        struct pollfd *fd = &fds[first];

        fd->events &= (short)~POLLRESERVED;
        fd->revents = (short)(met & ((uint32_t)fd->events | NOTIFY_ALWAYS));
        while (end > m.fd_first && !(fds[end - 1].events & POLLRESERVED))
            end--;
        do
            first++;
        while (first < end && !(fds[first].events & POLLRESERVED));
        msg->i.flags_exten &= ~_NOTIFY_FLAGS_EXTEN_FIRST;
        msg->i.nfds = end;
        msg->i.fd_first = first;
        if (fd->revents)
            msg->i.nfds_ready++;
        msg->i.event.sigev_value.sival_int += m.nfds - m.fd_first;
    } else {
        len = sizeof *msg;
        msg->o.zero = 0;
    }
    msg->o.flags = notify_flags(met, m.flags);
    MsgReply(rcvid, 0, msg, len < room ? len : room);
}

/* The peer answered an _IO_NOTIFY. Returns the conditions that are met. */
static uint32_t notify_replied(struct pending *p, const struct qnot_hdr *h,
                               const void *data, size_t len)
{
    const struct _io_notify *m = &p->notify->i;
    struct armed *a = p->arm;
    uint32_t met = 0;
    bool keep;

    if (h->status >= 0 && len >= sizeof(io_notify_t)) {
        io_notify_t out;
        memcpy(&out, data, sizeof out);
        met = notify_conditions(out.o.flags);
    }
    switch (m->action & _NOTIFY_ACTION_MASK) {
    case _NOTIFY_ACTION_POLLARM: keep = h->status >= 0 && met == 0; break;
    case _NOTIFY_ACTION_CONDARM: keep = h->status == -EAGAIN;       break;
    case _NOTIFY_ACTION_POLL:    keep = false;                      break;
    default:                     keep = h->status >= 0;             break;
    }

    pthread_mutex_lock(&g_lock);
    struct rocb *o = find_ocb(p->peer, p->handle);
    if (o && (h->status >= 0 || keep))
        disarm(o, a->scoid, a->coid, a->conditions);
    a->conditions &= ~met;
    if (o && keep && a->conditions && notify_arms(m)) {
        a->arm = h->handle;
        a->next = o->armed;
        o->armed = a;
        p->arm = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return met;
}

/* ------------------------------------------------------------------ */
/* I/O messages                                                        */
/* ------------------------------------------------------------------ */

/*
 * Keep the message, and make the one for the peer: for one descriptor. If it has
 * the extended form, it needs an array, here with one entry. Its number is
 * filled in on the peer: the local server there looks it up in the process
 * that sends the message. body has room for the entry. Changes *len.
 */
static int expect_notify(struct pending *p, const resmgr_context_t *ctp,
                         unsigned char *body, size_t *len, uint32_t handle)
{
    struct _io_notify m;

    p->notify = malloc(*len);
    p->arm = calloc(1, sizeof *p->arm);
    if (!p->notify || !p->arm)
        return ENOMEM;
    memcpy(p->notify, body, *len);
    p->notify_len = *len;
    p->handle = handle;
    p->room = (size_t)reply_room(ctp);

    m = p->notify->i;
    p->arm->flags = m.flags;
    p->arm->conditions = notify_conditions((uint32_t)m.flags);
    if (m.flags & (int)_NOTIFY_COND_EXTEN)
        p->arm->conditions |= NOTIFY_ALWAYS;
    p->arm->rcvid = ctp->rcvid;
    p->arm->scoid = ctp->info.scoid;
    p->arm->coid = ctp->info.coid;
    p->arm->event = m.event;

    bool exten = (m.flags & (int)_NOTIFY_COND_EXTEN) != 0;
    struct pollfd fd = {
        .events = (short)(notify_conditions((uint32_t)m.flags) | POLLRESERVED),
    };
    m.flags_exten = 0;
    m.nfds = exten;
    m.fd_first = m.nfds_ready = 0;
    memcpy(body, &m, sizeof m);
    *len = sizeof m;
    if (exten) {
        memcpy(body + sizeof m, &fd, sizeof fd);
        *len += sizeof fd;
    }
    return 0;
}

static int forward(resmgr_context_t *ctp, RESMGR_OCB_T *base)
{
    struct rocb *ocb = (struct rocb *)base;
    uint16_t type;

    /* Not resmgr_msgget(), see client_prepare(). */
    if (MsgRead(ctp->rcvid, &type, sizeof type, ctp->offset) != sizeof type)
        return EFAULT;
    bool notify = type == _IO_NOTIFY || type == _IO_NOTIFY64;
    size_t len = (size_t)ctp->info.srcmsglen - ctp->offset;
    size_t full = len;
    if (len > DATA_MAX)
        len = DATA_MAX;
    /* All of an _IO_NOTIFY is needed for its reply. */
    size_t head = notify || len < HEAD_MAX ? len : HEAD_MAX;
    struct request *r = request_new(head + sizeof(struct pollfd));
    if (!r)
        return ENOMEM;
    unsigned char *body = r->data;
    if (MsgRead(ctp->rcvid, body, head, ctp->offset) != (ssize_t)head) {
        free(r);
        return EFAULT;
    }

    /* A read or write larger than one message is cut short; the client sees
     * a short count, as it may from any server. */
    if (type == _IO_READ || type == _IO_READ64) {
        io_read_t m;
        if (len >= sizeof m) {
            memcpy(&m, body, sizeof m);
            if (_IO_READ_GET_NBYTES(&m) > DATA_MAX) {
                m.i64.nbytes = DATA_MAX;
                if (type == _IO_READ64)
                    m.i64.nbytes_hi = 0;
                memcpy(body, &m, sizeof m);
            }
        }
    } else if (len < full) {
        io_write_t w;
        size_t doff = sizeof w;
        memcpy(&w, body, sizeof w);
        unsigned xtype = w.i.xtype & _IO_XTYPE_MASK;
        if (xtype == _IO_XTYPE_OFFSET)
            doff += sizeof(struct _xtype_offset);
        if ((type != _IO_WRITE && type != _IO_WRITE64) || w.i.combine_len & _IO_COMBINE_FLAG ||
            (xtype != _IO_XTYPE_NONE && xtype != _IO_XTYPE_OFFSET)) {
            free(r);
            return EMSGSIZE;
        }
        w.i64.nbytes = (uint32_t)(len - doff);
        if (type == _IO_WRITE64)
            w.i64.nbytes_hi = 0;
        memcpy(body, &w, sizeof w);
    }

    struct pending *p = pending_new(ctp, ocb->peer, 0);
    if (!p) {
        free(r);
        return ENOMEM;
    }
    /* After pending_new() has the session: if the peer is lost later, the
     * request is not sent in the next one, where the handle means nothing. */
    pthread_mutex_lock(&g_lock);
    bool lost = ocb->lost;
    pthread_mutex_unlock(&g_lock);
    if (lost) {
        pending_free(p);
        free(r);
        return EHOSTDOWN;
    }
    ocb->prio = p->prio;
    p->is_write = type == _IO_WRITE || type == _IO_WRITE64;
    if (type == _IO_STAT && len >= sizeof(struct _io_stat)) {
        struct _io_stat m;
        memcpy(&m, body, sizeof m);
        expect_stat(p, &m, ocb->number);
    }
    if (notify && len >= sizeof(struct _io_notify)) {
        if (expect_notify(p, ctp, body, &len, ocb->handle) != 0) {
            pending_free(p);
            free(r);
            return ENOMEM;
        }
        head = len;
    }
    r->m.h = (struct qnot_hdr){ .type = QNOT_IO, .handle = ocb->handle,
                                .status = reply_room(ctp) };
    r->m.len = head;
    r->m.rcvid = ctp->rcvid;
    r->m.offset = ctp->offset + head;
    r->m.rest = len - head;
    return request(p, r);
}

/* One handler per message type, all the same. */
#define FORWARD(name, type)                                             \
    static int io_##name(resmgr_context_t *ctp, type *msg,              \
                         RESMGR_OCB_T *ocb)                             \
    { (void)msg; return forward(ctp, ocb); }

/* Messages that only make sense between processes of one node: they carry
 * process ids or connections. */
#define REFUSE(name, type)                                              \
    static int io_##name(resmgr_context_t *ctp, type *msg,              \
                         RESMGR_OCB_T *ocb)                             \
    { (void)ctp; (void)msg; (void)ocb; return ENOSYS; }

FORWARD(read, io_read_t)
FORWARD(write, io_write_t)
FORWARD(stat, io_stat_t)
FORWARD(lseek, io_lseek_t)
FORWARD(chmod, io_chmod_t)
FORWARD(chown, io_chown_t)
FORWARD(utime, io_utime_t)
FORWARD(fdinfo, io_fdinfo_t)
FORWARD(space, io_space_t)
FORWARD(shutdown, io_shutdown_t)
FORWARD(msg, io_msg_t)
FORWARD(sync, io_sync_t)            /* and _IO_PATHCONF, see client_prepare() */
FORWARD(power, io_power_t)
FORWARD(acl, io_acl_t)
REFUSE(mmap, io_mmap_t)
REFUSE(openfd, io_openfd_t)

/*
 * The session and the process group of a terminal are process ids of its own
 * node. A shell on this node would set its own, and Ctrl-C would reach a wrong
 * process. So for job control a remote device is not a terminal.
 */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    switch (msg->i.dcmd) {
    case DCMD_CHR_TCGETPGRP:
    case DCMD_CHR_TCSETPGRP:
    case DCMD_CHR_TCGETSID:
    case DCMD_CHR_TCSETSID:
        return ENOTTY;
    case QNOT_DCMD_FDS: {
        struct rocb *o = (struct rocb *)ocb;
        struct { struct _io_devctl_reply r; struct qnot_fds fds; } m = {
            .r.nbytes = sizeof m.fds };
        if (!o->node)
            return forward(ctp, ocb);
        if (resmgr_msgget(ctp, &m.fds, sizeof m.fds, sizeof msg->i) !=
            sizeof m.fds)
            return EBADMSG;
        int rc = server_fds_grant(o->peer, o, &m.fds);
        if (rc)
            return rc;
        (void)MsgReply(ctp->rcvid, 0, &m, sizeof m.r + sizeof m.fds);
        return _RESMGR_NOREPLY;
    }
    case QNOT_DCMD_AGENT: {
        struct rocb *o = (struct rocb *)ocb;
        if (!o->node)
            return forward(ctp, ocb);
        int rc = server_agent_pid(o->peer, ctp->rcvid);
        return rc ? rc : _RESMGR_NOREPLY;
    }
    default:
        return forward(ctp, ocb);
    }
}

/*
 * Locks of fcntl() and lockf() belong to a process. For the server on the peer
 * that is always the agent: it would give the same lock to two programs, and drop
 * it when one of them closes the file. Locks of flock() belong to the open
 * file, which is right.
 */
static int io_lock(resmgr_context_t *ctp, io_lock_t *msg, RESMGR_OCB_T *ocb)
{
    short type;                         /* l_type of the struct flock */

    if (resmgr_msgread(ctp, &type, sizeof type, sizeof msg->i) !=
        (ssize_t)sizeof type)
        return EINVAL;
    return (type & F_FLOCK) ? forward(ctp, ocb) : ENOLCK;
}

/* On a file whose node is lost everything is ready, so that poll() returns and
 * the next call on the file reports the error. */
static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, RESMGR_OCB_T *ocb)
{
    size_t len = (size_t)ctp->info.srcmsglen - ctp->offset;
    (void)msg;

    int rc = len < sizeof *msg ? EINVAL : forward(ctp, ocb);
    if (rc != EHOSTDOWN)
        return rc;
    io_notify_t *copy = malloc(len);
    if (!copy)
        return ENOMEM;
    if (MsgRead(ctp->rcvid, copy, len, ctp->offset) == (ssize_t)len) {
        reply_notify(ctp->rcvid, copy, len, notify_wanted(&copy->i),
                     (size_t)reply_room(ctp));
        rc = _RESMGR_NOREPLY;
    }
    free(copy);
    return rc;
}

/* One descriptor is closed, or its process is gone. */
static int io_close_dup(resmgr_context_t *ctp, io_close_t *msg, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&g_lock);
    disarm((struct rocb *)ocb, ctp->info.scoid, ctp->info.coid, ~0u);
    pthread_mutex_unlock(&g_lock);
    return iofunc_close_dup_default(ctp, msg, ocb);
}

static void close_done(struct out *m, int err)
{
    (void)err;
    free((char *)m - offsetof(struct rocb, close));
}

/* The last close: dup() and fork() share the OCB and are counted by the
 * resource manager library. */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *base)
{
    struct rocb *ocb = (struct rocb *)base;
    (void)ctp;
    (void)reserved;

    if (ocb->node)
        server_fds_revoke(ocb);
    uint32_t session = link_session(ocb->peer);     /* first, see forward() */
    pthread_mutex_lock(&g_lock);
    bool lost = ocb->lost;
    if ((*ocb->pprev = ocb->next) != NULL)
        ocb->next->pprev = ocb->pprev;
    pthread_mutex_unlock(&g_lock);
    while (ocb->armed) {
        struct armed *a = ocb->armed;
        ocb->armed = a->next;
        free(a);
    }
    ocb->close = (struct out){
        .h = { .type = QNOT_CLOSE, .prio = (uint16_t)ocb->prio,
               .handle = ocb->handle },
        .done = close_done,
    };
    if (lost || !session || link_post(ocb->peer, session, &ocb->close) != 0)
        free(ocb);
    return EOK;
}

static int io_lock_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    (void)ctp; (void)reserved; (void)ocb;
    return EOK;                         /* nothing to lock on this node */
}

/* ------------------------------------------------------------------ */
/* Unblock                                                             */
/* ------------------------------------------------------------------ */

/*
 * The client got a signal, is exiting, or has a timeout. It stays blocked
 * until it is answered: at once if the request is not sent yet. Else the peer
 * interrupts it, and its reply, with EINTR or whatever was done by then, answers
 * the client.
 */
int client_unblock(resmgr_context_t *ctp)
{
    struct qnot_hdr h = { .type = QNOT_CANCEL };
    char peer[QNOT_NAME_MAX + 1];

    pthread_mutex_lock(&g_lock);
    for (struct pending *p = g_pending; p; p = p->next) {
        if (p->rcvid == ctp->rcvid) {
            h.req_id = p->req_id;
            h.prio = (uint16_t)p->prio; /* else it could pass the request */
            memcpy(peer, p->peer, sizeof peer);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (h.req_id && !link_cancel(peer, h.req_id) &&
        link_post_copy(peer, &h, NULL, 0) == ENOMEM)
        (void)link_send(peer, &h, NULL, 0);
    return _RESMGR_NOREPLY;
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    (void)msg;
    (void)ocb;
    return client_unblock(ctp);
}

/* ------------------------------------------------------------------ */
/* Replies                                                             */
/* ------------------------------------------------------------------ */

rcvid_t client_direct(const char *peer, const struct qnot_hdr *h)
{
    rcvid_t rcvid = 0;

    if (!(h->type & QNOT_REPLY) || h->status < 0)
        return 0;
    pthread_mutex_lock(&g_lock);
    for (struct pending *p = g_pending; p; p = p->next)
        if (p->req_id == h->req_id && strcmp(p->peer, peer) == 0) {
            /* The others need the data first. */
            if (p->op == 0 && !p->is_stat && !p->notify)
                rcvid = p->rcvid;
            break;
        }
    pthread_mutex_unlock(&g_lock);
    return rcvid;
}

void client_reply(const char *peer, const void *buf, size_t len, int err)
{
    struct qnot_hdr h;

    memcpy(&h, buf, sizeof h);
    const unsigned char *data = (const unsigned char *)buf + sizeof h;
    len -= sizeof h;

    struct pending *p = pending_take(h.req_id, peer);
    if (!p) {
        g_log(2, "late reply from %s, request %u", peer, (unsigned)h.req_id);
        return;
    }
    if (err && !p->ocb) {
        MsgError(p->rcvid, err);
        pending_free(p);
        return;
    }
    unsigned char st[sizeof(struct stat) + 64];
    if (h.status >= 0 && p->is_stat && len <= sizeof st) {
        memcpy(st, data, len);
        set_dev(p, st, len);
        data = st;
    }
    uint32_t met = p->notify ? notify_replied(p, &h, data, len) : 0;
    if (h.status < 0) {
        if (h.status == -EPIPE && p->is_write)
            (void)SignalKill(0, p->pid, p->tid, SIGPIPE, SI_USER, 0);
        MsgError(p->rcvid, -h.status);
    } else if (p->notify) {
        reply_notify(p->rcvid, p->notify, p->notify_len, met, p->room);
    } else if (p->op == QNOT_C_READLINK) {
        int rc = client_reply_link(p->rcvid, &p->connect, (long)len,
                                   (const char *)data, len);
        if (rc != _RESMGR_NOREPLY)
            MsgError(p->rcvid, rc);
    } else if (p->ocb) {
        p->ocb->handle = h.handle;
        p->status = h.status;
        p->len = len ? len : err != 0;  /* without data: see on_opened() */
        if (len && (p->data = malloc(len)) != NULL)
            memcpy(p->data, data, len);
        pthread_mutex_lock(&g_lock);
        p->next = g_opened;
        g_opened = p;
        pthread_mutex_unlock(&g_lock);
        MsgSendPulse(g_coid, -1, g_open_code, 0);
        return;
    } else {
        MsgReply(p->rcvid, h.status, data, len);
    }
    pending_free(p);
}

/* Dispatch thread: bind the OCBs of finished opens and answer the clients. */
static int on_opened(message_context_t *ctp, int code, unsigned flags, void *arg)
{
    (void)code; (void)flags; (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        struct pending *p = g_opened;
        if (p)
            g_opened = p->next;
        if (p && p->ocb) {
            /* From here on client_peer_down() finds it. */
            struct rocb *o = p->ocb;
            o->next = g_ocbs;
            o->pprev = &g_ocbs;
            if (g_ocbs)
                g_ocbs->pprev = &o->next;
            g_ocbs = o;
        }
        pthread_mutex_unlock(&g_lock);
        if (!p)
            return 0;

        /* Bind as if the client's message had just been received. */
        rcvid_t rcvid = ctp->rcvid;
        struct _msg_info info = ctp->info;
        int id = ctp->id;
        ctp->rcvid = p->rcvid;
        ctp->info = p->info;
        ctp->id = p->id;
        /* There may have been no memory for the data. */
        int err = p->len && !p->data ? ENOMEM : 0;
        if (!err && resmgr_open_bind(ctp, &p->ocb->base, &g_io_funcs) == -1)
            err = errno;
        ctp->rcvid = rcvid;
        ctp->info = info;
        ctp->id = id;

        if (err) {
            g_log(1, "open on %s: %s", p->peer, strerror(err));
            io_close_ocb(NULL, NULL, &p->ocb->base);
            MsgError(p->rcvid, err);
        } else {
            MsgReply(p->rcvid, p->status, p->data, p->len);
        }
        p->ocb = NULL;                  /* belongs to the binding now */
        pending_free(p);
    }
}

void client_peer_down(const char *peer)
{
    struct pending *lost = NULL;

    pthread_mutex_lock(&g_lock);
    for (struct pending **pp = &g_pending; *pp;) {
        struct pending *p = *pp;
        if (strcmp(p->peer, peer) == 0) {
            *pp = p->next;
            p->next = lost;
            lost = p;
        } else {
            pp = &p->next;
        }
    }
    for (struct pending *p = g_opened; p; p = p->next)
        if (strcmp(p->peer, peer) == 0)
            p->ocb->lost = true;
    for (struct rocb *o = g_ocbs; o; o = o->next)
        if (strcmp(o->peer, peer) == 0) {
            o->lost = true;
            while (o->armed) {
                struct armed *a = o->armed;
                o->armed = a->next;
                uint32_t met = a->conditions & ~(uint32_t)NOTIFY_ALWAYS;
                deliver(a, met ? met : a->conditions);
                free(a);
            }
        }
    pthread_mutex_unlock(&g_lock);

    while (lost) {
        struct pending *p = lost;
        lost = p->next;
        if (p->notify)
            reply_notify(p->rcvid, p->notify, p->notify_len,
                         notify_wanted(&p->notify->i), p->room);
        else
            MsgError(p->rcvid, EHOSTDOWN);
        pending_free(p);
    }
}

/* ------------------------------------------------------------------ */
/* Startup                                                             */
/* ------------------------------------------------------------------ */

int client_start(dispatch_t *dpp, void (*log)(int level, const char *fmt, ...))
{
    g_log = log;
    /* A late reply to the qnotd that ran before this one must not match. */
    g_next_id = (uint32_t)time(NULL) << 16 ^ (uint32_t)ClockCycles();

    iofunc_attr_init(&g_attr, S_IFREG | 0666, NULL, NULL);
    iofunc_func_init(0, NULL, _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read       = io_read;
    g_io_funcs.read64     = io_read;
    g_io_funcs.write      = io_write;
    g_io_funcs.write64    = io_write;
    g_io_funcs.close_dup  = io_close_dup;
    g_io_funcs.close_ocb  = io_close_ocb;
    g_io_funcs.stat       = io_stat;
    g_io_funcs.notify     = io_notify;
    g_io_funcs.notify64   = io_notify;
    g_io_funcs.devctl     = io_devctl;
    g_io_funcs.unblock    = io_unblock;
    g_io_funcs.lseek      = io_lseek;
    g_io_funcs.chmod      = io_chmod;
    g_io_funcs.chown      = io_chown;
    g_io_funcs.utime      = io_utime;
    g_io_funcs.utime64    = io_utime;
    g_io_funcs.openfd     = io_openfd;
    g_io_funcs.fdinfo     = io_fdinfo;
    g_io_funcs.lock       = io_lock;
    g_io_funcs.space      = io_space;
    g_io_funcs.shutdown   = io_shutdown;
    g_io_funcs.mmap       = io_mmap;
    g_io_funcs.msg        = io_msg;
    g_io_funcs.sync       = io_sync;
    g_io_funcs.power      = io_power;
    g_io_funcs.acl        = io_acl;
    g_io_funcs.lock_ocb   = io_lock_ocb;
    g_io_funcs.unlock_ocb = io_lock_ocb;

    g_open_code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_opened, NULL);
    if (g_open_code == -1)
        return errno;
    g_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    return g_coid == -1 ? errno : 0;
}
