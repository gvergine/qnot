/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Programs that qnot-on started on this node for another one. See "Programs" in
 * proto.h.
 */
#ifndef QNOTD_RUN_H
#define QNOTD_RUN_H

#include "proto.h"

#include <qnot/transport.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct child;

/* A message on a directory of this node, as it came from the peer. */
struct run_request {
    const char            *peer;
    const struct qnot_hdr *h;
    uid_t                  uid;         /* who opened the directory */
    gid_t                  gid;
    const unsigned char   *body;
    size_t                 len;
};

/* Start the thread that waits for the programs. send: sends a reply. */
int  run_init(void (*log)(int level, const char *fmt, ...),
              void (*send)(const char *peer, const struct qnot_hdr *h,
                           const void *data, size_t len));

/*
 * Handle the message if it is one of the QNOT_DCMD_* commands. *slot belongs to
 * the open directory and is NULL at first. Returns false if it is another
 * message. Sets *later if the reply comes when the program ends; otherwise
 * *status and *reply (malloc) are the reply.
 */
bool run_message(const struct run_request *q, struct child **slot,
                 int32_t *status, unsigned char **reply, size_t *rlen,
                 bool *later);

/* The directory is closed: the program gets SIGHUP. */
void run_closed(struct child *c);

/* qnotd ends: all programs get SIGHUP. */
void run_stop(void);

#endif /* QNOTD_RUN_H */
