/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The layer between link.c and the transport. Each session starts with a
 * greeting block in plain text: "QNOT5 insecure", or, with TLS, "QNOT5 tls"
 * followed by the TLS handshake. Only after that is the peer ready: link.c
 * sends messages to it, and /net lists it. A peer with another greeting is
 * refused.
 *
 * Bytes that this layer makes itself (the greeting, and with TLS the handshake
 * and key updates) wait in a queue per peer. The sender thread of link.c sends
 * them before its next block, so that they leave in the order of their making.
 */
#ifndef QNOTD_TLS_H
#define QNOTD_TLS_H

#include "config.h"

#include <qnot/transport.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

/* What TLS adds to a block; link.c leaves room for it in every mode. */
#define QNOT_TLS_OVERHEAD 22u

/* What this layer calls. ready(): the peer may be used now. block(): a block
 * for link.c arrived; returns false if the session must end. flush(): bytes for
 * the peer wait; tls_flush() is to be called from the sender of the peer. */
struct tls_calls {
    void (*log)(int level, const char *fmt, ...);
    void (*ready)(const char *peer, const char *addr, uint32_t session);
    bool (*block)(const char *peer, const void *buf, size_t len);
    void (*flush)(const char *peer, uint32_t session);
};

void tls_start(const struct tls_calls *calls);

/* Read the key and the certificates, if there are files; without them there
 * is no TLS. Returns false after a message on the standard error. */
bool tls_setup(const char *name, const struct tls_config *config);

/* Called once the transport is running. Starts the thread that ends handshakes
 * which take too long; tls_stop() ends it, before the transport stops. */
void tls_set_transport(const struct qnot_transport *t, void *ctx);
void tls_stop(void);

/* Callbacks of the transport. */
/* addr is for the log. tls_peer_down() returns true if the peer was ready. */
bool tls_peer_up(const char *peer, const char *addr, uint32_t session);
bool tls_peer_down(const char *peer);
bool tls_block(const char *peer, const void *buf, size_t len);

/* Send the bytes that wait, then a block. Return 0, or ENOTCONN. Only the sender
 * of the peer calls them, one at a time. */
int  tls_flush(const char *peer, uint32_t session);
int  tls_send(const char *peer, uint32_t session, unsigned prio,
              const struct iovec *iov, int parts);

#endif /* QNOTD_TLS_H */
