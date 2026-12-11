/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot transport module interface.
 *
 * A transport is a shared object loaded by qnotd at start (qnotd -t <name>
 * loads qnot-<name>.so). It provides two services:
 *
 *   1. discovery: announce this node and report peers that appear and
 *      disappear;
 *   2. reliable, ordered delivery of messages to a peer.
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

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QNOT_TRANSPORT_ABI     1u
#define QNOT_TRANSPORT_SYMBOL  "qnot_transport_entry"
#define QNOT_NAME_MAX          63   /* node name length, without the NUL */
#define QNOT_MSG_MAX           (1u << 20) /* largest message send() accepts */

/* Provided by qnotd to the module. The callbacks may be called from any
 * thread of the module, including several at the same time. */
struct qnot_host {
    uint32_t    abi;            /* QNOT_TRANSPORT_ABI */
    const char *node_name;      /* this node's name */
    unsigned    announce_ms;    /* interval between announcements */
    unsigned    lost_ms;        /* a peer not heard for this long is lost */
    void       *arg;            /* passed back to every callback */

    /* A peer was heard for the first time, or again after it was lost.
     * addr is a printable address, for logs only. */
    void (*peer_up)(void *arg, const char *name, const char *addr);

    /* A peer was not heard for lost_ms, or said goodbye. */
    void (*peer_down)(void *arg, const char *name);

    /* A message arrived from a peer. The buffer is valid during the call. */
    void (*message)(void *arg, const char *peer, const void *buf, size_t len);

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

    /* Send one message to a peer, at most QNOT_MSG_MAX bytes. Messages to
     * one peer arrive in the order they were sent. May be called from
     * several threads. Return 0 or an errno value: ENOTCONN if the peer is
     * not known or not up, EMSGSIZE if the message is too large, or the
     * error of the connection (the next call reconnects). */
    int  (*send)(void *ctx, const char *peer, const void *buf, size_t len);

    /* Announce departure, stop all threads, free everything. */
    void (*stop)(void *ctx);
};

#ifdef __cplusplus
}
#endif

#endif /* QNOT_TRANSPORT_H */
