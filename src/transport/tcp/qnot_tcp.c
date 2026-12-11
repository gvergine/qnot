/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-tcp: transport module over IP.
 *
 *   discovery: UDP multicast announcements (this file);
 *   messages:  TCP connections per peer (not implemented yet: send()
 *              returns ENOSYS).
 *
 * Options (comma-separated, all optional):
 *   if=<name>       interface to use (default: first non-loopback IPv4)
 *   group=<a.b.c.d> multicast group  (default 239.255.42.1)
 *   port=<n>        UDP port         (default 7790)
 *
 * Announcement datagram, plain text, one line:
 *   "QNOT1 HELLO <name>\n"   sent every announce_ms
 *   "QNOT1 BYE <name>\n"     sent once by stop()
 */
#include <qnot/transport.h>

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_GROUP "239.255.42.1"
#define DEFAULT_PORT  7790
#define MAX_PEERS     64
#define MSG_MAX       128

struct peer {
    bool     used;
    bool     up;
    char     name[QNOT_NAME_MAX + 1];
    char     addr[INET_ADDRSTRLEN];
    uint64_t last_ms;
};

struct tcp_ctx {
    struct qnot_host host;
    int              sock;
    struct in_addr   ifaddr;
    struct sockaddr_in group;
    pthread_t        thread;
    atomic_bool      stopping;
    struct peer      peers[MAX_PEERS];   /* only touched by the thread */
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
    int n = snprintf(msg, sizeof msg, "QNOT1 %s %s\n", verb, c->host.node_name);
    if (n <= 0 || (size_t)n >= sizeof msg)
        return;
    if (sendto(c->sock, msg, (size_t)n, 0,
               (struct sockaddr *)&c->group, sizeof c->group) < 0)
        c->host.log(c->host.arg, 2, "qnot-tcp: announce: %s", strerror(errno));
}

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
    if (!create || !freeslot)
        return NULL;
    memset(freeslot, 0, sizeof *freeslot);
    freeslot->used = true;
    snprintf(freeslot->name, sizeof freeslot->name, "%s", name);
    return freeslot;
}

static void handle_datagram(struct tcp_ctx *c, char *buf, size_t len,
                            const struct sockaddr_in *from, uint64_t now)
{
    char *verb, *name, *save = NULL;

    buf[len] = '\0';
    if (strncmp(buf, "QNOT1 ", 6) != 0)
        return;
    verb = strtok_r(buf + 6, " \n", &save);
    name = strtok_r(NULL, " \n", &save);
    if (!verb || !name || !valid_name(name, strlen(name)))
        return;
    if (strcmp(name, c->host.node_name) == 0)
        return;                                 /* our own announcement */

    if (strcmp(verb, "HELLO") == 0) {
        struct peer *p = peer_find(c, name, true);
        if (!p) {
            c->host.log(c->host.arg, 0, "qnot-tcp: peer table full, ignoring %s", name);
            return;
        }
        p->last_ms = now;
        inet_ntop(AF_INET, &from->sin_addr, p->addr, sizeof p->addr);
        if (!p->up) {
            p->up = true;
            c->host.peer_up(c->host.arg, p->name, p->addr);
        }
    } else if (strcmp(verb, "BYE") == 0) {
        struct peer *p = peer_find(c, name, false);
        if (p && p->up) {
            p->up = false;
            c->host.peer_down(c->host.arg, p->name);
        }
    }
}

static void expire_peers(struct tcp_ctx *c, uint64_t now)
{
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &c->peers[i];
        if (p->used && p->up && now - p->last_ms > c->host.lost_ms) {
            p->up = false;
            c->host.peer_down(c->host.arg, p->name);
        }
    }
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
                handle_datagram(c, buf, (size_t)len, &from, now_ms());
        }
        expire_peers(c, now_ms());
    }
    return NULL;
}

static int tcp_start(const struct qnot_host *host, const char *opts, void **ctxp)
{
    char ifname[IF_NAMESIZE] = "", group[INET_ADDRSTRLEN] = DEFAULT_GROUP, port[8] = "";
    unsigned long portnum = DEFAULT_PORT;
    struct tcp_ctx *c;
    int rc, one = 1;
    unsigned char ttl = 1, loop = 1;

    if (!host || host->abi != QNOT_TRANSPORT_ABI || !host->node_name ||
        !valid_name(host->node_name, strlen(host->node_name)) ||
        host->announce_ms == 0 || host->lost_ms <= host->announce_ms)
        return EINVAL;

    if (opts) {
        opt_get(opts, "if", ifname, sizeof ifname);
        opt_get(opts, "group", group, sizeof group);
        if (opt_get(opts, "port", port, sizeof port)) {
            char *end;
            portnum = strtoul(port, &end, 10);
            if (*end || portnum == 0 || portnum > 65535)
                return EINVAL;
        }
    }

    c = calloc(1, sizeof *c);
    if (!c)
        return ENOMEM;
    c->host = *host;
    c->sock = -1;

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

    c->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (c->sock < 0) {
        rc = errno;
        goto fail;
    }
    setsockopt(c->sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(c->sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif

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
    /* Loopback on, so several nodes on one host (tests) hear each other.
     * Our own announcements are recognised by name and ignored. */
    setsockopt(c->sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);

    char ifa[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &c->ifaddr, ifa, sizeof ifa);
    host->log(host->arg, 1, "qnot-tcp: %s on %s, group %s:%lu", host->node_name,
              ifa, group, portnum);

    rc = pthread_create(&c->thread, NULL, discovery_thread, c);
    if (rc)
        goto fail;

    *ctxp = c;
    return 0;

fail:
    if (c->sock >= 0)
        close(c->sock);
    free(c);
    return rc;
}

static int tcp_send(void *ctx, const char *peer, const void *buf, size_t len)
{
    (void)ctx; (void)peer; (void)buf; (void)len;
    return ENOSYS;
}

static void tcp_stop(void *ctx)
{
    struct tcp_ctx *c = ctx;
    if (!c)
        return;
    atomic_store(&c->stopping, true);
    pthread_join(c->thread, NULL);
    announce(c, "BYE");
    close(c->sock);
    free(c);
}

__attribute__((visibility("default")))
const struct qnot_transport qnot_transport_entry = {
    .abi   = QNOT_TRANSPORT_ABI,
    .name  = "tcp",
    .start = tcp_start,
    .send  = tcp_send,
    .stop  = tcp_stop,
};
