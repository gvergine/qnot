/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Messages between this node and its peers, on top of the transport: splits
 * them into blocks, sends the blocks in the order of priority, and joins those
 * that arrive. One thread per peer sends, so that the others do not have to wait
 * for the network.
 */
#ifndef QNOTD_LINK_H
#define QNOTD_LINK_H

#include "proto.h"

#include <qnot/transport.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/neutrino.h>
#include <sys/queue.h>

/* A message to be sent: the label, then len bytes at data, then rest bytes of
 * the message of a blocked client, which are read when they are sent. */
struct out {
    struct qnot_hdr h;
    const void     *data;
    size_t          len;
    rcvid_t         rcvid;
    size_t          offset;             /* of rest in the client's message */
    size_t          rest;

    /* The message is not used any more. err: 0 if it was sent, ENOTCONN if the
     * peer was lost, EINTR after link_cancel(), or the error of reading rest.
     * In the last two cases the peer does not get the message. */
    void          (*done)(struct out *m, int err);

    /* The rest belongs to link.c. */
    TAILQ_ENTRY(out) link;
    uint32_t        number;
    size_t          sent;
    int             drop;               /* tell the peer to forget it; why */
    bool            cancel;             /* link_cancel() while it is being sent */
    bool            copy;               /* from link_post_copy() */
};

/*
 * A message arrived. With err, its data is lost, and only its label is here: in
 * most cases for want of memory. The buffer is valid during the call, or longer if *keep is set to
 * true; the receiver frees it then. *keep is NULL if that is not possible. Must
 * not block. Returns false if the session must end.
 */
typedef bool link_message_fn(const char *peer, void *msg, size_t len, int err,
                             bool *keep);

/*
 * The first block of a long message arrived, with this label. If the data
 * belongs to a blocked client, returns its rcvid. The data is then written there
 * while it arrives, and link_message_fn gets the label only. Else 0.
 */
typedef rcvid_t link_direct_fn(const char *peer, const struct qnot_hdr *h);

void link_start(void (*log)(int level, const char *fmt, ...),
                link_message_fn *message, link_direct_fn *direct);

/* Send a sign of life to each peer that got nothing for ms. */
void link_set_alive(unsigned ms);

/* Called once the transport is running. */
void link_set_transport(const struct qnot_transport *t, void *ctx);

/* Nothing is sent any more when this returns. */
void link_stop(void);

/* The current session with a peer, or 0. */
uint32_t link_session(const char *peer);

/* Send a message, without waiting for that. Returns ENOTCONN if the session is
 * over (0: any session), and then does not call done(). */
int  link_post(const char *peer, uint32_t session, struct out *m);

/* The same with a copy of the data. Returns ENOMEM without memory, or if too
 * many copies are waiting. */
int  link_post_copy(const char *peer, const struct qnot_hdr *h,
                    const void *data, size_t len);

/* The same, but waits until it is sent. Needs no memory. Call it at the priority
 * of the network threads: others may have to wait until this one has sent a
 * block. */
int  link_send(const char *peer, const struct qnot_hdr *h,
               const void *data, size_t len);

/* Do not send this request any more: done() is called with EINTR, now or
 * later. Returns false if it is sent already, or not known. If it turns out that
 * its last block was just being sent, a CANCEL follows it. */
bool link_cancel(const char *peer, uint32_t req_id);

/* Callbacks of the transport, by way of tls.c. After link_peer_up(), only the
 * bytes of tls.c are sent, until link_ready(). link_flush(): tls.c has bytes for
 * the peer, which the sender gets with tls_flush(). */
bool link_peer_up(const char *peer, uint32_t session);
void link_ready(const char *peer, uint32_t session);
void link_flush(const char *peer, uint32_t session);
void link_peer_down(const char *peer);
bool link_block(const char *peer, const void *buf, size_t len);

#endif /* QNOTD_LINK_H */
