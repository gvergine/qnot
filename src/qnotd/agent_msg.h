/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Messages between qnotd and qnot-agent on the same node.
 *
 * An agent executes the requests of one peer for one local user, and runs as this
 * user. It has a connection to a channel
 * of qnotd and always asks: qnotd only replies. Each worker thread of the agent
 * sends NEXT and stays blocked until there is a request for it. With the
 * following NEXT it returns the result, and qnotd reads the data of the reply
 * from the blocked thread while it sends them to the peer.
 *
 *   NEXT    The result of the request number, unless that is 0: the first time.
 *           Reply: struct agent_job, then the request as it came from the
 *           peer, with its label. A request longer than AGENT_INLINE is cut
 *           there. Number 0 ends the thread.
 *   FETCH   Reply: the rest of the request number, from AGENT_INLINE on.
 *   SEND    The reply of the request number, before the thread is done with
 *           it. Answered when the reply is sent.
 *   POST    Something else for the peer: an EVENT, or the late reply of a
 *           request that returned with AGENT_LATER. Answered at once, with ENOMEM
 *           if it has to be repeated.
 *   ORDERS  From one thread only. Reply: struct agent_order, when there is
 *           one. The first ORDERS tells that the agent is ready.
 *
 * In a CONNECT that opens a file, qnotd puts the handle that the file gets in the
 * label. The agent returns it, or 0 if it has not opened the file.
 */
#ifndef QNOT_AGENT_MSG_H
#define QNOT_AGENT_MSG_H

#include "proto.h"

#include <stdint.h>

/* Arguments of qnot-agent: the process id of qnotd, its channel, the verbosity,
 * the peer, one of these, and the rules "r/path" or "rw/path". */
#define AGENT_FOR_FILES "files"
#define AGENT_FOR_RUN   "run"       /* files, and programs of qnot-on */
#define AGENT_FOR_FDS   "fds"       /* only descriptors of qnot-on */

#define AGENT_THREADS   96u         /* most workers of one agent */
#define AGENT_INLINE    16384u      /* of the request after its label */
#define AGENT_POST_MAX  256u        /* data of a POST */
#define AGENT_HANDLES   1024u       /* a power of two; a file uses the slot
                                     * handle % AGENT_HANDLES */

#define AGENT_NEXT      1u
#define AGENT_FETCH     2u
#define AGENT_SEND      3u
#define AGENT_POST      4u
#define AGENT_ORDERS    5u

/* Flags of NEXT. Without one of them the request has no reply any more. */
#define AGENT_REPLY     1u          /* h and data are the reply */
#define AGENT_LATER     2u          /* the reply comes with POST */

/* Followed by len bytes of data. Of the label only handle and status count,
 * and for POST also type, prio and req_id. */
struct agent_msg {
    uint16_t        type;
    uint16_t        flags;
    uint32_t        worker;         /* 0 to AGENT_THREADS - 1 */
    uint32_t        number;
    uint32_t        len;
    struct qnot_hdr h;
};

struct agent_job {
    uint32_t        number;
    uint32_t        len;            /* of the whole request after the label */
    struct qnot_hdr h;
};

#define AGENT_QUIT      1u          /* end all programs, then the agent */
#define AGENT_CANCEL    2u          /* interrupt the request number */

struct agent_order {
    uint32_t        what;
    uint32_t        worker;
    uint32_t        number;
};

#endif /* QNOT_AGENT_MSG_H */
