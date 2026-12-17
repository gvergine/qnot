/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client side of qnotd: forwards this node's requests for paths below
 * /net/<node>/ to that node.
 */
#ifndef QNOTD_CLIENT_H
#define QNOTD_CLIENT_H

#include "proto.h"

#include <qnot/transport.h>
#include <stddef.h>
#include <stdint.h>

#include <sys/iofunc.h>
#include <sys/dispatch.h>

/* Prepare the client side. Call after resmgr_attach(), before the transport
 * is started. Returns 0 or an errno value. */
int  client_start(dispatch_t *dpp, void (*log)(int level, const char *fmt, ...));

/* The connect handlers. path is relative to /net/<peer>/. They return a
 * value for the resource manager library: an errno value, or _RESMGR_NOREPLY
 * when the client is answered later. number identifies the peer in st_dev and
 * is not 0. */
int  client_open(resmgr_context_t *ctp, io_open_t *msg, const char *peer,
                 unsigned number, const char *path);
int  client_path_op(resmgr_context_t *ctp, io_open_t *msg, const char *peer,
                    unsigned op, const char *path, const char *path2);

/* Call with every received message before it is dispatched. */
void client_prepare(resmgr_context_t *ctp);

/* A client blocked on a request wants to be unblocked (connect handler). */
int  client_unblock(resmgr_context_t *ctp);

/* The type of the I/O message combined with an open, or 0 if there is none. */
unsigned client_combined_type(resmgr_context_t *ctp, const io_open_t *msg);

/* Answer a connect message with a path: the target of readlink() (status is
 * its length), or a redirection to another path. */
int  client_reply_link(rcvid_t rcvid, const struct _io_connect *c, long status,
                       const char *path, size_t len);

/* A reply arrived from a peer. With err, its data is missing and the call fails
 * with that. Does not block. */
void client_reply(const char *peer, const void *buf, size_t len, int err);

/* See link_direct_fn. The client stays blocked until client_reply() or
 * client_peer_down(). */
rcvid_t client_direct(const char *peer, const struct qnot_hdr *h);

/* An EVENT arrived from a peer: deliver the clients' events. Does not block. */
void client_event(const char *peer, const struct qnot_hdr *h);

/* A peer was lost: every request waiting for it fails with EHOSTDOWN, and so
 * does later I/O on what was open there. select() and poll() return, with the
 * files there as ready. */
void client_peer_down(const char *peer);

#endif /* QNOTD_CLIENT_H */
