/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot node-to-node protocol, carried in transport messages.
 *
 * A message travels in blocks of at most QNOT_BLOCK_MAX bytes, each with a
 * struct qnot_block in front. The blocks of one message come in order, but
 * those of others can come between them. With QNOT_DROP the sender gives up a
 * message that it has sent in part; the receiver forgets it.
 *
 * Every message starts with an address label, struct qnot_hdr. What follows
 * is either a path request, or a QNX message or reply exactly as the client
 * or the server produced it: qnot does not translate I/O messages, except
 * _IO_NOTIFY (see below).
 *
 * Integers are in the native byte order: qnot only connects nodes with the
 * same byte order and word size.
 *
 *   CONNECT client -> server  qnot_hdr (status = largest reply the client
 *                             accepts) + qnot_connect + path + path2 (both
 *                             NUL-terminated, path2 empty if unused) + for
 *                             OPEN optionally a raw QNX message
 *           server -> client  REPLY: status or -errno; for OPEN the handle
 *                             of the new open; for READLINK the link text
 *   IO      client -> server  qnot_hdr (handle; status = largest reply the
 *                             client accepts) + raw QNX message
 *           server -> client  REPLY: status (MsgSend() result or -errno) +
 *                             raw reply bytes. For an _IO_NOTIFY that arms
 *                             an event, handle is the number of the arm.
 *   EVENT   server -> client  qnot_hdr (handle; req_id = number of the arm;
 *                             status = the conditions that are met, as
 *                             _NOTIFY_CONDE_*, or 0 if the local server did
 *                             not tell). No reply.
 *   CLOSE   client -> server  qnot_hdr (handle). No reply.
 *   CANCEL  client -> server  qnot_hdr (req_id of an earlier request). The
 *                             server interrupts that request. It has no reply
 *                             of its own: the request is answered as usual,
 *                             mostly with -EINTR. If the request is not known
 *                             any more, the server answers -EINTR; a client
 *                             that already has its reply ignores that.
 *
 * _IO_NOTIFY (select(), poll(), ionotify()) carries an event that the server
 * delivers when a condition is met. The client's event is only valid on the
 * client's node, so the serving qnotd puts its own in the message. When that
 * fires it sends EVENT, and the client's qnotd delivers the client's event.
 * The array that poll() puts after the message has one entry here, with the
 * requested conditions; the serving node fills in the file descriptor.
 * Arms are numbered per handle in the order in which the local server got
 * them, and the reply to an arm is sent before its EVENT.
 *
 * stat(), chmod() and other calls that take a path reach qnotd as an open
 * combined with an I/O message. Both travel in one CONNECT: the server opens
 * the path, sends the message to it and replies with the message's result.
 * With QNOT_CF_ONCE it then closes the path and returns no handle.
 *
 * CONNECT carries what the client's _IO_CONNECT message asked for, one
 * operation per subtype. Paths are below /net/<node>/ on the serving node.
 *
 *   op        path          path2        QNX connect subtype
 *   OPEN      file          -            _IO_CONNECT_OPEN / COMBINE*
 *   UNLINK    file or dir   -            _IO_CONNECT_UNLINK (S_IFDIR in mode
 *                                        means rmdir)
 *   MKNOD     new node      -            _IO_CONNECT_MKNOD (mkdir, mkfifo)
 *   READLINK  link          -            _IO_CONNECT_READLINK
 *   RENAME    old name      new name     _IO_CONNECT_RENAME
 *   LINK      existing      new name     _IO_CONNECT_LINK, EXTRA_LINK
 *   SYMLINK   new link      link text    _IO_CONNECT_LINK, EXTRA_SYMLINK
 *
 * RENAME and LINK need both names on the same node: across nodes the client
 * answers EXDEV itself, as for two filesystems.
 *
 * Programs: qnot-on starts a program on another node with these devctl() commands,
 * on a file descriptor of /net/<node>. They travel as IO. The directory that is
 * open there stands for the program: when it is closed, the program gets
 * SIGHUP.
 *
 *   RUN     struct qnot_run, then directory, arguments and environment as
 *           NUL-terminated strings. Reply: struct qnot_run_reply.
 *   SIGNAL  int32_t: a signal for the process group of the program
 *   WAIT    Reply: int32_t, the status as from waitpid(). It is sent when the
 *           program ends. Until then no thread waits, and a CANCEL is answered
 *           with -EINTR.
 *
 * For the standard input, output and error, qnot-on registers its own
 * descriptors with dupfd_register() for the agent of its node, see
 * QNOT_DCMD_AGENT. With QNOT_DCMD_FDS the qnotd of this node gives it a random key
 * for each. The new program opens /net/<node of qnot-on>/QNOT_FD_PATH<key>, with
 * the key as 16 hexadecimal digits. A key is valid once, for the node of the
 * program, as long as qnot-on has /net/<node> open.
 *
 * A CONNECT carries the user of the client: effective uid and gid, supplementary
 * groups, and the name of the security type. The name, because two policies can
 * have different numbers for a type. The server maps them to a user of its own.
 *
 * prio is the priority of the client, 1 to 255, and in the other direction that
 * of the request that is answered. The server executes the request at this
 * priority, up to a limit of its own.
 *
 * req_id is chosen by the client and copied into the reply, so that several
 * requests to the same peer can be outstanding at once.
 */
#ifndef QNOT_PROTO_H
#define QNOT_PROTO_H

#include <devctl.h>
#include <stdint.h>

#define QNOT_MSG_MAX    (1u << 20) /* largest message, with the label */

struct qnot_block {
    uint32_t number;               /* of the message */
    uint32_t offset;               /* of this block in the message */
    uint32_t total;                /* length of the message */
    uint32_t flags;
};

#define QNOT_DROP       1u
#define QNOT_ALIVE      2u         /* no message: a sign of life, see link.c */

#define QNOT_CONNECT    1u
#define QNOT_IO         2u
#define QNOT_CLOSE      3u
#define QNOT_CANCEL     4u
#define QNOT_EVENT      5u
#define QNOT_REPLY      0x80u      /* OR-ed with the request type */

#define QNOT_C_OPEN      1u
#define QNOT_C_UNLINK    2u
#define QNOT_C_MKNOD     3u
#define QNOT_C_READLINK  4u
#define QNOT_C_RENAME    5u
#define QNOT_C_LINK      6u
#define QNOT_C_SYMLINK   7u

#define QNOT_CF_ONCE     1u        /* OPEN: close after the combined message */

#define QNOT_GROUPS      8u        /* NGROUPS_MAX of QNX */
#define QNOT_TYPE_MAX    63u       /* a longer name counts as no type */

struct qnot_hdr {
    uint16_t type;
    uint16_t prio;
    uint32_t req_id;
    uint32_t handle;
    int32_t  status;
};

/* Follows the header in a CONNECT request. Mirrors the fields of the
 * client's _IO_CONNECT message that the server needs to replay it. */
struct qnot_connect {
    uint16_t op;                   /* QNOT_C_* */
    uint16_t flags;                /* QNOT_CF_* */
    uint32_t ioflag;               /* connect.ioflag, unchanged (OPEN) */
    uint32_t mode;                 /* connect.mode: file type and permissions */
    uint32_t uid;                  /* the client, see above */
    uint32_t gid;
    uint32_t ngroups;
    uint32_t groups[QNOT_GROUPS];
    char     type[QNOT_TYPE_MAX + 1];   /* "" without a security policy */
    /* followed by path and path2, each NUL-terminated, then the combined
     * message, if any */
};

/* No file has such a name. */
#define QNOT_FD_PATH     "\001fd/"

struct qnot_run {
    uint64_t fds[3];               /* keys of QNOT_DCMD_FDS, or 0 for /dev/null */
    uint32_t argc;
    uint32_t envc;
};

struct qnot_run_reply {
    int32_t  pid;
    int32_t  error;                /* errno value, or 0 */
    uint32_t what;                 /* went wrong: QNOT_RUN_* */
};

#define QNOT_RUN_PROGRAM 0u
#define QNOT_RUN_DIR     1u

#define QNOT_DCMD_RUN    __DIOTF(_DCMD_MISC, 0x51, struct qnot_run)
#define QNOT_DCMD_SIGNAL __DIOT(_DCMD_MISC, 0x52, int32_t)
#define QNOT_DCMD_WAIT   __DIOF(_DCMD_MISC, 0x53, int32_t)

/*
 * Answered by the qnotd of the client itself, on an open /net/<node>.
 * AGENT: the process id of its agent that opens the descriptors of qnot-on.
 * FDS: in, up to three dupfd_handle_t for this agent, or 0; out, their keys.
 */
struct qnot_fds {
    uint64_t fd[3];
};

#define QNOT_DCMD_AGENT  __DIOF(_DCMD_MISC, 0x54, int32_t)
#define QNOT_DCMD_FDS    __DIOTF(_DCMD_MISC, 0x55, struct qnot_fds)

#endif /* QNOT_PROTO_H */
