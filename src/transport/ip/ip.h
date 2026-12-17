/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The common part of the transport modules over IP. ip.c finds the nodes, keeps
 * the sessions and carries the blocks; a module adds the sockets of its
 * protocol. It defines ip_proto and, with IP_TRANSPORT, the symbol that qnotd
 * loads.
 */
#ifndef QNOT_IP_H
#define QNOT_IP_H

#include <qnot/transport.h>

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LINKS_MAX 2

/* The addresses of a node, one per link. The first one is preferred. */
struct addrs {
    int            n;
    struct in_addr in[LINKS_MAX];
};

struct ip_proto {
    const char *module;         /* "qnot-tcp", for the log */
    const char *label;          /* "tcp", for the log */
    const char *word;           /* first one of an announcement */
    int         links;          /* most links of a node. With more than one,
                                 * each HELLO lists the addresses */
    unsigned    sndbuf;         /* option sndbuf: default and smallest value */
    unsigned    sndbuf_min;

    /* Options of this protocol only, or NULL. Returns false for a wrong one. */
    bool (*options)(const struct qnot_host *host, const char *opts);

    /* A socket that listens on the addresses of this node, or -errno. */
    int  (*listen)(const struct addrs *own, uint16_t port);

    /* A connection from the addresses of this node to those of a peer, within
     * ms, or -errno. sndbuf is the size of its send buffer. */
    int  (*connect)(const struct addrs *own, const struct addrs *peer,
                    uint16_t port, int sndbuf, int ms);

    /* End a connection, also for a thread that waits in recv(). What has been
     * sent still arrives, unless a thread may wait in send(): that one must
     * wake, too. */
    void (*cut)(int fd, bool sending);
};

extern const struct ip_proto ip_proto;

/* For the modules. Ports are in network byte order. */
bool opt_get(const char *opts, const char *key, char *out, size_t outsz);
void set_socket_flags(int fd);
int  wait_connected(int fd, int ms);    /* 0 or an errno value */

int  ip_start(const struct qnot_host *host, const char *opts, void **ctxp);
int  ip_send(void *ctx, const char *peer, uint32_t session, unsigned prio,
             const struct iovec *iov, int parts);
void ip_end(void *ctx, const char *peer, uint32_t session);
void ip_trust(void *ctx, const char *peer, uint32_t session);
void ip_stop(void *ctx);

#define IP_TRANSPORT(text)                                  \
    __attribute__((visibility("default")))                  \
    const struct qnot_transport qnot_transport_entry = {    \
        .abi   = QNOT_TRANSPORT_ABI,                        \
        .name  = text,                                      \
        .start = ip_start,                                  \
        .send  = ip_send,                                   \
        .end   = ip_end,                                    \
        .trust = ip_trust,                                  \
        .stop  = ip_stop,                                   \
    }

#endif /* QNOT_IP_H */
