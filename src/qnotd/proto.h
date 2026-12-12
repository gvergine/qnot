/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot node-to-node protocol, carried in transport messages.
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
 * descriptors with dupfd_register() for the qnotd of its node. The new program
 * opens each one as /net/<node of qnot-on>/QNOT_FD_PATH<handle>, with the
 * handle in hexadecimal.
 *
 * req_id is chosen by the client and copied into the reply, so that several
 * requests to the same peer can be outstanding at once.
 */
#ifndef QNOT_PROTO_H
#define QNOT_PROTO_H

#include <devctl.h>
#include <stdint.h>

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

struct qnot_hdr {
    uint16_t type;
    uint16_t reserved;             /* zero */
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
    uint32_t uid;                  /* client's effective uid and gid */
    uint32_t gid;
    /* followed by path and path2, each NUL-terminated, then the combined
     * message, if any */
};

/* No file has such a name. */
#define QNOT_FD_PATH     "\001fd/"

struct qnot_run {
    uint64_t fds[3];               /* dupfd_handle_t, or 0 for /dev/null */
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

#endif /* QNOT_PROTO_H */
