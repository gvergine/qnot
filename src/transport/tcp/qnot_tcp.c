/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-tcp: transport module over IP.
 *
 *   discovery: UDP multicast announcements;
 *   messages:  TCP. Each node listens on one port; send() opens one
 *              outgoing connection per peer and keeps it. A peer's
 *              messages therefore arrive on the connection it opened to us,
 *              in order.
 *
 * Options (comma-separated, all optional):
 *   if=<name>       interface to use (default: first non-loopback IPv4)
 *   group=<a.b.c.d> multicast group   (default 239.255.42.1)
 *   port=<n>        UDP port          (default 7790)
 *   tport=<n>       TCP port          (default 7791, the same on every node)
 *
 * Announcement datagram, plain text, one line:
 *   "QNOT1 HELLO <name> <instance>\n"   sent every announce_ms
 *   "QNOT1 BYE <name> <instance>\n"     sent once by stop()
 *
 * The instance is different each time the module is started: a peer that
 * restarted before it was missed is reported as lost and then as up.
 *
 * TCP frames: an 8-byte header in network byte order, then the payload.
 *   uint32 length, uint16 type, uint16 zero
 *   type 1 HELLO: payload is "<name> <instance>" of the sender, first frame on
 *                 a connection
 *   type 2 DATA:  payload is one message
 */
#include <qnot/transport.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_GROUP "239.255.42.1"
#define DEFAULT_PORT  7790
#define DEFAULT_TPORT 7791
#define MAX_PEERS     64
#define MAX_CONNS     (2 * MAX_PEERS)
#define INSTANCE_MAX  16
#define MSG_MAX       128              /* announcement datagram */
#define CONNECT_MS    1000
#define FRAME_MS      10000            /* to send or to receive a whole frame */

#define FRAME_HELLO   1
#define FRAME_DATA    2

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS    MSG_NOSIGNAL
#else
#define SEND_FLAGS    0
#endif

/*
 * A peer is "up" for a session: from the moment it is heard until it is lost.
 * If a message to or from it may have been lost, the session is over, whatever
 * the reason: session_down() closes all connections with the peer, which makes
 * the peer end its session too. Otherwise one node could wait for a reply that
 * the other one has dropped.
 *
 * A peer that is down keeps its slot until another one needs it, see
 * peer_evict(). session is never reset: a thread that kept a pointer to the
 * slot compares it, and so finds that its session is over. The fields above
 * send_lock are protected by tcp_ctx.lock. A sender holds send_lock; out_fd and
 * out_session change only with tcp_ctx.lock held as well.
 */
struct peer {
    bool            used;
    bool            up;
    char            name[QNOT_NAME_MAX + 1];
    char            instance[INSTANCE_MAX + 1];
    char            ended[INSTANCE_MAX + 1];  /* stopped or replaced */
    uint64_t        ended_ms;                 /* when */
    char            addr[INET_ADDRSTRLEN];
    struct in_addr  in;
    uint64_t        last_ms;
    uint32_t        session;          /* counts the sessions */
    unsigned        senders;          /* threads in tcp_send() */
    pthread_mutex_t send_lock;
    int             out_fd;           /* -1 when not connected */
    uint32_t        out_session;      /* the session out_fd belongs to */
    uint64_t        out_until;        /* see expire_frames() */
};

/*
 * An incoming connection, with a thread that reads it. So a peer that sends
 * slowly, or stops in the middle of a frame, does not delay the others.
 * Protected by tcp_ctx.lock; fd and peer change only in the thread itself.
 */
struct conn {
    struct tcp_ctx *ctx;
    bool         used;
    int          fd;
    struct peer *peer;                /* NULL until its HELLO */
    bool         dead;                /* from a session that is over */
    bool         busy;                /* in host.message() */
    uint64_t     until;               /* see expire_frames() */
    unsigned char *buf;               /* of the thread; grows up to QNOT_MSG_MAX */
    size_t       size;
};

struct tcp_ctx {
    struct qnot_host host;
    int              sock;
    struct in_addr   ifaddr;
    struct sockaddr_in group;
    pthread_t        thread;           /* discovery */
    atomic_bool      stopping;
    char             instance[INSTANCE_MAX + 1];  /* this start of qnotd */
    pthread_mutex_t  event_lock;       /* taken before lock; makes peer_up and
                                        * peer_down calls follow the state */
    pthread_mutex_t  lock;             /* peer and connection tables */
    struct peer      peers[MAX_PEERS];

    int              listen_fd;
    uint16_t         tport;            /* TCP port, network byte order */
    int              wake[2];          /* pipe: wakes the accept thread */
    pthread_t        accept_thread;
    struct conn      conns[MAX_CONNS];
    int              nconns;           /* used ones */
    pthread_cond_t   conn_cond;        /* a message() returned, a thread ended */
};

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool valid_name(const char *s, size_t len)
{
    if (len == 0 || len > QNOT_NAME_MAX)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    }
    return true;
}

/* Copy the value of "key=" from a comma-separated option string. */
static bool opt_get(const char *opts, const char *key, char *out, size_t outsz)
{
    size_t klen = strlen(key);
    const char *p = opts;
    while (p && *p) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = len - klen - 1;
            if (vlen >= outsz)
                vlen = outsz - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            return true;
        }
        p = end ? end + 1 : NULL;
    }
    return false;
}

/* Find the IPv4 address of the interface named ifname, or of the first
 * non-loopback IPv4 interface that is up when ifname is empty. */
static int find_ifaddr(const char *ifname, struct in_addr *out)
{
    struct ifaddrs *list, *ifa;
    int rc = ENXIO;

    if (getifaddrs(&list) != 0)
        return errno;
    for (ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(ifa->ifa_flags & IFF_UP))
            continue;
        if (ifname[0] ? strcmp(ifa->ifa_name, ifname) != 0
                      : (ifa->ifa_flags & IFF_LOOPBACK) != 0)
            continue;
        *out = ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
        rc = 0;
        break;
    }
    freeifaddrs(list);
    return rc;
}

static void announce(struct tcp_ctx *c, const char *verb)
{
    char msg[MSG_MAX];
    int n = snprintf(msg, sizeof msg, "QNOT1 %s %s %s\n", verb,
                     c->host.node_name, c->instance);
    if (n <= 0 || (size_t)n >= sizeof msg)
        return;
    if (sendto(c->sock, msg, (size_t)n, 0,
               (struct sockaddr *)&c->group, sizeof c->group) < 0)
        c->host.log(c->host.arg, 2, "qnot-tcp: announce: %s", strerror(errno));
}

/* The slot of the peer that is down for the longest time and that no thread
 * uses, emptied, or NULL. Caller holds c->lock. */
static struct peer *peer_evict(struct tcp_ctx *c)
{
    struct peer *old = NULL;

    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        bool busy = p->up || p->senders > 0;
        for (int k = 0; k < MAX_CONNS && !busy; k++)
            busy = c->conns[k].used && c->conns[k].peer == p;
        if (!busy && (!old || p->last_ms < old->last_ms))
            old = p;
    }
    if (!old)
        return NULL;
    if (old->out_fd >= 0)
        close(old->out_fd);
    old->out_fd = -1;
    old->instance[0] = old->ended[0] = '\0';
    return old;
}

/* Caller holds c->lock, and event_lock to create. */
static struct peer *peer_find(struct tcp_ctx *c, const char *name, bool create)
{
    struct peer *freeslot = NULL;
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        if (p->used && strcmp(p->name, name) == 0)
            return p;
        if (!p->used && !freeslot)
            freeslot = p;
    }
    if (!create || (!freeslot && (freeslot = peer_evict(c)) == NULL))
        return NULL;
    /* send_lock and out_fd were set up in tcp_start() for every slot. */
    freeslot->used = true;
    freeslot->up = false;
    snprintf(freeslot->name, sizeof freeslot->name, "%s", name);
    return freeslot;
}

static void wake_accept(struct tcp_ctx *c)
{
    (void)!write(c->wake[1], "x", 1);
}

/* End a session and report it. Caller holds event_lock. */
static void session_down_locked(struct tcp_ctx *c, struct peer *p)
{
    pthread_mutex_lock(&c->lock);
    bool was_up = p->up;
    if (was_up) {
        p->up = false;
        p->session++;
        /* shutdown() also ends a send() that is blocked. The sockets are
         * closed by the next sender and by the thread of the connection. */
        if (p->out_fd >= 0)
            shutdown(p->out_fd, SHUT_RDWR);
        for (int i = 0; i < MAX_CONNS; i++) {
            struct conn *k = &c->conns[i];
            if (k->used && k->peer == p && !k->dead) {
                k->dead = true;
                shutdown(k->fd, SHUT_RDWR);
            }
        }
        /* No message of this session after peer_down(). */
        for (int i = 0; i < MAX_CONNS; i++)
            while (c->conns[i].busy && c->conns[i].peer == p)
                pthread_cond_wait(&c->conn_cond, &c->lock);
    }
    pthread_mutex_unlock(&c->lock);
    if (was_up)
        c->host.peer_down(c->host.arg, p->name);
}

/* The same, if this session is still the current one. */
static void session_down(struct tcp_ctx *c, struct peer *p, uint32_t session)
{
    pthread_mutex_lock(&c->event_lock);
    pthread_mutex_lock(&c->lock);
    bool current = p->session == session;
    pthread_mutex_unlock(&c->lock);
    if (current)
        session_down_locked(c, p);
    pthread_mutex_unlock(&c->event_lock);
}

/* A peer stopped, or restarted with another instance. What is still on its way
 * from the old one is ignored, see heard(). Caller holds both locks. */
static void instance_ended(struct peer *p)
{
    memcpy(p->ended, p->instance, sizeof p->ended);
    p->ended_ms = now_ms();
}

/*
 * A HELLO from a peer, as a datagram or as the first frame of a connection.
 * conn is that connection, else NULL. Returns false if it was ignored.
 */
static bool heard(struct tcp_ctx *c, const char *name, const char *inst,
                  struct in_addr from, struct conn *conn)
{
    pthread_mutex_lock(&c->event_lock);
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer_find(c, name, true);
    if (!p) {
        pthread_mutex_unlock(&c->lock);
        pthread_mutex_unlock(&c->event_lock);
        c->host.log(c->host.arg, 0, "qnot-tcp: peer table full, ignoring %s", name);
        return false;
    }
    /* A delayed HELLO of an instance that is gone. Only for a while: with two
     * nodes of the same name, the one that stays must come through. */
    if (strcmp(p->ended, inst) == 0 &&
        now_ms() - p->ended_ms < c->host.lost_ms) {
        pthread_mutex_unlock(&c->lock);
        pthread_mutex_unlock(&c->event_lock);
        return false;
    }
    /* Restarted before it was missed, or moved to another address. */
    bool over = p->up && (strcmp(p->instance, inst) != 0 ||
                          p->in.s_addr != from.s_addr);
    /* A peer opens one connection per session: with a second one, it has
     * started a new session. */
    for (int i = 0; conn && i < MAX_CONNS; i++)
        if (c->conns[i].used && c->conns[i].peer == p && !c->conns[i].dead)
            over = true;
    if (p->instance[0] && strcmp(p->instance, inst) != 0)
        instance_ended(p);
    pthread_mutex_unlock(&c->lock);

    if (over)
        session_down_locked(c, p);

    pthread_mutex_lock(&c->lock);
    bool was_up = p->up;
    snprintf(p->instance, sizeof p->instance, "%s", inst);
    p->in = from;
    inet_ntop(AF_INET, &from, p->addr, sizeof p->addr);
    p->last_ms = now_ms();
    p->up = true;
    if (conn)
        conn->peer = p;
    pthread_mutex_unlock(&c->lock);
    if (!was_up)
        c->host.peer_up(c->host.arg, p->name, p->addr);
    pthread_mutex_unlock(&c->event_lock);
    return true;
}

/* Split "<name> <instance>", with an optional newline. */
static bool parse_hello(char *s, char **name, char **inst)
{
    char *save = NULL;
    *name = strtok_r(s, " \n", &save);
    *inst = strtok_r(NULL, " \n", &save);
    return *name && *inst && valid_name(*name, strlen(*name)) &&
           strlen(*inst) <= INSTANCE_MAX;
}

static void handle_datagram(struct tcp_ctx *c, char *buf, size_t len,
                            const struct sockaddr_in *from)
{
    char *name, *inst;

    buf[len] = '\0';
    bool hello = strncmp(buf, "QNOT1 HELLO ", 12) == 0;
    if (!hello && strncmp(buf, "QNOT1 BYE ", 10) != 0)
        return;
    if (!parse_hello(buf + (hello ? 12 : 10), &name, &inst) ||
        strcmp(name, c->host.node_name) == 0)   /* our own announcement */
        return;
    if (hello) {
        (void)heard(c, name, inst, from->sin_addr, NULL);
        return;
    }
    pthread_mutex_lock(&c->event_lock);
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer_find(c, name, false);
    /* A delayed BYE of an earlier instance does not concern the current one. */
    bool current = p && strcmp(p->instance, inst) == 0;
    if (current)
        instance_ended(p);
    pthread_mutex_unlock(&c->lock);
    if (current)
        session_down_locked(c, p);
    pthread_mutex_unlock(&c->event_lock);
}

static void expire_peers(struct tcp_ctx *c, uint64_t now)
{
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        pthread_mutex_lock(&c->lock);
        uint32_t session = p->session;
        /* last_ms may be newer than now: heard() runs on several threads. */
        bool lost = p->used && p->up && now > p->last_ms &&
                    now - p->last_ms > c->host.lost_ms;
        pthread_mutex_unlock(&c->lock);
        if (lost)
            session_down(c, p, session);
    }
}

/*
 * End the connections on which a frame takes too long: shutdown() wakes the
 * thread that sends or receives it. SO_SNDTIMEO and SO_RCVTIMEO would do the
 * same, but with them io-sock of QNX 8.0 can deadlock: two threads that start
 * to wait with a timeout, each on another CPU than the last time, block each
 * other in callout_cpu_switch(), and the node has no network any more.
 */
static void expire_frames(struct tcp_ctx *c, uint64_t now)
{
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        if (p->out_until && now > p->out_until && p->out_fd >= 0)
            shutdown(p->out_fd, SHUT_RDWR);
    }
    for (int i = 0; i < MAX_CONNS; i++) {
        struct conn *k = &c->conns[i];
        if (k->used && k->until && now > k->until)
            shutdown(k->fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&c->lock);
}

static void *discovery_thread(void *arg)
{
    struct tcp_ctx *c = arg;
    uint64_t next_announce = 0;

    while (!atomic_load(&c->stopping)) {
        uint64_t now = now_ms();
        if (now >= next_announce) {
            announce(c, "HELLO");
            next_announce = now + c->host.announce_ms;
        }

        /* Wake at least every 100 ms so stop() and expiry are prompt. */
        uint64_t wait = next_announce - now;
        if (wait > 100)
            wait = 100;
        struct pollfd pfd = { .fd = c->sock, .events = POLLIN };
        int n = poll(&pfd, 1, (int)wait);

        if (n > 0 && (pfd.revents & POLLIN)) {
            char buf[MSG_MAX];
            struct sockaddr_in from;
            socklen_t fromlen = sizeof from;
            ssize_t len = recvfrom(c->sock, buf, sizeof buf - 1, 0,
                                   (struct sockaddr *)&from, &fromlen);
            if (len > 0)
                handle_datagram(c, buf, (size_t)len, &from);
        }
        expire_peers(c, now_ms());
        expire_frames(c, now_ms());
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* TCP frames                                                          */
/* ------------------------------------------------------------------ */

static int write_frame(int fd, uint16_t type, const struct iovec *parts,
                       int nparts, size_t len)
{
    unsigned char hdr[8];
    uint32_t nlen = htonl((uint32_t)len);
    uint16_t ntype = htons(type);
    memcpy(hdr, &nlen, 4);
    memcpy(hdr + 4, &ntype, 2);
    memset(hdr + 6, 0, 2);

    struct iovec iov[1 + QNOT_PARTS_MAX] = {
        { .iov_base = hdr, .iov_len = sizeof hdr },
    };
    struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 1 };
    for (int i = 0; i < nparts; i++)
        if (parts[i].iov_len)
            iov[mh.msg_iovlen++] = parts[i];
    size_t total = sizeof hdr + len;

    while (total > 0) {
        ssize_t n = sendmsg(fd, &mh, SEND_FLAGS);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return errno;
        }
        total -= (size_t)n;
        /* Advance the iovecs past what was sent. */
        while (n > 0 && mh.msg_iovlen > 0) {
            size_t step = (size_t)n < mh.msg_iov[0].iov_len
                        ? (size_t)n : mh.msg_iov[0].iov_len;
            mh.msg_iov[0].iov_base = (char *)mh.msg_iov[0].iov_base + step;
            mh.msg_iov[0].iov_len -= step;
            n -= (ssize_t)step;
            if (mh.msg_iov[0].iov_len == 0) {
                mh.msg_iov++;
                mh.msg_iovlen--;
            }
        }
    }
    return 0;
}

/* Returns 0 or an errno value (EPIPE on EOF). */
static int read_full(int fd, void *buf, size_t len)
{
    unsigned char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n == 0)
            return EPIPE;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return errno;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* qnotd starts programs, which must not inherit this; nor does anyone want
 * SIGPIPE from it. */
static void set_socket_flags(int fd)
{
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

/* Connect with a timeout. Returns the socket or -errno. */
static int connect_peer(struct in_addr addr, uint16_t port)
{
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = port, .sin_addr = addr };
    int fd = socket(AF_INET, SOCK_STREAM, 0), rc = 0, one = 1;
    if (fd < 0)
        return -errno;
    set_socket_flags(fd);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (errno != EINPROGRESS) {
            rc = errno;
        } else {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int n = poll(&pfd, 1, CONNECT_MS);
            socklen_t sl = sizeof rc;
            if (n == 0)
                rc = ETIMEDOUT;
            else if (n < 0)
                rc = errno;
            else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &rc, &sl) != 0)
                rc = errno;
        }
    }
    if (rc) {
        close(fd);
        return -rc;
    }
    fcntl(fd, F_SETFL, fl);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

/* ------------------------------------------------------------------ */
/* Incoming connections                                                */
/* ------------------------------------------------------------------ */

/* Set the time until which a frame must be here, or 0. Returns false if the
 * session is over. */
static bool conn_until(struct conn *k, uint64_t until)
{
    pthread_mutex_lock(&k->ctx->lock);
    k->until = until;
    bool dead = k->dead;
    pthread_mutex_unlock(&k->ctx->lock);
    return !dead;
}

/* Pass a message on, unless the session is over. */
static bool conn_deliver(struct conn *k, size_t len)
{
    struct tcp_ctx *c = k->ctx;

    pthread_mutex_lock(&c->lock);
    bool ok = !k->dead;
    k->busy = ok;
    pthread_mutex_unlock(&c->lock);
    if (!ok)
        return false;
    ok = c->host.message(c->host.arg, k->peer->name, k->buf, len);
    pthread_mutex_lock(&c->lock);
    k->busy = false;
    if (k->dead)
        pthread_cond_broadcast(&c->conn_cond);
    pthread_mutex_unlock(&c->lock);
    if (!ok)
        c->host.log(c->host.arg, 0, "qnot-tcp: message of %s refused",
                    k->peer->name);
    return ok;
}

/* Read and handle one frame. Returns false if the connection is to be closed.
 * A frame that has started must arrive in full within FRAME_MS, and so must
 * the HELLO after the connection was accepted. */
static bool conn_read(struct conn *k)
{
    struct tcp_ctx *c = k->ctx;
    unsigned char hdr[8];
    uint32_t len;
    uint16_t type;

    ssize_t n;
    do                                  /* wait for the next frame */
        n = recv(k->fd, hdr, sizeof hdr, 0);
    while (n < 0 && errno == EINTR);
    if (n <= 0 || (k->peer && !conn_until(k, now_ms() + FRAME_MS)) ||
        read_full(k->fd, hdr + n, sizeof hdr - (size_t)n) != 0)
        return false;
    memcpy(&len, hdr, 4);
    memcpy(&type, hdr + 4, 2);
    len = ntohl(len);
    type = ntohs(type);
    if (type == FRAME_HELLO ? k->peer || len >= MSG_MAX
                            : type != FRAME_DATA || !k->peer || len > QNOT_MSG_MAX)
        return false;
    if (len > k->size) {
        unsigned char *buf = realloc(k->buf, len);
        if (!buf)
            return false;
        k->buf = buf;
        k->size = len;
    }
    if (read_full(k->fd, k->buf, len) != 0 || !conn_until(k, 0))
        return false;
    if (type == FRAME_DATA)
        return conn_deliver(k, len);

    char text[MSG_MAX], *name, *inst;
    struct sockaddr_in from;
    socklen_t fromlen = sizeof from;
    memcpy(text, k->buf, len);
    text[len] = '\0';
    return parse_hello(text, &name, &inst) &&
           getpeername(k->fd, (struct sockaddr *)&from, &fromlen) == 0 &&
           heard(c, name, inst, from.sin_addr, k);
}

static void *conn_thread(void *arg)
{
    struct conn *k = arg;
    struct tcp_ctx *c = k->ctx;

    while (conn_read(k))
        ;
    pthread_mutex_lock(&c->lock);
    struct peer *p = k->dead || atomic_load(&c->stopping) ? NULL : k->peer;
    uint32_t session = p ? p->session : 0;
    pthread_mutex_unlock(&c->lock);
    if (p)
        session_down(c, p, session);    /* the peer ended it, or an error */

    free(k->buf);
    pthread_mutex_lock(&c->lock);
    close(k->fd);
    *k = (struct conn){ .fd = -1 };
    c->nconns--;
    pthread_cond_broadcast(&c->conn_cond);
    pthread_mutex_unlock(&c->lock);     /* tcp_stop() may free c now */
    return NULL;
}

/* Nothing is ever received on an outgoing connection: if it is readable, the
 * peer closed it. */
static void check_out_fd(struct tcp_ctx *c, struct peer *p, int fd)
{
    char b;
    pthread_mutex_lock(&c->lock);
    uint32_t session = p->session;
    /* A sender may have closed fd since poll(); then it is not ours. */
    bool closed = p->up && p->out_fd == fd && p->out_session == session;
    if (closed) {
        ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        closed = n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
    }
    pthread_mutex_unlock(&c->lock);
    if (closed)
        session_down(c, p, session);
}

static void accept_one(struct tcp_ctx *c)
{
    struct conn *k = NULL;
    pthread_t th;
    int fd = accept(c->listen_fd, NULL, NULL);
    if (fd < 0)
        return;
    set_socket_flags(fd);

    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < MAX_CONNS && !k; i++)
        if (!c->conns[i].used)
            k = &c->conns[i];
    int rc = EMFILE;
    if (k) {
        *k = (struct conn){ .ctx = c, .used = true, .fd = fd,
                            .until = now_ms() + FRAME_MS };
        rc = pthread_create(&th, NULL, conn_thread, k);
        if (rc == 0) {
            pthread_detach(th);
            c->nconns++;
        } else {
            *k = (struct conn){ .fd = -1 };
        }
    }
    pthread_mutex_unlock(&c->lock);
    if (rc) {
        c->host.log(c->host.arg, 0, "qnot-tcp: connection refused: %s", strerror(rc));
        close(fd);
    }
}

/* Accepts connections and watches the outgoing ones. */
static void *accept_thread(void *arg)
{
    struct tcp_ctx *c = arg;
    struct pollfd pfd[2 + MAX_PEERS];
    struct peer *out[MAX_PEERS];

    while (!atomic_load(&c->stopping)) {
        int nout = 0;
        pfd[0] = (struct pollfd){ .fd = c->wake[0], .events = POLLIN };
        pfd[1] = (struct pollfd){ .fd = c->listen_fd, .events = POLLIN };
        pthread_mutex_lock(&c->lock);
        for (int i = 0; i < MAX_PEERS; i++) {
            struct peer *p = &c->peers[i];
            if (!p->up || p->out_fd < 0 || p->out_session != p->session)
                continue;
            pfd[2 + nout] = (struct pollfd){ .fd = p->out_fd, .events = POLLIN };
            out[nout++] = p;
        }
        pthread_mutex_unlock(&c->lock);

        if (poll(pfd, (nfds_t)(2 + nout), -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfd[0].revents) {           /* stopping, or a new out_fd */
            char b[16];
            (void)!read(c->wake[0], b, sizeof b);
        }
        for (int i = 0; i < nout; i++)
            if (pfd[2 + i].revents)
                check_out_fd(c, out[i], pfd[2 + i].fd);
        if (pfd[1].revents & POLLIN)
            accept_one(c);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Module entry points                                                 */
/* ------------------------------------------------------------------ */

static void ctx_free(struct tcp_ctx *c)
{
    if (c->sock >= 0)
        close(c->sock);
    if (c->listen_fd >= 0)
        close(c->listen_fd);
    if (c->wake[0] >= 0)
        close(c->wake[0]);
    if (c->wake[1] >= 0)
        close(c->wake[1]);
    for (int i = 0; i < MAX_PEERS; i++) {
        if (c->peers[i].out_fd >= 0)
            close(c->peers[i].out_fd);
        pthread_mutex_destroy(&c->peers[i].send_lock);
    }
    pthread_mutex_destroy(&c->event_lock);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->conn_cond);
    free(c);
}

static int open_listener(struct tcp_ctx *c, unsigned long tport)
{
    int one = 1;
    struct sockaddr_in sa = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)tport),
        .sin_addr = c->ifaddr,
    };
    c->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->listen_fd < 0)
        return errno;
    set_socket_flags(c->listen_fd);
    setsockopt(c->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(c->listen_fd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
        listen(c->listen_fd, 16) != 0)
        return errno;
    c->tport = sa.sin_port;
    return 0;
}

/* End the threads of the connections. accept_thread has ended. */
static void conns_stop(struct tcp_ctx *c)
{
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < MAX_CONNS; i++)
        if (c->conns[i].used)
            shutdown(c->conns[i].fd, SHUT_RDWR);
    while (c->nconns > 0)
        pthread_cond_wait(&c->conn_cond, &c->lock);
    pthread_mutex_unlock(&c->lock);
}

static int tcp_start(const struct qnot_host *host, const char *opts, void **ctxp)
{
    char ifname[IF_NAMESIZE] = "", group[INET_ADDRSTRLEN] = DEFAULT_GROUP, val[8] = "";
    unsigned long portnum = DEFAULT_PORT, tport = DEFAULT_TPORT;
    struct tcp_ctx *c;
    int rc;
    unsigned char ttl = 1, loop = 0;

    if (!host || host->abi != QNOT_TRANSPORT_ABI || !host->node_name ||
        !valid_name(host->node_name, strlen(host->node_name)) ||
        host->announce_ms == 0 || host->lost_ms <= host->announce_ms)
        return EINVAL;

    if (opts) {
        char *end;
        opt_get(opts, "if", ifname, sizeof ifname);
        opt_get(opts, "group", group, sizeof group);
        if (opt_get(opts, "port", val, sizeof val)) {
            portnum = strtoul(val, &end, 10);
            if (*end || portnum == 0 || portnum > 65535)
                return EINVAL;
        }
        if (opt_get(opts, "tport", val, sizeof val)) {
            tport = strtoul(val, &end, 10);
            if (*end || tport == 0 || tport > 65535)
                return EINVAL;
        }
    }

    c = calloc(1, sizeof *c);
    if (!c)
        return ENOMEM;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    snprintf(c->instance, sizeof c->instance, "%llx",
             (unsigned long long)ts.tv_sec * 1000000000u +
             (unsigned long long)ts.tv_nsec);
    c->host = *host;
    c->sock = c->listen_fd = c->wake[0] = c->wake[1] = -1;
    pthread_mutex_init(&c->event_lock, NULL);
    pthread_mutex_init(&c->lock, NULL);
    for (int i = 0; i < MAX_PEERS; i++) {
        pthread_mutex_init(&c->peers[i].send_lock, NULL);
        c->peers[i].out_fd = -1;
    }
    pthread_cond_init(&c->conn_cond, NULL);
    for (int i = 0; i < MAX_CONNS; i++)
        c->conns[i].fd = -1;

    c->group.sin_family = AF_INET;
    c->group.sin_port = htons((uint16_t)portnum);
    if (inet_pton(AF_INET, group, &c->group.sin_addr) != 1 ||
        !IN_MULTICAST(ntohl(c->group.sin_addr.s_addr))) {
        rc = EINVAL;
        goto fail;
    }

    rc = find_ifaddr(ifname, &c->ifaddr);
    if (rc) {
        host->log(host->arg, 0, "qnot-tcp: no IPv4 interface%s%s",
                  ifname[0] ? " named " : "", ifname);
        goto fail;
    }

    /* TCP listener for messages from peers. */
    rc = open_listener(c, tport);
    if (rc) {
        host->log(host->arg, 0, "qnot-tcp: listen on port %lu: %s", tport, strerror(rc));
        goto fail;
    }
    if (pipe(c->wake) != 0) {
        rc = errno;
        goto fail;
    }
    set_socket_flags(c->wake[0]);
    set_socket_flags(c->wake[1]);

    c->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (c->sock < 0) {
        rc = errno;
        goto fail;
    }
    set_socket_flags(c->sock);

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = c->group.sin_port,
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(c->sock, (struct sockaddr *)&bind_addr, sizeof bind_addr) != 0) {
        rc = errno;
        goto fail;
    }

    struct ip_mreq mreq = { .imr_multiaddr = c->group.sin_addr,
                            .imr_interface = c->ifaddr };
    if (setsockopt(c->sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0 ||
        setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_IF, &c->ifaddr, sizeof c->ifaddr) != 0) {
        rc = errno;
        goto fail;
    }
    setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    /* Do not receive our own announcements. They are also recognised by
     * name and ignored. */
    setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);

    char ifa[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &c->ifaddr, ifa, sizeof ifa);
    host->log(host->arg, 1, "qnot-tcp: %s on %s, group %s:%lu, tcp port %u",
              host->node_name, ifa, group, portnum, (unsigned)ntohs(c->tport));

    rc = pthread_create(&c->accept_thread, NULL, accept_thread, c);
    if (rc)
        goto fail;
    rc = pthread_create(&c->thread, NULL, discovery_thread, c);
    if (rc) {
        atomic_store(&c->stopping, true);
        wake_accept(c);
        pthread_join(c->accept_thread, NULL);
        conns_stop(c);
        goto fail;
    }
    *ctxp = c;
    return 0;

fail:
    ctx_free(c);
    return rc;
}

/* Caller holds p->send_lock. */
static void set_out_fd(struct tcp_ctx *c, struct peer *p, int fd, uint32_t session)
{
    pthread_mutex_lock(&c->lock);
    int old = p->out_fd;
    p->out_fd = fd;
    p->out_session = session;
    pthread_mutex_unlock(&c->lock);
    if (old >= 0)
        close(old);
}

static int tcp_send(void *ctx, const char *peer, const struct iovec *iov, int parts)
{
    struct tcp_ctx *c = ctx;
    size_t len = 0;
    int rc = 0;

    if (parts < 0 || parts > QNOT_PARTS_MAX)
        return EINVAL;
    for (int i = 0; i < parts; i++)
        len += iov[i].iov_len;
    if (len > QNOT_MSG_MAX)
        return EMSGSIZE;

    pthread_mutex_lock(&c->lock);
    struct peer *p = peer ? peer_find(c, peer, false) : NULL;
    bool up = p && p->up;
    uint32_t session = up ? p->session : 0;
    if (up)
        p->senders++;
    pthread_mutex_unlock(&c->lock);
    if (!up)
        return ENOTCONN;

    pthread_mutex_lock(&p->send_lock);
    if (p->out_fd >= 0 && p->out_session != session)
        set_out_fd(c, p, -1, 0);
    if (p->out_fd < 0) {
        pthread_mutex_lock(&c->lock);
        struct in_addr addr = p->in;
        pthread_mutex_unlock(&c->lock);
        int fd = connect_peer(addr, c->tport);
        if (fd < 0) {
            rc = -fd;
        } else {
            char hello[MSG_MAX];
            int n = snprintf(hello, sizeof hello, "%s %s", c->host.node_name,
                             c->instance);
            struct iovec part = { .iov_base = hello, .iov_len = (size_t)n };
            rc = write_frame(fd, FRAME_HELLO, &part, 1, (size_t)n);
            set_out_fd(c, p, fd, session);
            wake_accept(c);             /* it watches the new connection */
        }
    }
    /* The session may have ended while this thread waited or connected. */
    pthread_mutex_lock(&c->lock);
    bool current = p->up && p->session == session;
    p->out_until = now_ms() + FRAME_MS;
    pthread_mutex_unlock(&c->lock);
    if (rc == 0 && current)
        rc = write_frame(p->out_fd, FRAME_DATA, iov, parts, len);
    pthread_mutex_lock(&c->lock);
    p->out_until = 0;
    pthread_mutex_unlock(&c->lock);
    if (rc || !current)
        set_out_fd(c, p, -1, 0);
    pthread_mutex_unlock(&p->send_lock);
    pthread_mutex_lock(&c->lock);
    p->senders--;
    pthread_mutex_unlock(&c->lock);
    if (!current)
        return ENOTCONN;
    if (rc) {
        c->host.log(c->host.arg, 1, "qnot-tcp: send to %s: %s", peer, strerror(rc));
        session_down(c, p, session);
        return ENOTCONN;
    }
    return 0;
}

static void tcp_stop(void *ctx)
{
    struct tcp_ctx *c = ctx;
    if (!c)
        return;
    atomic_store(&c->stopping, true);
    wake_accept(c);
    pthread_join(c->thread, NULL);
    pthread_join(c->accept_thread, NULL);
    conns_stop(c);
    announce(c, "BYE");
    ctx_free(c);
}

__attribute__((visibility("default")))
const struct qnot_transport qnot_transport_entry = {
    .abi   = QNOT_TRANSPORT_ABI,
    .name  = "tcp",
    .start = tcp_start,
    .send  = tcp_send,
    .stop  = tcp_stop,
};
