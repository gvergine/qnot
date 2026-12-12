/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Server side of qnotd: executes requests from other nodes on this node.
 */
#ifndef QNOTD_SERVER_H
#define QNOTD_SERVER_H

#include <qnot/transport.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* Start the worker threads. Returns 0 or an errno value. */
int  server_start(void (*log)(int level, const char *fmt, ...));

/* Called once the transport is running; replies are sent through it. With NULL
 * it waits until no reply is being sent. */
void server_set_transport(const struct qnot_transport *t, void *ctx);

/* A message from a peer that carries a request. The buffer is copied; the
 * call neither blocks on the request nor sends. Returns false if the request
 * can be neither executed nor answered. */
bool server_request(const char *peer, const void *buf, size_t len);

/* A peer was lost: interrupt its requests and close everything it had
 * open here. */
void server_peer_down(const char *peer);

/* Take no more requests, interrupt the running ones, and let go of the
 * transport. */
void server_stop(void);

/* 0, or an errno value if this user may not execute the file, or not enter the
 * directory. */
int  server_check_program(const char *path, uid_t uid, gid_t gid);
int  server_check_dir(const char *path, uid_t uid, gid_t gid);

#endif /* QNOTD_SERVER_H */
