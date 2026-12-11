/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host test for the discovery part of qnot-tcp.so.
 *
 * Loads the module like qnotd does, starts two nodes on the loopback
 * interface and checks that they find each other, that a stopped node
 * says goodbye, that a silent node expires, and that malformed
 * announcements are ignored.
 *
 * usage: test_discovery <path to qnot-tcp.so>
 */
#include <qnot/transport.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define OPTS  "if=lo,group=239.255.42.77,port=17790"
#define GROUP "239.255.42.77"
#define PORT  17790

struct node {
    const char     *name;
    pthread_mutex_t lock;
    char            up[16][QNOT_NAME_MAX + 1];  /* currently up peers */
    int             nup;
    int             events;
};

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                   fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void on_up(void *arg, const char *name, const char *addr)
{
    struct node *n = arg;
    (void)addr;
    pthread_mutex_lock(&n->lock);
    if (n->nup < 16)
        snprintf(n->up[n->nup++], QNOT_NAME_MAX + 1, "%s", name);
    n->events++;
    pthread_mutex_unlock(&n->lock);
}

static void on_down(void *arg, const char *name)
{
    struct node *n = arg;
    pthread_mutex_lock(&n->lock);
    for (int i = 0; i < n->nup; i++) {
        if (strcmp(n->up[i], name) == 0) {
            memmove(n->up[i], n->up[i + 1], (size_t)(n->nup - i - 1) * sizeof n->up[0]);
            n->nup--;
            break;
        }
    }
    n->events++;
    pthread_mutex_unlock(&n->lock);
}

static void on_msg(void *arg, const char *peer, const void *buf, size_t len)
{
    (void)arg; (void)peer; (void)buf; (void)len;
}

static void on_log(void *arg, int level, const char *fmt, ...)
{
    va_list ap;
    (void)arg;
    if (level > 1)
        return;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static int events(struct node *n)
{
    pthread_mutex_lock(&n->lock);
    int e = n->events;
    pthread_mutex_unlock(&n->lock);
    return e;
}

static bool sees(struct node *n, const char *peer)
{
    bool found = false;
    pthread_mutex_lock(&n->lock);
    for (int i = 0; i < n->nup; i++)
        if (strcmp(n->up[i], peer) == 0)
            found = true;
    pthread_mutex_unlock(&n->lock);
    return found;
}

/* Wait up to ms for sees(n, peer) == want. */
static bool wait_for(struct node *n, const char *peer, bool want, int ms)
{
    for (int waited = 0; waited <= ms; waited += 20) {
        if (sees(n, peer) == want)
            return true;
        usleep(20 * 1000);
    }
    return false;
}

static int start(const struct qnot_transport *t, struct node *n, void **ctx)
{
    struct qnot_host host = {
        .abi = QNOT_TRANSPORT_ABI, .node_name = n->name,
        .announce_ms = 100, .lost_ms = 400, .arg = n,
        .peer_up = on_up, .peer_down = on_down, .message = on_msg, .log = on_log,
    };
    pthread_mutex_init(&n->lock, NULL);
    return t->start(&host, OPTS, ctx);
}

/* Send one raw datagram to the group, as a foreign node would. */
static void raw_send(const char *text)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct in_addr lo = { .s_addr = htonl(INADDR_LOOPBACK) };
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(PORT) };
    unsigned char loop = 1;
    inet_pton(AF_INET, GROUP, &to.sin_addr);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &lo, sizeof lo);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    sendto(s, text, strlen(text), 0, (struct sockaddr *)&to, sizeof to);
    close(s);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <qnot-tcp.so>\n", argv[0]);
        return 2;
    }
    void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    const struct qnot_transport *t = dlsym(dl, QNOT_TRANSPORT_SYMBOL);
    CHECK(t != NULL, "no symbol %s", QNOT_TRANSPORT_SYMBOL);
    if (!t)
        return 1;
    CHECK(t->abi == QNOT_TRANSPORT_ABI, "abi %u", t->abi);
    CHECK(strcmp(t->name, "tcp") == 0, "name %s", t->name);

    /* Invalid parameters are refused. */
    {
        struct node bad = { .name = "bad/name" };
        void *ctx = NULL;
        CHECK(start(t, &bad, &ctx) == EINVAL, "invalid node name accepted");
    }

    struct node alpha = { .name = "alpha" }, beta = { .name = "beta" };
    void *ca = NULL, *cb = NULL;
    int rc = start(t, &alpha, &ca);
    CHECK(rc == 0, "start alpha: %s", strerror(rc));
    rc = start(t, &beta, &cb);
    CHECK(rc == 0, "start beta: %s", strerror(rc));
    if (failures)
        return 1;

    /* 1. Both find each other, and neither reports itself. */
    CHECK(wait_for(&alpha, "beta", true, 1000), "alpha does not see beta");
    CHECK(wait_for(&beta, "alpha", true, 1000), "beta does not see alpha");
    CHECK(!sees(&alpha, "alpha"), "alpha reports itself");

    /* 2. send() is not implemented yet. */
    CHECK(t->send(ca, "beta", "x", 1) == ENOSYS, "send should return ENOSYS");

    /* 3. A stopped node says goodbye: alpha drops beta before lost_ms. */
    t->stop(cb);
    CHECK(wait_for(&alpha, "beta", false, 300), "alpha still sees beta after BYE");

    /* 4. A node that goes silent expires after lost_ms. */
    raw_send("QNOT1 HELLO ghost\n");
    CHECK(wait_for(&alpha, "ghost", true, 500), "alpha does not see ghost");
    CHECK(wait_for(&alpha, "ghost", false, 1000), "ghost did not expire");

    /* 5. Malformed announcements are ignored. */
    int before = events(&alpha);
    raw_send("QNOT1 HELLO bad/name\n");
    raw_send("QNOT2 HELLO future\n");
    raw_send("HELLO plain\n");
    raw_send("QNOT1 HELLO\n");
    usleep(300 * 1000);
    CHECK(events(&alpha) == before, "malformed announcement produced an event");

    /* 6. A node that comes back is reported again. */
    raw_send("QNOT1 HELLO ghost\n");
    CHECK(wait_for(&alpha, "ghost", true, 500), "ghost not reported again");

    t->stop(ca);
    dlclose(dl);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("discovery: all checks passed\n");
    return 0;
}
