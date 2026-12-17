/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A computer between two nodes. The nodes use different UDP ports for their
 * announcements, so they do not hear each other. This program passes the
 * announcements on, and each node takes it for the other one. Then it passes
 * on the frames of their connections, and in the mode "change" it changes one
 * block per session:
 *
 *   flip    one bit is different
 *   drop    the block is missing
 *   repeat  it comes twice
 *   swap    it comes after the next one
 *
 * The receiver must end the session. It can notice a missing block only when
 * the next one comes, so the time counts from there.
 *
 * In the last minute it changes nothing, so that programs can look at what they
 * have done. It also counts the blocks that contain a text which the nodes send.
 */
#include "lab_net.h"
#include "qnot_middle.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TPORT     7791
#define GROUP     "239.255.42.1"
#define DATA      2                     /* type of a frame with a block */
#define BLOCK     16384
#define QUIET     60                    /* s without changes at the end */
#define PATIENCE  12                    /* s; a handshake may take 10 */

enum { FLIP, DROP, REPEAT, SWAP, KINDS };
static const char *const g_kind[KINDS] = { "flip", "drop", "repeat", "swap" };

struct frame {
    unsigned char head[8];
    unsigned char data[BLOCK];
    size_t        len;
};

struct side {
    struct in_addr addr;
    uint16_t       port;
    int            udp;
};

static struct side     g_side[2];
static struct in_addr  g_own;
static double          g_until;         /* changes until then, or 0 */
static const char     *g_text;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            g_busy;          /* a connection changes its block */
static unsigned        g_next;          /* kind of the next change */
static int             g_changed[KINDS], g_ended[KINDS];
static int             g_blocks, g_seen;
static double          g_longest, g_unnoticed;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static bool get(int fd, struct frame *f)
{
    uint32_t n;

    if (!lab_read(fd, f->head, sizeof f->head))
        return false;
    memcpy(&n, f->head, 4);
    f->len = ntohl(n);
    return f->len <= sizeof f->data &&
           lab_read(fd, f->data, f->len);
}

static bool put(int fd, const struct frame *f)
{
    unsigned char buf[sizeof f->head + BLOCK];
    size_t len = sizeof f->head + f->len;

    memcpy(buf, f->head, sizeof f->head);
    memcpy(buf + sizeof f->head, f->data, f->len);
    for (size_t at = 0; at < len;) {
        ssize_t n = send(fd, buf + at, len - at, 0);
        if (n <= 0)
            return false;
        at += (size_t)n;
    }
    return true;
}

static bool contains(const struct frame *f, const char *text)
{
    size_t n = strlen(text);

    for (size_t i = 0; i + n <= f->len; i++)
        if (memcmp(f->data + i, text, n) == 0)
            return true;
    return false;
}

struct change {
    unsigned kind;
    int      at;                        /* number of the block */
    bool     mine;                      /* this connection has g_busy */
    bool     done;
    double   made;
    double   known;                     /* when the receiver can notice it */
};

/* One block to the receiver, changed if it is its turn. */
static bool pass(int to, struct frame *f, int number, struct change *c,
                 struct frame *held)
{
    if (c->done) {
        if (!c->known)
            c->known = now();
        bool ok = put(to, f);
        if (ok && held->len) {          /* swap */
            ok = put(to, held);
            held->len = 0;
        }
        return ok;
    }
    if (now() < g_until && !c->mine && number >= c->at && f->len) {
        pthread_mutex_lock(&g_lock);
        if (!g_busy) {
            g_busy = c->mine = true;
            c->kind = g_next++ % KINDS;
            g_changed[c->kind]++;
        }
        pthread_mutex_unlock(&g_lock);
    }
    if (!c->mine)
        return put(to, f);

    c->done = true;
    c->made = now();
    switch (c->kind) {
    case FLIP: {
        /* TLS ignores the version in the header of its first record. */
        size_t skip = f->len > 8 ? 5 : 0;
        f->data[skip + (size_t)rand() % (f->len - skip)] ^=
            (unsigned char)(1 << rand() % 8);
        c->known = now();
        return put(to, f);
    }
    case DROP:
        return true;
    case REPEAT:
        c->known = now();
        return put(to, f) && put(to, f);
    default:
        *held = *f;
        return true;
    }
}

/* A connection of a node carries its blocks to the other one. */
static void *relay(void *arg)
{
    int from = (int)(intptr_t)arg, number = 0;
    struct sockaddr_in peer;
    socklen_t plen = sizeof peer;
    struct frame *f = malloc(sizeof *f), *held = calloc(1, sizeof *held);
    /* Every fourth change is in the greeting or the handshake. */
    struct change c = { .at = rand() % 4 ? 5 + rand() % 60 : rand() % 4 };
    int to = lab_socket();

    if (!f || !held || to < 0 ||
        getpeername(from, (struct sockaddr *)&peer, &plen) != 0)
        goto end;
    peer.sin_addr = g_side[peer.sin_addr.s_addr == g_side[0].addr.s_addr].addr;
    peer.sin_port = htons(TPORT);
    if (connect(to, (struct sockaddr *)&peer, sizeof peer) != 0)
        goto end;

    struct pollfd p[2] = { { .fd = from, .events = POLLIN },
                           { .fd = to, .events = POLLIN } };
    for (;;) {
        if (c.known && now() - c.known > PATIENCE)
            break;
        if (poll(p, 2, 200) < 0 || p[1].revents)
            break;                      /* nobody sends in this direction */
        if (!p[0].revents)
            continue;
        if (!get(from, f))
            break;
        uint16_t type;
        memcpy(&type, f->head + 4, 2);
        if (ntohs(type) != DATA) {      /* HELLO: now with our address */
            char text[160] = "", hello[160];
            uint32_t n;
            memcpy(text, f->data, f->len < sizeof text ? f->len : sizeof text - 1);
            f->len = (uint32_t)strlen(lab_hello(text, g_own, hello, sizeof hello));
            memcpy(f->data, hello, f->len);
            n = htonl(f->len);
            memcpy(f->head, &n, 4);
            if (!put(to, f))
                break;
            continue;
        }
        bool seen = contains(f, g_text);
        pthread_mutex_lock(&g_lock);
        g_blocks++;
        g_seen += seen;
        pthread_mutex_unlock(&g_lock);
        if (!pass(to, f, number++, &c, held))
            break;
    }
end:
    if (c.mine) {
        double t = c.known ? now() - c.known : 0;
        double hidden = c.made ? (c.known ? c.known : now()) - c.made : 0;
        pthread_mutex_lock(&g_lock);
        if (t <= PATIENCE)
            g_ended[c.kind]++;
        if (t > g_longest)
            g_longest = t;
        if (hidden > g_unnoticed)
            g_unnoticed = hidden;
        g_busy = false;
        pthread_mutex_unlock(&g_lock);
    }
    if (to >= 0)
        close(to);
    close(from);
    free(f);
    free(held);
    return NULL;
}

static int udp_socket(uint16_t port)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(port) };
    struct ip_mreq mreq = { .imr_interface = g_own };
    unsigned char ttl = 1;
    int one = 1, fd = socket(AF_INET, SOCK_DGRAM, 0);

    inet_pton(AF_INET, GROUP, &mreq.imr_multiaddr);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&any, sizeof any) != 0 ||
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0 ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &g_own, sizeof g_own) != 0 ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0)
        return -1;
    return fd;
}

static void announcement(int i)
{
    char text[512], msg[512];
    struct sockaddr_in from;
    socklen_t flen = sizeof from;
    ssize_t n = recvfrom(g_side[i].udp, text, sizeof text - 1, 0,
                         (struct sockaddr *)&from, &flen);

    if (n <= 0 || from.sin_addr.s_addr != g_side[i].addr.s_addr)
        return;                         /* our own */
    struct sockaddr_in to = { .sin_family = AF_INET,
                              .sin_port = htons(g_side[!i].port) };
    inet_pton(AF_INET, GROUP, &to.sin_addr);
    text[n] = '\0';
    lab_announcement(text, g_own, msg, sizeof msg);
    (void)sendto(g_side[!i].udp, msg, strlen(msg), 0, (struct sockaddr *)&to,
                 sizeof to);
}

int cmd_middle(char **argv)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(TPORT) };
    int one = 1, lfd = lab_socket();

    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)time(NULL));
    inet_pton(AF_INET, argv[0], &g_own);
    for (int i = 0; i < 2; i++) {
        inet_pton(AF_INET, argv[1 + 2 * i], &g_side[i].addr);
        g_side[i].port = (uint16_t)atoi(argv[2 + 2 * i]);
        g_side[i].udp = udp_socket(g_side[i].port);
    }
    bool change = strcmp(argv[5], "change") == 0;
    double end = now() + atoi(argv[6]);
    g_until = change ? end - QUIET : 0;
    g_text = argv[7];
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(lfd, (struct sockaddr *)&any, sizeof any) != 0 || listen(lfd, 16) != 0 ||
        g_side[0].udp < 0 || g_side[1].udp < 0) {
        printf("FAIL: middle: no sockets\n");
        return 1;
    }
    struct pollfd p[3] = { { .fd = g_side[0].udp, .events = POLLIN },
                           { .fd = g_side[1].udp, .events = POLLIN },
                           { .fd = lfd, .events = POLLIN } };
    while (now() < end) {
        if (poll(p, 3, 200) <= 0)
            continue;
        for (int i = 0; i < 2; i++)
            if (p[i].revents)
                announcement(i);
        if (p[2].revents) {
            int fd = accept(lfd, NULL, NULL);
            pthread_t th;
            if (fd < 0)
                continue;
            if (pthread_create(&th, NULL, relay, (void *)(intptr_t)fd) == 0)
                pthread_detach(th);
            else
                close(fd);
        }
    }

    /* A change that has just been made is not judged. */
    bool bad = false;
    pthread_mutex_lock(&g_lock);
    for (int k = 0; change && k < KINDS; k++) {
        int open = g_changed[k] - g_ended[k];
        bool ok = g_ended[k] > 0 &&
                  open <= (g_busy && k == (int)((g_next - 1) % KINDS));
        printf("%s: middle: %s: %d sessions, %d ended\n", ok ? "pass" : "FAIL",
               g_kind[k], g_changed[k], g_ended[k]);
        bad |= !ok;
    }
    printf("middle: longest %.1f s, and %.1f s until the next block came\n",
           g_longest, g_unnoticed);
    printf("middle: %d blocks, %d with the text\n", g_blocks, g_seen);
    pthread_mutex_unlock(&g_lock);
    return bad;
}
