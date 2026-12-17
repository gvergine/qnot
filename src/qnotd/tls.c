/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The layer between link.c and the transport, see tls.h.
 *
 * With TLS, OpenSSL works on memory buffers, not on sockets: the bytes it makes
 * wait in the queue of the peer, and the bytes that arrive are given to it. The
 * node with the smaller name is the TLS client. A peer is ready when the
 * handshake is over: both nodes have checked the certificate of the other one,
 * and that it carries the name that the peer announced.
 *
 * Locks: g_lock for the slots, the lock of a peer for its TLS object and its
 * queue. Neither is held during a call of the transport or of link.c.
 */
#include "tls.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_PEERS    64
#define LOG_INTERVAL 60                 /* s between refusals logged for a peer */
#define RECORD_MAX   16384              /* of TLS */
/* Sessions in the handshake at a time. This is not a limit of nodes: a session
 * leaves its place when the handshake ends, after some milliseconds. A node that
 * finds no place tries again with its next announcement. Somebody without a
 * certificate can hold all places, each for HANDSHAKE_S: then no new session
 * starts, but those that exist go on. */
#define HANDSHAKES   8
#define HANDSHAKE_S  10                 /* until a session must be ready */

/* Records that were decrypted; given to link.c without a lock. */
struct records {
    unsigned char *buf;
    size_t         len, size;
};

/* A slot keeps the name of its last peer, for the limit of the log. */
struct peer {
    char     name[QNOT_NAME_MAX + 1];
    bool     up;
    char     addr[64];
    uint32_t session;
    bool     greet;                     /* our greeting waits */
    bool     greeted;                   /* the peer's has come */
    bool     ready;
    time_t   logged;                    /* last refusal in the log */
    time_t   started;                   /* the session, monotonic */

    /* With TLS, under lock. */
    pthread_mutex_t lock;
    SSL            *ssl;
    uint32_t        ssl_session;        /* that ssl belongs to */
    bool            broken;             /* a send failed: end the session */
    bool            refused;            /* end it once the alert is sent */
    uint64_t        sent;               /* bytes with this key */
    time_t          keyed;              /* when this key began, monotonic */
    unsigned char  *queue;              /* bytes to be sent */
    size_t          queued, size;

    /* Only for tls_block(), which runs once at a time per peer. Stays with the
     * slot: the threads of the transport come and go. */
    struct records  records;
};

static struct tls_calls g_calls;
static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct peer      g_peers[MAX_PEERS];
static const struct qnot_transport *g_t;
static void            *g_tctx;
static const char      *g_name;         /* of this node */
static SSL_CTX         *g_ctx;          /* NULL: no TLS */
static const char      *g_greeting = "QNOT5 insecure";
static uint64_t         g_rekey_bytes;
static unsigned         g_rekey_s;
static pthread_t        g_watch;
static bool             g_watching, g_stopping;
static pthread_cond_t   g_stop_cond = PTHREAD_COND_INITIALIZER;

static time_t monotonic(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

void tls_start(const struct tls_calls *calls)
{
    g_calls = *calls;
    for (int i = 0; i < MAX_PEERS; i++)
        pthread_mutex_init(&g_peers[i].lock, NULL);
}

/* ------------------------------------------------------------------ */
/* Setup                                                               */
/* ------------------------------------------------------------------ */

static bool fail(const char *file, const char *what)
{
    unsigned long e = ERR_peek_last_error();
    char reason[256] = "";

    if (e)
        ERR_error_string_n(e, reason, sizeof reason);
    fprintf(stderr, "qnotd: %s: %s%s%s\n", file, what, e ? ": " : "", reason);
    ERR_clear_error();
    return false;
}

/* Does this node accept its own certificate? */
static bool check_own(const struct tls_config *f)
{
    X509 *own = SSL_CTX_get0_certificate(g_ctx);
    STACK_OF(X509) *chain = NULL;
    X509_STORE_CTX *sctx = X509_STORE_CTX_new();
    bool ok = false;

    SSL_CTX_get0_chain_certs(g_ctx, &chain);
    if (X509_check_host(own, g_name, 0, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT,
                        NULL) != 1) {
        fprintf(stderr, "qnotd: %s: not for the node %s (the name must be a "
                "Subject Alternative Name of type DNS)\n", f->cert, g_name);
    } else if (!sctx ||
               !X509_STORE_CTX_init(sctx, SSL_CTX_get_cert_store(g_ctx), own, chain)) {
        fail(f->cert, "cannot check");
    } else if (X509_verify_cert(sctx) != 1) {
        int e = X509_STORE_CTX_get_error(sctx);
        char clock[64] = "";
        if (e == X509_V_ERR_CERT_NOT_YET_VALID || e == X509_V_ERR_CERT_HAS_EXPIRED ||
            e == X509_V_ERR_CRL_NOT_YET_VALID || e == X509_V_ERR_CRL_HAS_EXPIRED) {
            time_t now = time(NULL);
            strftime(clock, sizeof clock, " (the clock of this node says %Y-%m-%d "
                     "%H:%M UTC)", gmtime(&now));
        }
        fprintf(stderr, "qnotd: %s: %s, with the CA of %s%s\n", f->cert,
                X509_verify_cert_error_string(e), f->ca, clock);
    } else {
        ok = true;
    }
    X509_STORE_CTX_free(sctx);
    return ok;
}

/* Only its owner may read the key. */
static bool private(const char *file)
{
    struct stat st;

    if (stat(file, &st) != 0) {
        fprintf(stderr, "qnotd: %s: %s\n", file, strerror(errno));
        return false;
    }
    if (st.st_mode & (S_IRWXG | S_IRWXO)) {
        fprintf(stderr, "qnotd: %s: others have access to this key: chmod 600\n",
                file);
        return false;
    }
    return true;
}

/* The file can be read. */
static bool readable(const char *file)
{
    FILE *fp = fopen(file, "r");

    if (!fp) {
        fprintf(stderr, "qnotd: %s: %s\n", file, strerror(errno));
        return false;
    }
    fclose(fp);
    return true;
}

bool tls_setup(const char *name, const struct tls_config *f)
{
    g_name = name;
    if (!f)
        return true;
    g_greeting = "QNOT5 tls";
    g_ctx = SSL_CTX_new(TLS_method());
    if (!g_ctx)
        return fail("TLS", "no context");
    SSL_CTX_set_min_proto_version(g_ctx, TLS1_3_VERSION);
    SSL_CTX_set_num_tickets(g_ctx, 0);
    SSL_CTX_set_verify(g_ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    if (!readable(f->cert) || !readable(f->key) || !readable(f->ca) ||
        (f->crl && !readable(f->crl)) || !private(f->key))
        return false;
    g_rekey_bytes = f->rekey_bytes;
    g_rekey_s = f->rekey_s;
    if (SSL_CTX_use_certificate_chain_file(g_ctx, f->cert) != 1)
        return fail(f->cert, "not a certificate");
    if (SSL_CTX_use_PrivateKey_file(g_ctx, f->key, SSL_FILETYPE_PEM) != 1) {
        if (ERR_GET_REASON(ERR_peek_last_error()) == X509_R_KEY_VALUES_MISMATCH) {
            ERR_clear_error();
            fprintf(stderr, "qnotd: %s: does not belong to the certificate\n", f->key);
            return false;
        }
        return fail(f->key, "not a key");
    }
    if (SSL_CTX_check_private_key(g_ctx) != 1)
        return fail(f->key, "does not belong to the certificate");
    if (SSL_CTX_load_verify_locations(g_ctx, f->ca, NULL) != 1)
        return fail(f->ca, "not a CA certificate");
    X509_STORE *store = SSL_CTX_get_cert_store(g_ctx);
    unsigned long flags = 0;
    if (f->crl) {
        X509_LOOKUP *lookup = X509_STORE_add_lookup(store, X509_LOOKUP_file());
        if (!lookup || X509_load_crl_file(lookup, f->crl, X509_FILETYPE_PEM) < 1)
            return fail(f->crl, "not a list of revoked certificates (CRL)");
        flags |= X509_V_FLAG_CRL_CHECK;
    }
    if (f->dates_ignore)
        flags |= X509_V_FLAG_NO_CHECK_TIME;
    /* The store for check_own(), the context for the sessions. */
    if (flags && (X509_STORE_set_flags(store, flags) != 1 ||
                  X509_VERIFY_PARAM_set_flags(SSL_CTX_get0_param(g_ctx), flags) != 1))
        return fail("TLS", "cannot set the checks");
    return check_own(f);
}

static bool refuse(const char *peer, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Ends the sessions whose handshake takes too long: a silent peer must not keep
 * a place of the handshakes. */
static void *watch(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lock);
    while (!g_stopping) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += 1;
        pthread_cond_timedwait(&g_stop_cond, &g_lock, &until);

        time_t now = monotonic();
        for (int i = 0; i < MAX_PEERS && !g_stopping; i++) {
            struct peer *p = &g_peers[i];
            if (!p->up || p->ready || now - p->started < HANDSHAKE_S)
                continue;
            char name[sizeof p->name];
            uint32_t session = p->session;
            memcpy(name, p->name, sizeof name);
            p->started = now;           /* once, if end() is late */
            pthread_mutex_unlock(&g_lock);
            refuse(name, "no handshake within %d s", HANDSHAKE_S);
            g_t->end(g_tctx, name, session);
            pthread_mutex_lock(&g_lock);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

void tls_set_transport(const struct qnot_transport *t, void *ctx)
{
    pthread_mutex_lock(&g_lock);
    g_t = t;
    g_tctx = ctx;
    if (t && !g_watching) {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&g_stop_cond, &attr);
        pthread_condattr_destroy(&attr);
        int rc = pthread_create(&g_watch, NULL, watch, NULL);
        g_watching = rc == 0;
        if (rc)
            g_calls.log(0, "no thread for the limit of handshakes: %s", strerror(rc));
    }
    pthread_mutex_unlock(&g_lock);
}

void tls_stop(void)
{
    pthread_mutex_lock(&g_lock);
    g_stopping = true;
    pthread_cond_signal(&g_stop_cond);
    bool watching = g_watching;
    g_watching = false;
    pthread_mutex_unlock(&g_lock);
    if (watching)
        pthread_join(g_watch, NULL);
}

/* ------------------------------------------------------------------ */
/* Peers                                                               */
/* ------------------------------------------------------------------ */

/* Caller holds g_lock. */
static struct peer *find(const char *name)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (strcmp(g_peers[i].name, name) == 0)
            return &g_peers[i];
    return NULL;
}

/* Refuse a peer, with a line in the log once a minute: per peer, and for all
 * peers without a slot together. */
static bool refuse(const char *peer, const char *fmt, ...)
{
    static time_t others;
    char why[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    time_t now = time(NULL), *logged = p ? &p->logged : &others;
    bool log = *logged == 0 || now - *logged >= LOG_INTERVAL;
    if (log)
        *logged = now;
    pthread_mutex_unlock(&g_lock);
    if (log)
        g_calls.log(0, "%s refused: %s", peer, why);
    return false;
}

/* The TLS object of a slot goes. Caller holds its lock. */
static void drop_ssl(struct peer *p)
{
    SSL_free(p->ssl);
    p->ssl = NULL;
    p->queued = 0;
    p->broken = false;
    p->refused = false;
}

/* Bytes that OpenSSL made go to the queue. Returns false without memory. Caller
 * holds the lock of the peer. */
static bool take_output(struct peer *p)
{
    BIO *out = SSL_get_wbio(p->ssl);
    size_t pending = BIO_ctrl_pending(out);

    if (pending == 0)
        return true;
    if (p->queued + pending > p->size) {
        size_t size = p->queued + pending + RECORD_MAX;
        unsigned char *q = realloc(p->queue, size);
        if (!q)
            return false;
        p->queue = q;
        p->size = size;
    }
    int n = BIO_read(out, p->queue + p->queued, (int)pending);
    if (n > 0)
        p->queued += (size_t)n;
    return true;
}

static SSL *new_ssl(const char *peer)
{
    SSL *ssl = SSL_new(g_ctx);
    BIO *in = BIO_new(BIO_s_mem()), *out = BIO_new(BIO_s_mem());

    if (!ssl || !in || !out) {
        SSL_free(ssl);
        BIO_free(in);
        BIO_free(out);
        return NULL;
    }
    SSL_set_bio(ssl, in, out);
    SSL_set_hostflags(ssl, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    if (SSL_set1_host(ssl, peer) != 1) {
        SSL_free(ssl);
        return NULL;
    }
    if (strcmp(g_name, peer) < 0)
        SSL_set_connect_state(ssl);
    else
        SSL_set_accept_state(ssl);
    return ssl;
}

bool tls_peer_up(const char *peer, const char *addr, uint32_t session)
{
    pthread_mutex_lock(&g_lock);
    int handshakes = 0;
    for (int i = 0; i < MAX_PEERS; i++)
        handshakes += g_peers[i].up && !g_peers[i].ready &&
                      strcmp(g_peers[i].name, peer) != 0;
    pthread_mutex_unlock(&g_lock);
    if (handshakes >= HANDSHAKES)
        return refuse(peer, "%d other handshakes are in progress", handshakes);

    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    for (int i = 0; i < MAX_PEERS && !p; i++)
        if (!g_peers[i].up && g_peers[i].logged == 0)
            p = &g_peers[i];
    for (int i = 0; i < MAX_PEERS && !p; i++)
        if (!g_peers[i].up)
            p = &g_peers[i];
    if (p) {
        if (strcmp(p->name, peer) != 0)
            p->logged = 0;
        snprintf(p->name, sizeof p->name, "%s", peer);
        snprintf(p->addr, sizeof p->addr, "%s", addr);
        p->up = true;
        p->session = session;
        p->greet = true;
        p->greeted = false;
        p->ready = false;
        p->started = monotonic();
    }
    pthread_mutex_unlock(&g_lock);
    if (!p) {
        g_calls.log(0, "no place for %s", peer);
        return false;
    }

    bool ok = true;
    if (g_ctx) {
        pthread_mutex_lock(&p->lock);
        drop_ssl(p);
        p->ssl = new_ssl(peer);
        p->ssl_session = session;
        if (p->ssl) {
            ERR_clear_error();
            int rc = SSL_do_handshake(p->ssl);  /* the client says hello */
            ok = (rc == 1 || SSL_get_error(p->ssl, rc) == SSL_ERROR_WANT_READ) &&
                 take_output(p);
        }
        ok = ok && p->ssl;
        if (!ok)
            drop_ssl(p);
        pthread_mutex_unlock(&p->lock);
    }
    if (!ok) {
        pthread_mutex_lock(&g_lock);
        p->up = false;
        pthread_mutex_unlock(&g_lock);
        g_calls.log(0, "no memory for TLS with %s", peer);
        return false;
    }
    g_calls.flush(peer, session);
    return true;
}

bool tls_peer_down(const char *peer)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    bool ready = p && p->up && p->ready;
    if (p)
        p->up = false;
    pthread_mutex_unlock(&g_lock);
    if (p && g_ctx) {
        pthread_mutex_lock(&p->lock);
        drop_ssl(p);
        pthread_mutex_unlock(&p->lock);
    }
    return ready;
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

/* Why TLS failed. *alert: the peer sent an alert, as when it refused this node. */
static const char *reason(SSL *ssl, bool *alert)
{
    long v = SSL_get_verify_result(ssl);
    unsigned long e = ERR_peek_last_error();

    *alert = v == X509_V_OK && ERR_GET_LIB(e) == ERR_LIB_SSL &&
             ERR_GET_REASON(e) >= SSL_AD_REASON_OFFSET;
    if (v != X509_V_OK)
        return X509_verify_cert_error_string(v);
    if (e && ERR_reason_error_string(e))
        return ERR_reason_error_string(e);
    return "TLS failed";
}

static bool keep(struct records *r, const unsigned char *data, size_t n)
{
    if (r->len + sizeof n + n > r->size) {
        size_t size = r->len + sizeof n + n + RECORD_MAX;
        unsigned char *b = realloc(r->buf, size);
        if (!b)
            return false;
        r->buf = b;
        r->size = size;
    }
    memcpy(r->buf + r->len, &n, sizeof n);
    memcpy(r->buf + r->len + sizeof n, data, n);
    r->len += sizeof n + n;
    return true;
}

/* A block for link.c. */
static bool deliver(const char *peer, const void *buf, size_t len)
{
    return g_calls.block(peer, buf, len) ||
           refuse(peer, "a message that this node cannot handle");
}

static bool tls_bytes(const char *peer, struct peer *p, uint32_t session,
                      const void *buf, size_t len)
{
    struct records *r = &p->records;
    unsigned char plain[RECORD_MAX];
    const char *why = NULL;
    bool ready = false, flush = false, alert = false;

    r->len = 0;
    pthread_mutex_lock(&p->lock);
    if (!p->ssl || p->ssl_session != session || p->broken) {
        pthread_mutex_unlock(&p->lock);
        return false;
    }
    ERR_clear_error();
    if (BIO_write(SSL_get_rbio(p->ssl), buf, (int)len) != (int)len)
        why = "no memory";
    if (!why && !SSL_is_init_finished(p->ssl)) {
        int rc = SSL_do_handshake(p->ssl);
        if (rc == 1) {
            ready = true;
            p->sent = 0;
            p->keyed = monotonic();
        }
        else if (SSL_get_error(p->ssl, rc) != SSL_ERROR_WANT_READ)
            why = reason(p->ssl, &alert);
    }
    while (!why && SSL_is_init_finished(p->ssl)) {
        int n = SSL_read(p->ssl, plain, sizeof plain);
        if (n > 0) {
            if (!keep(r, plain, (size_t)n))
                why = "no memory";
        } else {
            int e = SSL_get_error(p->ssl, n);
            if (e != SSL_ERROR_WANT_READ)
                why = e == SSL_ERROR_ZERO_RETURN ? "the peer closed TLS"
                                                 : reason(p->ssl, &alert);
            break;
        }
    }
    size_t before = p->queued;
    if (!take_output(p) && !why)
        why = "no memory";
    flush = p->queued > before;
    /* This node refuses the peer, and OpenSSL has an alert for it: the session
     * ends after tls_flush() has sent it, so that the peer learns why. */
    bool later = why && !alert && flush;
    if (later)
        p->broken = p->refused = true;
    pthread_mutex_unlock(&p->lock);

    if (flush)
        g_calls.flush(peer, session);
    if (why && alert)
        return refuse(peer, "this node was refused: %s", why);
    if (why)
        return refuse(peer, "%s", why) || later;
    if (ready) {
        char addr[sizeof p->addr];
        pthread_mutex_lock(&g_lock);
        p->ready = true;
        memcpy(addr, p->addr, sizeof addr);
        pthread_mutex_unlock(&g_lock);
        if (g_t->trust)
            g_t->trust(g_tctx, peer, session);
        g_calls.ready(peer, addr, session);
    }
    for (size_t at = 0; at < r->len;) {
        size_t n;
        memcpy(&n, r->buf + at, sizeof n);
        if (!deliver(peer, r->buf + at + sizeof n, n))
            return false;
        at += sizeof n + n;
    }
    return true;
}

bool tls_block(const char *peer, const void *buf, size_t len)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    bool up = p && p->up, greeted = up && p->greeted;
    uint32_t session = up ? p->session : 0;
    char addr[sizeof p->addr];
    if (up)
        memcpy(addr, p->addr, sizeof addr);
    pthread_mutex_unlock(&g_lock);

    if (!up)
        return false;
    if (greeted)
        return g_ctx ? tls_bytes(peer, p, session, buf, len)
                     : deliver(peer, buf, len);

    char text[64];
    size_t n = 0;
    for (const unsigned char *c = buf; n < len && n < sizeof text - 1; n++)
        text[n] = isprint(c[n]) ? (char)c[n] : '?';
    text[n] = '\0';
    if (len != strlen(g_greeting) || memcmp(buf, g_greeting, len) != 0)
        return refuse(peer, "another greeting (\"%s\", this node \"%s\")", text,
                      g_greeting);

    pthread_mutex_lock(&g_lock);
    p->greeted = true;
    p->ready = !g_ctx;
    pthread_mutex_unlock(&g_lock);
    if (!g_ctx)
        g_calls.ready(peer, addr, session);
    return true;
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

/* Send what waits in the queue. */
static int drain(const char *peer, struct peer *p, uint32_t session, unsigned prio)
{
    pthread_mutex_lock(&p->lock);
    if (!p->ssl || p->ssl_session != session) {
        pthread_mutex_unlock(&p->lock);
        return ENOTCONN;
    }
    unsigned char *q = p->queue;
    size_t len = p->queued;
    p->queue = NULL;
    p->queued = p->size = 0;
    pthread_mutex_unlock(&p->lock);

    int rc = 0;
    for (size_t at = 0; rc == 0 && at < len;) {
        size_t n = len - at < QNOT_BLOCK_MAX ? len - at : QNOT_BLOCK_MAX;
        struct iovec iov = { .iov_base = q + at, .iov_len = n };
        rc = g_t->send(g_tctx, peer, session, prio, &iov, 1) ? ENOTCONN : 0;
        at += n;
    }
    free(q);
    return rc;
}

int tls_flush(const char *peer, uint32_t session)
{
    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    bool up = p && p->up && p->session == session, greet = up && p->greet;
    if (greet)
        p->greet = false;
    pthread_mutex_unlock(&g_lock);

    if (!up || !g_t)
        return ENOTCONN;
    if (greet) {
        struct iovec iov = { .iov_base = (void *)g_greeting,
                             .iov_len = strlen(g_greeting) };
        if (g_t->send(g_tctx, peer, session, 255, &iov, 1))
            return ENOTCONN;
    }
    if (!g_ctx)
        return 0;
    int rc = drain(peer, p, session, 255);
    pthread_mutex_lock(&p->lock);
    bool refused = p->refused && p->ssl_session == session;
    p->refused = false;
    pthread_mutex_unlock(&p->lock);
    if (refused)
        g_t->end(g_tctx, peer, session);
    return rc;
}

int tls_send(const char *peer, uint32_t session, unsigned prio,
             const struct iovec *iov, int parts)
{
    if (!g_ctx)
        return g_t->send(g_tctx, peer, session, prio, iov, parts) ? ENOTCONN : 0;

    unsigned char plain[RECORD_MAX];
    size_t len = 0;
    for (int i = 0; i < parts; i++) {
        if (len + iov[i].iov_len > sizeof plain)
            return ENOTCONN;
        memcpy(plain + len, iov[i].iov_base, iov[i].iov_len);
        len += iov[i].iov_len;
    }

    pthread_mutex_lock(&g_lock);
    struct peer *p = find(peer);
    pthread_mutex_unlock(&g_lock);
    if (!p)
        return ENOTCONN;
    pthread_mutex_lock(&p->lock);
    bool ok = p->ssl && p->ssl_session == session, rekey = false;
    if (ok) {
        ERR_clear_error();
        time_t now = monotonic();
        if (p->sent >= g_rekey_bytes || now - p->keyed >= (time_t)g_rekey_s) {
            /* The peer changes the key of the other direction itself. */
            ok = SSL_key_update(p->ssl, SSL_KEY_UPDATE_NOT_REQUESTED) == 1;
            p->sent = 0;
            p->keyed = now;
            rekey = true;
        }
        ok = ok && SSL_write(p->ssl, plain, (int)len) == (int)len && take_output(p);
        p->sent += len;
        p->broken = !ok;
    }
    pthread_mutex_unlock(&p->lock);
    if (rekey)
        g_calls.log(2, "new key for %s", peer);
    if (!ok) {
        /* The peer must not wait for a record that is lost. */
        g_calls.log(0, "%s: encryption failed", peer);
        g_t->end(g_tctx, peer, session);
        return ENOTCONN;
    }
    return drain(peer, p, session, prio);
}
