/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The common part of the transport modules over IP, see ip.h.
 *
 *   discovery: UDP multicast announcements, on each link;
 *   blocks:    TCP or SCTP. Each node listens on one port; send() opens one
 *              outgoing connection per peer and keeps it. A peer's blocks
 *              therefore arrive on the connection it opened to us, in order.
 *
 * Options (comma-separated, all optional):
 *   if=<name>[+<name>]  interfaces to use (default: first non-loopback IPv4).
 *                       Two only if the protocol has links
 *   group=<a.b.c.d>     multicast group   (default 239.255.42.1)
 *   port=<n>            UDP port          (default 7790)
 *   tport=<n>           port for blocks   (default 7791, the same on every node)
 *   sndbuf=<n>          bytes on the way to a peer (default: see ip_proto)
 *
 * Announcement datagram, plain text, one line:
 *   "<word> HELLO <name> <instance>[ <address>...]\n"  sent every announce_ms
 *   "<word> BYE <name> <instance>[ <address>...]\n"    sent once by stop()
 *
 * The instance is different each time the module is started: a peer that
 * restarted before it was missed is reported as lost and then as up. In a
 * trusted session, BYE and a changed instance or address are ignored, because
 * anybody can send them, and each block that qnotd accepts counts like a HELLO;
 * see ip_trust(). The
 * addresses are there if the protocol has links. They do not change during a
 * session, and the sender of a HELLO must have one of them.
 *
 * Frames: an 8-byte header in network byte order, then the payload.
 *   uint32 length, uint16 type, uint16 zero
 *   type 1 HELLO: payload is "<name> <instance>[ <address>...]" of the sender,
 *                 first frame on a connection
 *   type 2 DATA:  payload is one block
 */
#include "ip.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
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
#define MSG_MAX       192              /* announcement datagram */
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
 * If a block to or from it may have been lost, the session is over, whatever
 * the reason: session_down() closes all connections with the peer, which makes
 * the peer end its session too. Otherwise one node could wait for a reply that
 * the other one has dropped.
 *
 * A peer that is down keeps its slot until another one needs it, see
 * peer_evict(). session is never reset: a thread that kept a pointer to the
 * slot compares it, and so finds that its session is over. Protected by
 * ip_ctx.lock; out_fd and out_session change only in ip_send(), or when the
 * slot is evicted.
 */
struct peer {
    bool            used;
    bool            up;
    char            name[QNOT_NAME_MAX + 1];
    char            instance[INSTANCE_MAX + 1];
    char            ended[INSTANCE_MAX + 1];  /* stopped or replaced */
    uint64_t        ended_ms;                 /* when */
    struct addrs    addrs;
    uint64_t        last_ms;
    uint32_t        session;          /* counts the sessions, from 1 */
    bool            trusted;          /* this session, see ip_trust() */
    bool            sending;          /* in ip_send() */
    int             out_fd;           /* -1 when not connected */
    uint32_t        out_session;      /* the session out_fd belongs to */
    uint64_t        out_until;        /* see expire_frames() */
};

/*
 * An incoming connection, with a thread that reads it. So a peer that sends
 * slowly, or stops in the middle of a frame, does not delay the others.
 * Protected by ip_ctx.lock; fd and peer change only in the thread itself.
 */
struct conn {
    struct ip_ctx *ctx;
    bool         used;
    int          fd;
    struct peer *peer;                /* NULL until its HELLO */
    bool         dead;                /* from a session that is over */
    bool         busy;                /* in host.block() */
    uint64_t     until;               /* see expire_frames() */
    unsigned char *buf;               /* of the thread; grows up to QNOT_BLOCK_MAX */
    size_t       size;
};

struct ip_ctx {
    struct qnot_host host;
    int              sock;
    struct addrs     own;              /* addresses of this node */
    struct sockaddr_in group;
    pthread_t        thread;           /* discovery */
    atomic_bool      stopping;
    char             instance[INSTANCE_MAX + 1];  /* this start of qnotd */
    pthread_mutex_t  event_lock;       /* taken before lock; makes peer_up and
                                        * peer_down calls follow the state */
    pthread_mutex_t  lock;             /* peer and connection tables */
    struct peer      peers[MAX_PEERS];

    int              listen_fd;
    uint16_t         tport;            /* port for blocks, network byte order */
    int              sndbuf;
    int              wake[2];          /* pipe: wakes the accept thread */
    pthread_t        accept_thread;
    struct conn      conns[MAX_CONNS];
    int              nconns;           /* used ones */
    pthread_cond_t   conn_cond;        /* a block() returned, a thread ended */
};

#define LOG(c, level, fmt, ...) \
    (c)->host.log((c)->host.arg, level, "%s: " fmt, ip_proto.module, __VA_ARGS__)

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
bool opt_get(const char *opts, const char *key, char *out, size_t outsz)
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

/* The addresses of the interfaces "a" or "a+b"; with "", of the first one. */
static int find_links(struct ip_ctx *c, char *ifs)
{
    char *save = NULL, *name = strtok_r(ifs, "+", &save);

    do {
        if (c->own.n == ip_proto.links) {
            LOG(c, 0, "at most %d interface%s", ip_proto.links,
                ip_proto.links > 1 ? "s" : "");
            return EINVAL;
        }
        int rc = find_ifaddr(name ? name : "", &c->own.in[c->own.n]);
        if (rc) {
            LOG(c, 0, "no IPv4 interface%s%s", name ? " named " : "",
                name ? name : "");
            return rc;
        }
        for (int i = 0; i < c->own.n; i++)
            if (c->own.in[i].s_addr == c->own.in[c->own.n].s_addr) {
                LOG(c, 0, "twice the same interface: %s", name);
                return EINVAL;
            }
        c->own.n++;
    } while (name && (name = strtok_r(NULL, "+", &save)) != NULL);
    return 0;
}

static bool addrs_equal(const struct addrs *a, const struct addrs *b)
{
    return a->n == b->n && memcmp(a->in, b->in, (size_t)a->n * sizeof a->in[0]) == 0;
}

/* "10.0.0.1", or "10.0.0.1+10.0.1.1". Returns out. */
static const char *addrs_text(const struct addrs *a, char *out, size_t size)
{
    size_t n = 0;

    out[0] = '\0';
    for (int i = 0; i < a->n; i++) {
        char text[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &a->in[i], text, sizeof text);
        n += (size_t)snprintf(out + n, size - n, "%s%s", i ? "+" : "", text);
    }
    return out;
}

/* "<name> <instance>", with the addresses if the protocol has links. Returns the
 * length. */
static size_t hello_text(const struct ip_ctx *c, char *out, size_t size)
{
    int n = snprintf(out, size, "%s %s", c->host.node_name, c->instance);

    for (int i = 0; ip_proto.links > 1 && i < c->own.n; i++) {
        char text[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &c->own.in[i], text, sizeof text);
        n += snprintf(out + n, size - (size_t)n, " %s", text);
    }
    return (size_t)n;
}

/* Only one thread at a time: the socket has one interface for sending. */
static void announce(struct ip_ctx *c, const char *verb)
{
    char hello[MSG_MAX - 32], msg[MSG_MAX];

    hello_text(c, hello, sizeof hello);
    int n = snprintf(msg, sizeof msg, "%s %s %s\n", ip_proto.word, verb, hello);
    for (int i = 0; i < c->own.n; i++)
        if (setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_IF, &c->own.in[i],
                       sizeof c->own.in[i]) != 0 ||
            sendto(c->sock, msg, (size_t)n, 0,
                   (struct sockaddr *)&c->group, sizeof c->group) < 0)
            LOG(c, 2, "announce: %s", strerror(errno));
}

/* The slot of the peer that is down for the longest time and that no thread
 * uses, emptied, or NULL. Caller holds c->lock. */
static struct peer *peer_evict(struct ip_ctx *c)
{
    struct peer *old = NULL;

    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        bool busy = p->up || p->sending;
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
static struct peer *peer_find(struct ip_ctx *c, const char *name, bool create)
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
    /* session and out_fd were set up in ip_start() for every slot. */
    freeslot->used = true;
    freeslot->up = false;
    snprintf(freeslot->name, sizeof freeslot->name, "%s", name);
    return freeslot;
}

static void wake_accept(struct ip_ctx *c)
{
    (void)!write(c->wake[1], "x", 1);
}

/* End a session and report it. Caller holds event_lock. */
static void session_down_locked(struct ip_ctx *c, struct peer *p)
{
    pthread_mutex_lock(&c->lock);
    bool was_up = p->up;
    if (was_up) {
        p->up = false;
        p->trusted = false;
        p->session++;
        /* cut() also ends a send() that is blocked. The sockets are
         * closed by the next sender and by the thread of the connection. */
        if (p->out_fd >= 0)
            ip_proto.cut(p->out_fd, p->sending);
        for (int i = 0; i < MAX_CONNS; i++) {
            struct conn *k = &c->conns[i];
            if (k->used && k->peer == p && !k->dead) {
                k->dead = true;
                ip_proto.cut(k->fd, false);
            }
        }
        /* No block of this session after peer_down(). */
        for (int i = 0; i < MAX_CONNS; i++)
            while (c->conns[i].busy && c->conns[i].peer == p)
                pthread_cond_wait(&c->conn_cond, &c->lock);
    }
    pthread_mutex_unlock(&c->lock);
    if (was_up)
        c->host.peer_down(c->host.arg, p->name);
}

/* The same, if this session is still the current one. */
static void session_down(struct ip_ctx *c, struct peer *p, uint32_t session)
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
static bool heard(struct ip_ctx *c, const char *name, const char *inst,
                  const struct addrs *from, struct conn *conn)
{
    pthread_mutex_lock(&c->event_lock);
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer_find(c, name, true);
    if (!p) {
        pthread_mutex_unlock(&c->lock);
        pthread_mutex_unlock(&c->event_lock);
        LOG(c, 0, "peer table full, ignoring %s", name);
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
                          !addrs_equal(&p->addrs, from));
    /* A peer opens one connection per session: with a second one, it has
     * started a new session. */
    for (int i = 0; conn && i < MAX_CONNS; i++)
        if (c->conns[i].used && c->conns[i].peer == p && !c->conns[i].dead)
            over = true;
    /* Anybody can send that. The peer of a trusted session that really
     * restarted or moved is lost when its old connections end, or after
     * lost_ms without a block of it. */
    if (over && p->trusted) {
        pthread_mutex_unlock(&c->lock);
        pthread_mutex_unlock(&c->event_lock);
        return false;
    }
    if (p->instance[0] && strcmp(p->instance, inst) != 0)
        instance_ended(p);
    pthread_mutex_unlock(&c->lock);

    if (over)
        session_down_locked(c, p);

    pthread_mutex_lock(&c->lock);
    bool was_up = p->up;
    snprintf(p->instance, sizeof p->instance, "%s", inst);
    p->addrs = *from;
    /* Anybody can send a HELLO, also for a peer whose power has failed: in a
     * trusted session only blocks of the peer show that it lives. */
    if (!p->trusted)
        p->last_ms = now_ms();
    p->up = true;
    if (conn)
        conn->peer = p;
    uint32_t session = p->session;
    pthread_mutex_unlock(&c->lock);
    char addr[LINKS_MAX * INET_ADDRSTRLEN];
    bool ok = was_up || c->host.peer_up(c->host.arg, p->name,
                                        addrs_text(from, addr, sizeof addr), session);
    if (!ok)
        session_down_locked(c, p);
    pthread_mutex_unlock(&c->event_lock);
    return ok;
}

/* Split "<name> <instance>", with an optional newline. from has the address of
 * the sender; with links, it gets those of the list. */
static bool parse_hello(char *s, char **name, char **inst, struct addrs *from)
{
    char *save = NULL, *text;
    *name = strtok_r(s, " \n", &save);
    *inst = strtok_r(NULL, " \n", &save);
    if (!*name || !*inst || !valid_name(*name, strlen(*name)) ||
        strlen(*inst) > INSTANCE_MAX)
        return false;
    if (ip_proto.links == 1)
        return true;
    struct in_addr sender = from->in[0];
    bool listed = false;
    for (from->n = 0; (text = strtok_r(NULL, " \n", &save)) != NULL; from->n++) {
        struct in_addr in;
        if (from->n == ip_proto.links || inet_pton(AF_INET, text, &in) != 1)
            return false;
        from->in[from->n] = in;
        listed = listed || in.s_addr == sender.s_addr;
    }
    return listed;
}

static void handle_datagram(struct ip_ctx *c, char *buf, size_t len,
                            const struct sockaddr_in *from)
{
    struct addrs addrs = { .n = 1, .in = { from->sin_addr } };
    size_t word = strlen(ip_proto.word);
    char *name, *inst;

    buf[len] = '\0';
    if (strncmp(buf, ip_proto.word, word) != 0)
        return;
    buf += word;
    bool hello = strncmp(buf, " HELLO ", 7) == 0;
    if (!hello && strncmp(buf, " BYE ", 5) != 0)
        return;
    if (!parse_hello(buf + (hello ? 7 : 5), &name, &inst, &addrs) ||
        strcmp(name, c->host.node_name) == 0)   /* our own announcement */
        return;
    if (hello) {
        (void)heard(c, name, inst, &addrs, NULL);
        return;
    }
    pthread_mutex_lock(&c->event_lock);
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer_find(c, name, false);
    /* A delayed BYE of an earlier instance does not concern the current one.
     * Neither does any BYE in a trusted session: the peer that stops ends its
     * connections, too. */
    bool current = p && strcmp(p->instance, inst) == 0 && !p->trusted;
    if (current)
        instance_ended(p);
    pthread_mutex_unlock(&c->lock);
    if (current)
        session_down_locked(c, p);
    pthread_mutex_unlock(&c->event_lock);
}

static void expire_peers(struct ip_ctx *c, uint64_t now)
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
 * End the connections on which a frame takes too long: cut() wakes the
 * thread that sends or receives it. All timeouts are here: do not set
 * SO_SNDTIMEO or SO_RCVTIMEO on these sockets.
 */
static void expire_frames(struct ip_ctx *c, uint64_t now)
{
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        if (p->out_until && now > p->out_until && p->out_fd >= 0)
            ip_proto.cut(p->out_fd, true);
    }
    for (int i = 0; i < MAX_CONNS; i++) {
        struct conn *k = &c->conns[i];
        if (k->used && k->until && now > k->until)
            ip_proto.cut(k->fd, false);
    }
    pthread_mutex_unlock(&c->lock);
}

static void *discovery_thread(void *arg)
{
    struct ip_ctx *c = arg;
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
/* Frames                                                              */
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
void set_socket_flags(int fd)
{
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

/* Wait for the end of a connect() that does not block. */
int wait_connected(int fd, int ms)
{
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    int rc = 0, n = poll(&pfd, 1, ms);
    socklen_t sl = sizeof rc;

    if (n == 0)
        return ETIMEDOUT;
    if (n < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &rc, &sl) != 0)
        return errno;
    return rc;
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

/* Pass a block on, unless the session is over. */
static bool conn_deliver(struct conn *k, size_t len)
{
    struct ip_ctx *c = k->ctx;

    pthread_mutex_lock(&c->lock);
    bool ok = !k->dead;
    k->busy = ok;
    pthread_mutex_unlock(&c->lock);
    if (!ok)
        return false;
    ok = c->host.block(c->host.arg, k->peer->name, k->buf, len);
    pthread_mutex_lock(&c->lock);
    k->busy = false;
    /* qnotd accepted it: in a trusted session, a sign of life of the peer that
     * only the peer can give. So the session goes on without announcements. */
    if (ok && !k->dead && k->peer->trusted)
        k->peer->last_ms = now_ms();
    if (k->dead)
        pthread_cond_broadcast(&c->conn_cond);
    pthread_mutex_unlock(&c->lock);
    if (!ok)
        LOG(c, 2, "block of %s refused",
                    k->peer->name);         /* qnotd has logged why */
    return ok;
}

/* Read and handle one frame. Returns false if the connection is to be closed.
 * A frame that has started must arrive in full within FRAME_MS, and so must
 * the HELLO after the connection was accepted. */
static bool conn_read(struct conn *k)
{
    struct ip_ctx *c = k->ctx;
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
                            : type != FRAME_DATA || !k->peer || len > QNOT_BLOCK_MAX)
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
    if (getpeername(k->fd, (struct sockaddr *)&from, &fromlen) != 0)
        return false;
    struct addrs addrs = { .n = 1, .in = { from.sin_addr } };
    return parse_hello(text, &name, &inst, &addrs) && heard(c, name, inst, &addrs, k);
}

static void *conn_thread(void *arg)
{
    struct conn *k = arg;
    struct ip_ctx *c = k->ctx;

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
    pthread_mutex_unlock(&c->lock);     /* ip_stop() may free c now */
    return NULL;
}

/* Nothing is ever received on an outgoing connection: if it is readable, the
 * peer closed it. */
static void check_out_fd(struct ip_ctx *c, struct peer *p, int fd)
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

static void accept_one(struct ip_ctx *c)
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
        LOG(c, 0, "connection refused: %s", strerror(rc));
        close(fd);
    }
}

/* Accepts connections and watches the outgoing ones. */
static void *accept_thread(void *arg)
{
    struct ip_ctx *c = arg;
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

static void ctx_free(struct ip_ctx *c)
{
    if (c->sock >= 0)
        close(c->sock);
    if (c->listen_fd >= 0)
        close(c->listen_fd);
    if (c->wake[0] >= 0)
        close(c->wake[0]);
    if (c->wake[1] >= 0)
        close(c->wake[1]);
    for (int i = 0; i < MAX_PEERS; i++)
        if (c->peers[i].out_fd >= 0)
            close(c->peers[i].out_fd);
    pthread_mutex_destroy(&c->event_lock);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->conn_cond);
    free(c);
}

/* End the threads of the connections. accept_thread has ended. */
static void conns_stop(struct ip_ctx *c)
{
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < MAX_CONNS; i++)
        if (c->conns[i].used)
            ip_proto.cut(c->conns[i].fd, false);
    while (c->nconns > 0)
        pthread_cond_wait(&c->conn_cond, &c->lock);
    pthread_mutex_unlock(&c->lock);
}

int ip_start(const struct qnot_host *host, const char *opts, void **ctxp)
{
    char ifs[LINKS_MAX * IF_NAMESIZE] = "", group[INET_ADDRSTRLEN] = DEFAULT_GROUP;
    char val[12] = "";
    unsigned long portnum = DEFAULT_PORT, tport = DEFAULT_TPORT, sndbuf = ip_proto.sndbuf;
    struct ip_ctx *c;
    int rc;
    unsigned char ttl = 1, loop = 0;

    if (!host || host->abi != QNOT_TRANSPORT_ABI || !host->node_name ||
        !valid_name(host->node_name, strlen(host->node_name)) ||
        host->announce_ms == 0 || host->lost_ms <= host->announce_ms)
        return EINVAL;

    if (opts) {
        char *end;
        opt_get(opts, "if", ifs, sizeof ifs);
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
        if (opt_get(opts, "sndbuf", val, sizeof val)) {
            sndbuf = strtoul(val, &end, 10);
            if (*end || sndbuf < ip_proto.sndbuf_min || sndbuf > 1u << 30)
                return EINVAL;
        }
    }
    if (ip_proto.options && !ip_proto.options(host, opts))
        return EINVAL;

    c = calloc(1, sizeof *c);
    if (!c)
        return ENOMEM;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    snprintf(c->instance, sizeof c->instance, "%llx",
             (unsigned long long)ts.tv_sec * 1000000000u +
             (unsigned long long)ts.tv_nsec);
    c->host = *host;
    c->sndbuf = (int)sndbuf;
    c->sock = c->listen_fd = c->wake[0] = c->wake[1] = -1;
    pthread_mutex_init(&c->event_lock, NULL);
    pthread_mutex_init(&c->lock, NULL);
    for (int i = 0; i < MAX_PEERS; i++) {
        c->peers[i].session = 1;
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

    rc = find_links(c, ifs);
    if (rc)
        goto fail;

    /* Listener for blocks from peers. */
    c->tport = htons((uint16_t)tport);
    c->listen_fd = ip_proto.listen(&c->own, c->tport);
    if (c->listen_fd < 0) {
        rc = -c->listen_fd;
        LOG(c, 0, "listen on port %lu: %s", tport, strerror(rc));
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

    for (int i = 0; i < c->own.n; i++) {
        struct ip_mreq mreq = { .imr_multiaddr = c->group.sin_addr,
                                .imr_interface = c->own.in[i] };
        if (setsockopt(c->sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                       sizeof mreq) != 0) {
            rc = errno;
            goto fail;
        }
    }
    setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    /* Do not receive our own announcements. They are also recognised by
     * name and ignored. */
    setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);

    char own[LINKS_MAX * INET_ADDRSTRLEN];
    LOG(c, 1, "%s on %s, group %s:%lu, %s port %u", host->node_name,
        addrs_text(&c->own, own, sizeof own), group, portnum, ip_proto.label,
        (unsigned)ntohs(c->tport));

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

/* Only for ip_send(). */
static void set_out_fd(struct ip_ctx *c, struct peer *p, int fd, uint32_t session)
{
    pthread_mutex_lock(&c->lock);
    int old = p->out_fd;
    p->out_fd = fd;
    p->out_session = session;
    pthread_mutex_unlock(&c->lock);
    if (old >= 0)
        close(old);
}

int ip_send(void *ctx, const char *peer, uint32_t session, unsigned prio,
            const struct iovec *iov, int parts)
{
    struct ip_ctx *c = ctx;
    size_t len = 0;
    int rc = 0;

    (void)prio;
    if (parts < 0 || parts > QNOT_PARTS_MAX)
        return EINVAL;
    for (int i = 0; i < parts; i++)
        len += iov[i].iov_len;
    if (len > QNOT_BLOCK_MAX)
        return EMSGSIZE;

    pthread_mutex_lock(&c->lock);
    struct peer *p = peer ? peer_find(c, peer, false) : NULL;
    bool up = p && p->up && p->session == session;
    if (up)
        p->sending = true;
    pthread_mutex_unlock(&c->lock);
    if (!up)
        return ENOTCONN;

    if (p->out_fd >= 0 && p->out_session != session)
        set_out_fd(c, p, -1, 0);
    if (p->out_fd < 0) {
        pthread_mutex_lock(&c->lock);
        struct addrs addrs = p->addrs;
        pthread_mutex_unlock(&c->lock);
        int fd = ip_proto.connect(&c->own, &addrs, c->tport, c->sndbuf, CONNECT_MS);
        if (fd < 0) {
            rc = -fd;
        } else {
            char hello[MSG_MAX];
            size_t n = hello_text(c, hello, sizeof hello);
            struct iovec part = { .iov_base = hello, .iov_len = n };
            rc = write_frame(fd, FRAME_HELLO, &part, 1, n);
            set_out_fd(c, p, fd, session);
            wake_accept(c);             /* it watches the new connection */
        }
    }
    /* The session may have ended while this thread connected. */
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
    pthread_mutex_lock(&c->lock);
    p->sending = false;
    pthread_mutex_unlock(&c->lock);
    if (!current)
        return ENOTCONN;
    if (rc) {
        LOG(c, 1, "send to %s: %s", peer, strerror(rc));
        session_down(c, p, session);
        return ENOTCONN;
    }
    return 0;
}

void ip_end(void *ctx, const char *peer, uint32_t session)
{
    struct ip_ctx *c = ctx;
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer ? peer_find(c, peer, false) : NULL;
    pthread_mutex_unlock(&c->lock);
    if (p)
        session_down(c, p, session);
}

void ip_trust(void *ctx, const char *peer, uint32_t session)
{
    struct ip_ctx *c = ctx;
    pthread_mutex_lock(&c->lock);
    struct peer *p = peer_find(c, peer, false);
    if (p && p->up && p->session == session) {
        p->trusted = true;
        p->last_ms = now_ms();          /* the handshake came from the peer */
    }
    pthread_mutex_unlock(&c->lock);
}

void ip_stop(void *ctx)
{
    struct ip_ctx *c = ctx;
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
