/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot transport module interface.
 *
 * A transport is a shared object loaded by qnotd at start (qnotd -t <name>
 * loads qnot-<name>.so). It provides two services:
 *
 *   1. discovery: announce this node and report peers that appear and
 *      disappear;
 *   2. reliable, ordered delivery of blocks to a peer. qnotd splits its
 *      messages into blocks and decides in which order they are sent.
 *
 * The time from peer_up() to peer_down() is a session. If a block to or from a
 * peer may have been lost, the module ends the session on both nodes, and
 * reports peer_up() when the peer is heard again. A node can therefore wait for
 * a reply without a timeout.
 *
 * A module whose medium is unreliable implements retries itself, so qnotd
 * behaves the same with every module.
 *
 * The module exports one symbol, QNOT_TRANSPORT_SYMBOL, of type
 * struct qnot_transport. Both structures start with an ABI version; a module
 * built for another version is refused at load time.
 */
#ifndef QNOT_TRANSPORT_H
#define QNOT_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QNOT_TRANSPORT_ABI     5u
#define QNOT_TRANSPORT_SYMBOL  "qnot_transport_entry"
#define QNOT_NAME_MAX          63   /* node name length, without the NUL */
#define QNOT_BLOCK_MAX         16384u /* largest block */
#define QNOT_PARTS_MAX         4    /* most parts of a block given to send() */

/* Provided by qnotd to the module. The callbacks may be called from any
 * thread of the module, including several at the same time. */
struct qnot_host {
    uint32_t    abi;            /* QNOT_TRANSPORT_ABI */
    const char *node_name;      /* this node's name */
    unsigned    announce_ms;    /* interval between announcements */
    unsigned    lost_ms;        /* a peer not heard for this long is lost */
    void       *arg;            /* passed back to every callback */

    /* A peer was heard for the first time, or again after it was lost.
     * addr is a printable address, for logs only. session is not 0, and
     * different for each session with this peer. If it returns false, the
     * module ends the session. */
    bool (*peer_up)(void *arg, const char *name, const char *addr,
                    uint32_t session);

    /* A peer was not heard for lost_ms, said goodbye, restarted, or the
     * connection to it broke. Calls of peer_up() and peer_down() for a peer
     * do not overlap. They may come from inside send(). */
    void (*peer_down)(void *arg, const char *name);

    /* A block arrived from a peer. The buffer is valid during the call. The
     * blocks of one peer come one at a time. None comes after the peer_down()
     * of the session it belongs to: the module waits for a running call before
     * it calls peer_down(). block() therefore must not call send(). It returns
     * false if it cannot handle the block; the module then ends the session. */
    bool (*block)(void *arg, const char *peer, const void *buf, size_t len);

    /* Diagnostics. level: 0 error, 1 info, 2 debug. */
    void (*log)(void *arg, int level, const char *fmt, ...)
        __attribute__((format(printf, 3, 4)));
};

/* Exported by the module. */
struct qnot_transport {
    uint32_t    abi;            /* QNOT_TRANSPORT_ABI */
    const char *name;           /* "tcp", "eth", ... */

    /* Start the module. opts is the module's option string (may be NULL).
     * On success return 0 and set *ctx; on failure return an errno value. */
    int  (*start)(const struct qnot_host *host, const char *opts, void **ctx);

    /* Send one block to a peer, at most QNOT_BLOCK_MAX bytes, given in at most
     * QNOT_PARTS_MAX parts. The blocks for one peer arrive in the order they
     * were sent, and qnotd sends them one at a time; blocks for different peers
     * are sent at the same time. A module should not keep many blocks waiting:
     * a more urgent one cannot pass them any more.
     * prio is the priority of the message that the block belongs to, 1 to 255,
     * for a medium that has priorities.
     * Return 0, or ENOTCONN if this session is over or ended during the call.
     * The module then calls peer_down(), if it has not done so. */
    int  (*send)(void *ctx, const char *peer, uint32_t session, unsigned prio,
                 const struct iovec *iov, int parts);

    /* End this session, for a fault that the module cannot see, such as a
     * failed encryption. The module calls peer_down(), if it has not done
     * so. Not to be called from inside block(). */
    void (*end)(void *ctx, const char *peer, uint32_t session);

    /* The peer of this session proved its name with its certificate. Until
     * the session ends, the module ignores what anybody can send without a
     * certificate, such as announcements that the peer stopped or restarted:
     * only the medium and lost_ms end the session. Each block that block()
     * accepts then counts as a sign of life, like an announcement: qnotd sends
     * one at least every announce_ms. May be NULL. */
    void (*trust)(void *ctx, const char *peer, uint32_t session);

    /* Announce departure, stop all threads, free everything. No send() may
     * run or start. */
    void (*stop)(void *ctx);
};

#ifdef __cplusplus
}
#endif

#endif /* QNOT_TRANSPORT_H */
