/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Server side of qnotd: executes requests from other nodes on this node.
 */
#ifndef QNOTD_SERVER_H
#define QNOTD_SERVER_H

#include <qnot/transport.h>
#include <stddef.h>

/* Start the worker threads. Returns 0 or an errno value. */
int  server_start(void (*log)(int level, const char *fmt, ...));

/* Called once the transport is running; replies are sent through it. */
void server_set_transport(const struct qnot_transport *t, void *ctx);

/* A message from a peer that carries a request. The buffer is copied; the
 * call does not block on the request. */
void server_request(const char *peer, const void *buf, size_t len);

/* A peer was lost: interrupt its requests and close everything it had
 * open here. */
void server_peer_down(const char *peer);

#endif /* QNOTD_SERVER_H */
