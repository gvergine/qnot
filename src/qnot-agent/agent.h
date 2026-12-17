/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-agent: executes the requests of one peer on this node, as one local user.
 * qnotd starts it.
 */
#ifndef QNOT_AGENT_H
#define QNOT_AGENT_H

#include "agent_msg.h"
#include "proto.h"

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define CANCEL_SIG   SIGUSR1

/* A request that a thread executes. */
struct job {
    struct qnot_hdr h;
    uint32_t        number;
    uint32_t        worker;
    uint16_t        flags;          /* AGENT_REPLY, AGENT_LATER */
    bool            later;          /* run.c sends the reply */
    uint32_t        handle;         /* of the reply, as the next three */
    int32_t         status;
    unsigned char  *data;           /* malloc */
    size_t          len;
};

extern const char *g_peer;          /* the node that this agent works for */
extern bool g_programs;             /* the peer may start programs */
extern bool g_only_fds;             /* for descriptors of qnot-on, no files */

void agent_log(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Whether the request was interrupted. A blocking call then returns EINTR; the
 * signal is repeated until the job has its result. */
bool job_cancelled(struct job *j);

/* Set the reply. It is sent after the job; data is freed then. */
void job_reply(struct job *j, uint32_t handle, int32_t status,
               unsigned char *data, size_t len);

/* Send the reply now. Returns when it is sent. */
void job_send(struct job *j, uint32_t handle, int32_t status,
              const void *data, size_t len);

/* Send something else to the peer: at most AGENT_POST_MAX bytes. */
void agent_post(const struct qnot_hdr *h, const void *data, size_t len);

/* files.c. body is what follows the label. */
int  files_start(void);
void files_connect(struct job *j, const unsigned char *body, size_t len);
void files_io(struct job *j, const unsigned char *body, size_t len);
void files_close(uint32_t handle);

#endif /* QNOT_AGENT_H */
