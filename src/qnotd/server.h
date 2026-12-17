/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Server side of qnotd: passes requests from other nodes to agents, which
 * execute them on this node as the user that the configuration tells.
 */
#ifndef QNOTD_SERVER_H
#define QNOTD_SERVER_H

#include "proto.h"

#include <qnot/transport.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/neutrino.h>
#include <sys/types.h>

struct server_options {
    void      (*log)(int level, const char *fmt, ...);
    int         verbose;
    const char *agent;              /* path of qnot-agent */
    unsigned    max_prio;           /* highest priority of a request */
};

/* Start the threads, at the priority of the caller. Returns 0 or an errno
 * value. */
int  server_start(const struct server_options *o);

/* A message from a peer that carries a request; parameters and result as
 * link_message_fn. Returns false if the request can be neither executed nor
 * answered. */
bool server_request(const char *peer, void *buf, size_t len, int err, bool *keep);

/* A peer was lost: its agent ends, and with it all that the peer had open
 * here. */
void server_peer_down(const char *peer);

/* Take no more requests, and end the agents. */
void server_stop(void);

/* Whether a process is an agent of this qnotd. */
bool server_is_agent(pid_t pid);

/* Reply to this client with the process id of the agent that opens the
 * descriptors of qnot-on for programs on a peer, as to
 * QNOT_DCMD_AGENT. Starts the agent if there is none. Returns 0 if the client is
 * answered now or later, or an errno value. */
int  server_agent_pid(const char *peer, rcvid_t client);

/* Replace the handles of dupfd_register() by keys with which programs on this peer
 * can open them, see QNOT_DCMD_FDS. Later calls of the same owner replace earlier
 * ones. Returns 0 or an errno value. */
int  server_fds_grant(const char *peer, const void *owner, struct qnot_fds *fds);
void server_fds_revoke(const void *owner);

#endif /* QNOTD_SERVER_H */
