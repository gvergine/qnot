/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host test for message delivery in qnot-tcp.so.
 *
 * Two nodes on the loopback interface exchange messages: single messages
 * in both directions, ordering, the largest allowed message, an empty
 * message, concurrent senders, errors, and reconnection after a peer
 * restarts.
 *
 * usage: test_messages <path to qnot-tcp.so>
 */
#include <qnot/transport.h>

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define OPTS    "if=lo,group=239.255.42.78,port=17791,tport=0"
#define MAX_RX  1024

struct rx {
    char           peer[QNOT_NAME_MAX + 1];
    size_t         len;
    unsigned char *data;
};

struct node {
    const char     *name;
    pthread_mutex_t lock;
    char            up[16][QNOT_NAME_MAX + 1];
    int             nup;
    struct rx       rx[MAX_RX];
    int             nrx;
};

static const struct qnot_transport *T;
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
    pthread_mutex_unlock(&n->lock);
}

static void on_msg(void *arg, const char *peer, const void *buf, size_t len)
{
    struct node *n = arg;
    pthread_mutex_lock(&n->lock);
    if (n->nrx < MAX_RX) {
        struct rx *r = &n->rx[n->nrx++];
        snprintf(r->peer, sizeof r->peer, "%s", peer);
        r->len = len;
        r->data = malloc(len ? len : 1);
        memcpy(r->data, buf, len);
    }
    pthread_mutex_unlock(&n->lock);
}

static void on_log(void *arg, int level, const char *fmt, ...)
{
    va_list ap;
    (void)arg;
    if (level > 0)
        return;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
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

static bool wait_peer(struct node *n, const char *peer, bool want, int ms)
{
    for (int waited = 0; waited <= ms; waited += 10) {
        if (sees(n, peer) == want)
            return true;
        usleep(10 * 1000);
    }
    return false;
}

static int count(struct node *n)
{
    pthread_mutex_lock(&n->lock);
    int c = n->nrx;
    pthread_mutex_unlock(&n->lock);
    return c;
}

static bool wait_count(struct node *n, int want, int ms)
{
    for (int waited = 0; waited <= ms; waited += 10) {
        if (count(n) >= want)
            return true;
        usleep(10 * 1000);
    }
    return false;
}

static void clear(struct node *n)
{
    pthread_mutex_lock(&n->lock);
    for (int i = 0; i < n->nrx; i++)
        free(n->rx[i].data);
    n->nrx = 0;
    pthread_mutex_unlock(&n->lock);
}

static int start(struct node *n, void **ctx)
{
    struct qnot_host host = {
        .abi = QNOT_TRANSPORT_ABI, .node_name = n->name,
        .announce_ms = 100, .lost_ms = 400, .arg = n,
        .peer_up = on_up, .peer_down = on_down, .message = on_msg, .log = on_log,
    };
    return T->start(&host, OPTS, ctx);
}

/* Concurrent senders: each sends "<thread>:<seq>" messages. */
struct sender { void *ctx; int id; int errors; };
#define PER_THREAD 50

static void *sender_main(void *arg)
{
    struct sender *s = arg;
    for (int i = 0; i < PER_THREAD; i++) {
        char msg[32];
        int len = snprintf(msg, sizeof msg, "%d:%d", s->id, i);
        if (T->send(s->ctx, "beta", msg, (size_t)len) != 0)
            s->errors++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <qnot-tcp.so>\n", argv[0]);
        return 2;
    }
    void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!dl || !(T = dlsym(dl, QNOT_TRANSPORT_SYMBOL))) {
        fprintf(stderr, "cannot load %s\n", argv[1]);
        return 1;
    }

    struct node alpha = { .name = "alpha" }, beta = { .name = "beta" };
    pthread_mutex_init(&alpha.lock, NULL);
    pthread_mutex_init(&beta.lock, NULL);
    void *ca = NULL, *cb = NULL;
    CHECK(start(&alpha, &ca) == 0, "start alpha");
    CHECK(start(&beta, &cb) == 0, "start beta");
    if (failures)
        return 1;
    CHECK(wait_peer(&alpha, "beta", true, 1000), "alpha does not see beta");
    CHECK(wait_peer(&beta, "alpha", true, 1000), "beta does not see alpha");

    /* Errors. */
    CHECK(T->send(ca, "nobody", "x", 1) == ENOTCONN, "unknown peer");
    CHECK(T->send(ca, "beta", "x", QNOT_MSG_MAX + 1) == EMSGSIZE, "too large");

    /* One message each way. */
    CHECK(T->send(ca, "beta", "hello", 5) == 0, "send hello");
    CHECK(T->send(cb, "alpha", "pong", 4) == 0, "send pong");
    CHECK(wait_count(&beta, 1, 1000) && wait_count(&alpha, 1, 1000), "not delivered");
    CHECK(strcmp(beta.rx[0].peer, "alpha") == 0 && beta.rx[0].len == 5 &&
          memcmp(beta.rx[0].data, "hello", 5) == 0, "beta got the wrong message");
    CHECK(strcmp(alpha.rx[0].peer, "beta") == 0 && alpha.rx[0].len == 4 &&
          memcmp(alpha.rx[0].data, "pong", 4) == 0, "alpha got the wrong message");
    clear(&alpha);
    clear(&beta);

    /* Order: 300 numbered messages arrive in order. */
    for (int i = 0; i < 300; i++) {
        char msg[16];
        int len = snprintf(msg, sizeof msg, "%d", i);
        CHECK(T->send(ca, "beta", msg, (size_t)len) == 0, "send %d", i);
    }
    CHECK(wait_count(&beta, 300, 2000), "only %d of 300 delivered", count(&beta));
    for (int i = 0; i < 300 && i < count(&beta); i++) {
        char want[16];
        int len = snprintf(want, sizeof want, "%d", i);
        if (beta.rx[i].len != (size_t)len || memcmp(beta.rx[i].data, want, (size_t)len) != 0) {
            CHECK(0, "message %d out of order", i);
            break;
        }
    }
    clear(&beta);

    /* Largest message and empty message. */
    unsigned char *big = malloc(QNOT_MSG_MAX);
    for (size_t i = 0; i < QNOT_MSG_MAX; i++)
        big[i] = (unsigned char)(i * 7 + 3);
    CHECK(T->send(ca, "beta", big, QNOT_MSG_MAX) == 0, "send big");
    CHECK(T->send(ca, "beta", "", 0) == 0, "send empty");
    CHECK(wait_count(&beta, 2, 3000), "big/empty not delivered");
    CHECK(beta.rx[0].len == QNOT_MSG_MAX && memcmp(beta.rx[0].data, big, QNOT_MSG_MAX) == 0,
          "big message corrupted");
    CHECK(beta.rx[1].len == 0, "empty message has length %zu", beta.rx[1].len);
    free(big);
    clear(&beta);

    /* Concurrent senders: per-sender order is kept, nothing is lost. */
    struct sender s[4];
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        s[i] = (struct sender){ .ctx = ca, .id = i };
        pthread_create(&th[i], NULL, sender_main, &s[i]);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(s[i].errors == 0, "sender %d had %d errors", i, s[i].errors);
    }
    CHECK(wait_count(&beta, 4 * PER_THREAD, 2000), "only %d of %d delivered",
          count(&beta), 4 * PER_THREAD);
    int next[4] = { 0 };
    for (int i = 0; i < count(&beta); i++) {
        int id, seq;
        char tmp[32];
        snprintf(tmp, sizeof tmp, "%.*s", (int)beta.rx[i].len, beta.rx[i].data);
        if (sscanf(tmp, "%d:%d", &id, &seq) != 2 || id < 0 || id > 3 || seq != next[id]) {
            CHECK(0, "concurrent message %d out of order: %s", i, tmp);
            break;
        }
        next[id]++;
    }
    clear(&beta);

    /* Peer restarts on another port: messages reach the new instance. */
    T->stop(cb);
    CHECK(wait_peer(&alpha, "beta", false, 500), "alpha still sees beta");
    CHECK(T->send(ca, "beta", "lost", 4) == ENOTCONN, "send to a stopped peer");
    struct node beta2 = { .name = "beta" };
    pthread_mutex_init(&beta2.lock, NULL);
    CHECK(start(&beta2, &cb) == 0, "restart beta");
    CHECK(wait_peer(&alpha, "beta", true, 1000), "alpha does not see beta again");
    CHECK(T->send(ca, "beta", "again", 5) == 0, "send after restart");
    CHECK(wait_count(&beta2, 1, 1000) && beta2.rx[0].len == 5 &&
          memcmp(beta2.rx[0].data, "again", 5) == 0, "not delivered after restart");
    clear(&beta2);

    T->stop(cb);
    T->stop(ca);
    clear(&alpha);
    dlclose(dl);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("messages: all checks passed\n");
    return 0;
}
