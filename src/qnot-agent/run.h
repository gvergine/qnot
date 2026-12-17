/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Programs that qnot-on started on this node for another one. See "Programs" in
 * proto.h.
 */
#ifndef QNOT_AGENT_RUN_H
#define QNOT_AGENT_RUN_H

#include "proto.h"

#include <stdbool.h>
#include <stddef.h>

struct child;

/* A message on a directory of this node, as it came from the peer. */
struct run_request {
    const struct qnot_hdr *h;
    const unsigned char   *body;
    size_t                 len;
};

/* Start the thread that waits for the programs. Returns 0 or an errno value. */
int  run_start_reaper(void);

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

/* The agent ends: all programs get SIGHUP. */
void run_stop(void);

#endif /* QNOT_AGENT_RUN_H */
