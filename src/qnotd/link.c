/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Messages between nodes, see link.h.
 *
 * The messages for a peer wait in the order of their priority. The sender takes
 * one block of the first one, and puts the message behind those of the same
 * priority. So an urgent message waits for one block only, besides those that
 * the transport has already, and a short one passes a long one of the same
 * priority.
 *
 * Every message that is sent in part occupies memory on the peer for its full
 * length. So only a few of one priority are sent at the same time.
 *
 * A peer that got no block for g_alive_ms gets one without a message
 * (QNOT_ALIVE). It is encrypted like the others, so the transport can take each
 * block as a sign of life that nobody else can give.
 */
#include "link.h"
#include "tls.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_PEERS     64
#define BLOCK_DATA    (QNOT_BLOCK_MAX - QNOT_TLS_OVERHEAD - sizeof(struct qnot_block))
#define STARTED_MAX   8                 /* of one priority */
#define COPIES_MAX    4096              /* for one peer */
#define PRIORITIES    256
/* A peer may begin messages and not end them. Those for which there is no room
 * fail with ENOMEM; with more than a qnotd begins, the session ends. */
#define PARTIALS_MAX  (STARTED_MAX * PRIORITIES)
#define PARTIAL_BYTES (32u << 20)

/* A message of which some blocks have arrived. */
struct partial {
    struct partial *next;
    uint32_t        number;
    size_t          total, got;
    size_t          reserved;           /* bytes of buf */
    rcvid_t         rcvid;              /* the data goes to this client, or 0 */
    int             err;                /* the data is lost */
    unsigned char  *buf;
    struct qnot_hdr h;
};

TAILQ_HEAD(outlist, out);

/* A slot keeps its thread when it is used for another peer. */
struct peer {
    char            name[QNOT_NAME_MAX + 1];
    bool            up;
    bool            ready;              /* tls.c accepted it */
    bool            flush;              /* tls.c has bytes for it */
    bool            flushing;           /* they are being sent */
    bool            has_thread;
    bool            beating;            /* a QNOT_ALIVE block is being sent */
    uint64_t        sent_ms;            /* when the last block was sent */
    uint32_t        session;
    uint32_t        failed;             /* session in which send() failed */
    pthread_cond_t  cond;               /* for the sender */
    struct outlist  waiting;
    struct out     *current;            /* a block of it is being sent */
    uint32_t        number;             /* of the last message */
    unsigned        copies;             /* from link_post_copy(), not sent */
    uint8_t         started[PRIORITIES];    /* messages sent in part */

    /* Only for the callbacks of the transport, one at a time per peer. */
    struct partial *partials;
    unsigned        partial_count;
    size_t          partial_bytes;      /* in their buffers */
};

static void (*g_log)(int level, const char *fmt, ...);
static link_message_fn *g_message;
static link_direct_fn  *g_direct;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct peer     g_peers[MAX_PEERS];
static const struct qnot_transport *g_t;
static bool            g_stopped;
static unsigned        g_sending;       /* threads in g_t->send() */
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;   /* it is 0 */
static unsigned        g_alive_ms = 1000;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------ */
/* Waiting messages. The caller holds g_lock.                          */
/* ------------------------------------------------------------------ */

static struct peer *find(const char *name)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (strcmp(g_peers[i].name, name) == 0)
            return &g_peers[i];
    return NULL;
}

static size_t size_of(const struct out *m)
{
    return sizeof m->h + m->len + m->rest;
}

/* Behind all messages of the same priority. */
static void put(struct peer *p, struct out *m)
{
    struct out *o;

    TAILQ_FOREACH_REVERSE(o, &p->waiting, outlist, link)
        if (o->h.prio >= m->h.prio)
            break;
    if (o)
        TAILQ_INSERT_AFTER(&p->waiting, o, m, link);
    else
        TAILQ_INSERT_HEAD(&p->waiting, m, link);
}

/* The message that a block is to be sent of. */
static struct out *next(struct peer *p)
{
    struct out *m;

    if (!g_t || !p->up || !p->ready || p->failed == p->session)
        return NULL;
    TAILQ_FOREACH(m, &p->waiting, link)
        if (m->sent > 0 || size_of(m) <= BLOCK_DATA ||
            p->started[m->h.prio] < STARTED_MAX)
            break;
    return m;
}

/* The message leaves this module; done() is to be called without g_lock. */
static void leave(struct peer *p, struct out *m)
{
    if (m->sent > 0 && size_of(m) > BLOCK_DATA)
        p->started[m->h.prio]--;
    if (m->copy)
        p->copies--;
}

static int enqueue(const char *peer, uint32_t session, struct out *m)
{
    struct peer *p = find(peer);

    if (!p || !p->up || !p->ready || g_stopped ||
        (session && session != p->session))
        return ENOTCONN;
    if (m->copy && p->copies >= COPIES_MAX)
        return ENOMEM;
    if (m->h.prio < 1)
        m->h.prio = 1;
    if (m->h.prio >= PRIORITIES)
        m->h.prio = PRIORITIES - 1;
    m->sent = 0;
    m->drop = 0;
    m->cancel = false;
    p->copies += m->copy;
    put(p, m);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Sender                                                              */
/* ------------------------------------------------------------------ */

/* Send the block that starts at m->sent, or that the message is dropped.
 * Returns 0 and the length of the block without its header, ENOTCONN, or the
 * error of reading from the client; then nothing was sent. */
static int send_block(const char *peer, uint32_t session, const struct out *m,
                      size_t *sent)
{
    unsigned char buf[BLOCK_DATA];
    struct qnot_block b = { .number = m->number, .offset = (uint32_t)m->sent,
                            .total = (uint32_t)size_of(m),
                            .flags = m->drop ? QNOT_DROP : 0 };
    struct iovec iov[QNOT_PARTS_MAX] = {
        { .iov_base = &b, .iov_len = sizeof b },
    };
    int parts = 1;
    size_t room = m->drop ? 0 : BLOCK_DATA, pos = m->sent;

    if (room && pos == 0) {
        iov[parts++] = (struct iovec){ .iov_base = (void *)&m->h,
                                       .iov_len = sizeof m->h };
        pos += sizeof m->h;
        room -= sizeof m->h;
    }
    size_t end = sizeof m->h + m->len;
    if (room && pos < end) {
        size_t n = end - pos < room ? end - pos : room;
        iov[parts++] = (struct iovec){
            .iov_base = (char *)m->data + (pos - sizeof m->h), .iov_len = n };
        pos += n;
        room -= n;
    }
    end += m->rest;
    if (room && pos < end) {
        size_t n = end - pos < room ? end - pos : room;
        ssize_t got = MsgRead(m->rcvid, buf, n,
                              m->offset + (pos - sizeof m->h - m->len));
        if (got != (ssize_t)n)
            return EFAULT;
        iov[parts++] = (struct iovec){ .iov_base = buf, .iov_len = n };
        pos += n;
    }
    *sent = pos - m->sent;
    return tls_send(peer, session, m->h.prio, iov, parts);
}

/* After a block, or an attempt to send it. Returns true if the message is done,
 * with *err for done(). Caller holds g_lock. */
static bool advance(struct peer *p, struct out *m, size_t sent, int *err)
{
    if (*err == ENOTCONN)
        return true;
    if (m->drop) {                      /* the peer knows */
        *err = m->drop;
        return true;
    }
    if (*err) {
        if (m->sent == 0)
            return true;
        m->drop = *err;
    } else {
        if (m->sent == 0 && size_of(m) > BLOCK_DATA)
            p->started[m->h.prio]++;
        m->sent += sent;
        if (m->sent == size_of(m)) {
            if (!m->cancel)
                return true;
            /* Too late to drop it: it becomes its CANCEL. The client is
             * answered by the peer. */
            leave(p, m);
            m->h = (struct qnot_hdr){ .type = QNOT_CANCEL, .prio = m->h.prio,
                                      .req_id = m->h.req_id };
            m->len = m->rest = m->sent = 0;
            m->cancel = m->copy = false;
        } else if (m->cancel) {
            m->drop = EINTR;
        }
    }
    put(p, m);
    return false;
}

/* Send what tls.c has for the peer. Caller holds g_lock, which is released
 * meanwhile. */
static void flush(struct peer *p)
{
    uint32_t session = p->session;

    p->flush = false;
    p->flushing = true;
    g_sending++;
    pthread_mutex_unlock(&g_lock);

    int err = tls_flush(p->name, session);

    pthread_mutex_lock(&g_lock);
    p->flushing = false;
    p->sent_ms = now_ms();
    if (--g_sending == 0)
        pthread_cond_broadcast(&g_cond);
    if (err == ENOTCONN)
        p->failed = session;
}

/* Send one block, after what tls.c has. Returns false if there is none, or if
 * another thread is sending to this peer. Caller holds g_lock, which is
 * released meanwhile. */
static bool step(struct peer *p)
{
    if (p->current || p->flushing || p->beating)
        return false;
    if (p->flush && g_t && p->up && p->failed != p->session) {
        flush(p);
        return true;
    }
    struct out *m = next(p);

    if (!m)
        return false;
    TAILQ_REMOVE(&p->waiting, m, link);
    p->current = m;
    if (m->sent == 0)
        m->number = ++p->number;
    uint32_t session = p->session;
    g_sending++;
    pthread_mutex_unlock(&g_lock);

    size_t sent = 0;
    int err = send_block(p->name, session, m, &sent);

    pthread_mutex_lock(&g_lock);
    p->current = NULL;
    p->sent_ms = now_ms();
    if (--g_sending == 0)
        pthread_cond_broadcast(&g_cond);
    if (err == ENOTCONN)
        p->failed = session;            /* peer_down() comes */
    if (p->session != session || !p->up)
        err = ENOTCONN;
    if (advance(p, m, sent, &err)) {
        leave(p, m);
        pthread_mutex_unlock(&g_lock);
        m->done(m, err);
        pthread_mutex_lock(&g_lock);
    }
    return true;
}

/* Send a QNOT_ALIVE block if the peer got nothing for g_alive_ms. Returns the
 * time until the next one is due, in ms. Caller holds g_lock, which is
 * released meanwhile. */
static uint64_t beat(struct peer *p)
{
    uint64_t now = now_ms(), due = p->sent_ms + g_alive_ms;

    if (now < due)
        return due - now;
    if (!g_t || !p->up || !p->ready || p->failed == p->session || g_stopped ||
        p->current || p->flushing)
        return g_alive_ms;
    struct qnot_block b = { .flags = QNOT_ALIVE };
    struct iovec iov = { .iov_base = &b, .iov_len = sizeof b };
    uint32_t session = p->session;
    p->beating = true;
    g_sending++;
    pthread_mutex_unlock(&g_lock);

    int err = tls_send(p->name, session, PRIORITIES - 1, &iov, 1);

    pthread_mutex_lock(&g_lock);
    p->beating = false;
    p->sent_ms = now_ms();
    if (--g_sending == 0)
        pthread_cond_broadcast(&g_cond);
    if (err == ENOTCONN)
        p->failed = session;
    return g_alive_ms;
}

static void *sender(void *arg)
{
    struct peer *p = arg;

    pthread_mutex_lock(&g_lock);
    for (;;) {
        if (step(p))
            continue;
        uint64_t wait = beat(p);
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += (time_t)(wait / 1000);
        ts.tv_nsec += (long)(wait % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&p->cond, &g_lock, &ts);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

uint32_t link_session(const char *peer)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    uint32_t session = p && p->up && p->ready ? p->session : 0;
    pthread_mutex_unlock(&g_lock);
    return session;
}

int link_post(const char *peer, uint32_t session, struct out *m)
{
    pthread_mutex_lock(&g_lock);
    int rc = enqueue(peer, session, m);
    if (rc == 0)
        pthread_cond_signal(&find(peer)->cond);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static void copy_done(struct out *m, int err)
{
    (void)err;
    free(m);
}

int link_post_copy(const char *peer, const struct qnot_hdr *h,
                   const void *data, size_t len)
{
    struct out *m = malloc(sizeof *m + len);
    if (!m)
        return ENOMEM;
    *m = (struct out){ .h = *h, .data = m + 1, .len = len, .done = copy_done,
                       .copy = true };
    if (len)
        memcpy(m + 1, data, len);
    int rc = link_post(peer, 0, m);
    if (rc)
        free(m);
    return rc;
}

struct waiter {
    struct out     m;                   /* must be first */
    pthread_cond_t cond;
    bool           done;
    int            err;
};

static void waiter_done(struct out *m, int err)
{
    struct waiter *w = (struct waiter *)m;

    pthread_mutex_lock(&g_lock);
    w->err = err;
    w->done = true;
    pthread_cond_signal(&w->cond);
    pthread_mutex_unlock(&g_lock);
}

int link_send(const char *peer, const struct qnot_hdr *h,
              const void *data, size_t len)
{
    struct waiter w = {
        .m = { .h = *h, .data = data, .len = len, .done = waiter_done },
        .cond = PTHREAD_COND_INITIALIZER,
    };

    pthread_mutex_lock(&g_lock);
    int rc = enqueue(peer, 0, &w.m);
    if (rc == 0) {
        /* This thread sends as well as the sender, without a switch. */
        struct peer *p = find(peer);
        while (!w.done && step(p))
            ;
        pthread_cond_signal(&p->cond);  /* for what is left */
        while (!w.done)
            pthread_cond_wait(&w.cond, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    pthread_cond_destroy(&w.cond);
    return rc ? rc : w.err;
}

static bool is_request(const struct out *m, uint32_t req_id)
{
    return m->h.req_id == req_id &&
           (m->h.type == QNOT_CONNECT || m->h.type == QNOT_IO);
}

bool link_cancel(const char *peer, uint32_t req_id)
{
    struct out *m = NULL;
    bool found = false, now = false;

    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    if (p && p->current && is_request(p->current, req_id)) {
        p->current->cancel = found = true;
    } else if (p) {
        TAILQ_FOREACH(m, &p->waiting, link)
            if (is_request(m, req_id))
                break;
        found = m != NULL;
        now = m && m->sent == 0;
        if (now) {
            TAILQ_REMOVE(&p->waiting, m, link);
            leave(p, m);
        } else if (m && !m->drop) {
            m->drop = EINTR;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (now)
        m->done(m, EINTR);
    return found;
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

static void partial_add(struct partial *a, const unsigned char *data, size_t len)
{
    const size_t label = sizeof a->h;

    if (a->buf)
        memcpy(a->buf + a->got, data, len);
    if (a->rcvid && !a->err) {
        size_t skip = a->got ? 0 : label;
        if (len > skip && MsgWrite(a->rcvid, data + skip, len - skip,
                                   a->got + skip - label) == -1)
            a->err = errno;
    }
    a->got += len;
}

static void partial_free(struct peer *p, struct partial **at)
{
    struct partial *a = *at;
    *at = a->next;
    p->partial_count--;
    p->partial_bytes -= a->reserved;
    free(a->buf);
    free(a);
}

bool link_block(const char *peer, const void *buf, size_t len)
{
    struct qnot_block b;
    const unsigned char *data = (const unsigned char *)buf + sizeof b;

    if (len < sizeof b)
        return false;
    memcpy(&b, buf, sizeof b);
    len -= sizeof b;
    if (b.flags & QNOT_ALIVE)
        return len == 0;
    if (b.offset == 0 && len == b.total && len >= sizeof(struct qnot_hdr) &&
        !b.flags)
        return g_message(peer, (void *)data, len, 0, NULL);

    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    pthread_mutex_unlock(&g_lock);
    if (!p)
        return false;
    struct partial **at = &p->partials, *a;
    while (*at && (*at)->number != b.number)
        at = &(*at)->next;
    if (b.flags & QNOT_DROP) {
        if (*at)
            partial_free(p, at);
        return true;
    }
    if (!*at) {
        if (b.offset != 0 || len < sizeof a->h || b.total > QNOT_MSG_MAX ||
            p->partial_count >= PARTIALS_MAX ||
            (a = malloc(sizeof *a)) == NULL)
            return false;
        *a = (struct partial){ .number = b.number, .total = b.total };
        memcpy(&a->h, data, sizeof a->h);
        a->rcvid = g_direct(peer, &a->h);
        if (!a->rcvid) {
            if (p->partial_bytes + b.total <= PARTIAL_BYTES)
                a->buf = malloc(b.total);
            if (a->buf)
                a->reserved = b.total;
            else
                a->err = ENOMEM;
        }
        p->partial_count++;
        p->partial_bytes += a->reserved;
        *at = a;
    }
    a = *at;
    if (b.offset != a->got || b.total != a->total || len == 0 ||
        len > a->total - a->got)
        return false;
    partial_add(a, data, len);
    if (a->got < a->total)
        return true;

    bool ok, keep = false;
    if (a->buf)
        ok = g_message(peer, a->buf, a->total, 0, &keep);
    else
        ok = g_message(peer, &a->h, sizeof a->h, a->err, NULL);
    if (keep)
        a->buf = NULL;
    partial_free(p, at);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Sessions                                                            */
/* ------------------------------------------------------------------ */

/* Take all waiting messages of a peer; the caller calls done(). Caller holds
 * g_lock. */
static void take_all(struct peer *p, struct outlist *list)
{
    struct out *m;

    while ((m = TAILQ_FIRST(&p->waiting)) != NULL) {
        TAILQ_REMOVE(&p->waiting, m, link);
        leave(p, m);
        TAILQ_INSERT_TAIL(list, m, link);
    }
}

static void all_done(struct outlist *list)
{
    struct out *m;

    while ((m = TAILQ_FIRST(list)) != NULL) {
        TAILQ_REMOVE(list, m, link);
        m->done(m, ENOTCONN);
    }
}

bool link_peer_up(const char *peer, uint32_t session)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    for (int i = 0; i < MAX_PEERS && !p; i++)
        if (!g_peers[i].up && !g_peers[i].current && !g_peers[i].flushing &&
            !g_peers[i].beating)
            p = &g_peers[i];
    int rc = p ? 0 : ENOBUFS;
    if (p && !p->has_thread) {
        pthread_t th;
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&p->cond, &attr);
        pthread_condattr_destroy(&attr);
        TAILQ_INIT(&p->waiting);
        rc = pthread_create(&th, NULL, sender, p);
        if (rc == 0) {
            pthread_detach(th);
            p->has_thread = true;
        }
    }
    if (rc == 0) {
        snprintf(p->name, sizeof p->name, "%s", peer);
        p->session = session;
        p->failed = 0;                  /* it could be that of another peer */
        p->up = true;
        p->ready = false;
        p->flush = false;
        p->sent_ms = now_ms();
    }
    pthread_mutex_unlock(&g_lock);
    if (rc)
        g_log(0, "no sender for %s: %s", peer, strerror(rc));
    return rc == 0;
}

/* Mark the peer of this session; wake its sender. */
static void mark(const char *peer, uint32_t session, bool ready)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    if (p && p->up && p->session == session) {
        if (ready)
            p->ready = true;
        else
            p->flush = true;
        pthread_cond_signal(&p->cond);
    }
    pthread_mutex_unlock(&g_lock);
}

void link_ready(const char *peer, uint32_t session)
{
    mark(peer, session, true);
}

void link_flush(const char *peer, uint32_t session)
{
    mark(peer, session, false);
}

void link_peer_down(const char *peer)
{
    struct outlist list = TAILQ_HEAD_INITIALIZER(list);

    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    if (p && p->up) {
        p->up = false;
        take_all(p, &list);             /* the sender ends the current one */
        while (p->partials)
            partial_free(p, &p->partials);
    }
    pthread_mutex_unlock(&g_lock);
    all_done(&list);
}

/* ------------------------------------------------------------------ */
/* Startup                                                             */
/* ------------------------------------------------------------------ */

void link_start(void (*log)(int level, const char *fmt, ...),
                link_message_fn *message, link_direct_fn *direct)
{
    g_log = log;
    g_message = message;
    g_direct = direct;
}

void link_set_alive(unsigned ms)
{
    g_alive_ms = ms;
}

void link_set_transport(const struct qnot_transport *t, void *ctx)
{
    tls_set_transport(t, ctx);
    pthread_mutex_lock(&g_lock);
    g_t = t;
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].has_thread)
            pthread_cond_signal(&g_peers[i].cond);
    pthread_mutex_unlock(&g_lock);
}

void link_stop(void)
{
    struct outlist list = TAILQ_HEAD_INITIALIZER(list);

    pthread_mutex_lock(&g_lock);
    g_stopped = true;
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].has_thread)
            take_all(&g_peers[i], &list);
    while (g_sending > 0)
        pthread_cond_wait(&g_cond, &g_lock);
    g_t = NULL;
    pthread_mutex_unlock(&g_lock);
    all_done(&list);
}
