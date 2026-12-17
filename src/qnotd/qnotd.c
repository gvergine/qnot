/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnotd: the qnot daemon.
 *
 * Owns /net as a resource manager. /net lists this node and every peer
 * reported by the transport module; /net/<node> is a directory.
 *
 * This node's requests for paths below /net/<node>/ are forwarded to that
 * node by client.c. Requests from other nodes are passed by server.c to agents
 * (src/qnot-agent/), which execute them.
 *
 * It starts as root and gives that up before it accepts another node.
 */
#include <qnot/transport.h>

#include "client.h"
#include "config.h"
#include "link.h"
#include "policy.h"
#include "proto.h"
#include "rights.h"
#include "server.h"
#include "tls.h"
#include "usage.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* iofunc.h first: it defines RESMGR_OCB_T, which dispatch.h would
 * otherwise default to void. */
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <secpol/secpol.h>
#include <sys/slog2.h>

#define QNOT_MOUNT     "/net"
#define QNOT_CONFIG    "/etc/qnot.conf"
#define MAX_NODES      64
#define DIRBUF_SIZE    4096

/*
 * A node that is lost keeps its slot, and with it its inode and device numbers,
 * until another node needs the slot. So no pointer to a slot is kept without
 * g_lock: see struct target.
 */
struct node {
    bool          used;        /* slot holds a name */
    bool          active;      /* listed under /net */
    uint64_t      lost;        /* not active: the higher, the later it was lost */
    char          name[QNOT_NAME_MAX + 1];
    iofunc_attr_t attr;        /* /net/<name>, a directory */
};

static iofunc_attr_t   g_net_attr;                 /* /net itself */
static struct node     g_nodes[MAX_NODES];         /* slot 0 is this node */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_verbose = 1;
static atomic_bool g_dropped;   /* root is gone: other nodes may come */
static bool g_stop;             /* set by the main thread only */
static int g_stop_coid = -1;    /* connection to the dispatch channel */
static int g_stop_code;         /* pulse code that stops the main loop */

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

/* The messages of a running qnotd go to slogger2 only: slog2info -b qnotd.
 * Its standard error is for the reasons why it does not start. */
static slog2_buffer_t g_slog;

static bool log_open(void)
{
    slog2_buffer_set_config_t config = {
        .num_buffers = 1,
        .buffer_set_name = "qnotd",
        .verbosity_level = SLOG2_DEBUG2,
        .buffer_config = { { .buffer_name = "qnotd", .num_pages = 16 } },
    };
    if (slog2_register(&config, &g_slog, 0) == 0)
        return true;
    perror("qnotd: slog2_register, does slogger2 run?");
    return false;
}

static void vlogf(int level, const char *fmt, va_list ap)
{
    static const uint8_t severity[] = { SLOG2_ERROR, SLOG2_INFO, SLOG2_DEBUG1 };
    if (level > g_verbose)
        return;
    char text[512];
    vsnprintf(text, sizeof text, fmt, ap);
    slog2c(g_slog, 0, severity[level < 2 ? level : 2], text);
}

static void logf_(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void logf_(int level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlogf(level, fmt, ap);
    va_end(ap);
}

static void host_log(void *arg, int level, const char *fmt, ...)
{
    va_list ap;
    (void)arg;
    va_start(ap, fmt);
    vlogf(level, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* Node table                                                          */
/* ------------------------------------------------------------------ */

/* Caller holds g_lock. */
static struct node *node_find(const char *name, size_t len)
{
    for (int i = 0; i < MAX_NODES; i++) {
        struct node *n = &g_nodes[i];
        if (n->used && strlen(n->name) == len && memcmp(n->name, name, len) == 0)
            return n;
    }
    return NULL;
}

/* Give a slot a name and a directory attribute. Caller holds g_lock. */
static void node_claim(struct node *n, const char *name)
{
    n->used = true;
    snprintf(n->name, sizeof n->name, "%s", name);
    iofunc_attr_init(&n->attr, S_IFDIR | 0555, &g_net_attr, NULL);
    n->attr.inode = (ino_t)(n - g_nodes) + 2;
}

/* Mark a node active: in the slot it had before, else in an unused one, else
 * in that of the node which is lost for the longest time. Slot 0 is reserved
 * for this node and claimed in main(). */
static void node_up(const char *name)
{
    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(name, strlen(name));
    if (!n) {
        for (int i = 1; i < MAX_NODES; i++) {
            struct node *s = &g_nodes[i];
            if (!s->active && (!n || s->lost < n->lost))
                n = s;                      /* never used: lost is 0 */
        }
        if (!n) {
            pthread_mutex_unlock(&g_lock);
            logf_(0, "node table full, ignoring %s", name);
            return;
        }
        node_claim(n, name);
    }
    n->active = true;
    pthread_mutex_unlock(&g_lock);
}

static void node_down(const char *name)
{
    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(name, strlen(name));
    if (n && n != &g_nodes[0] && n->active) {
        static uint64_t count;
        n->active = false;
        n->lost = ++count;
    }
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Transport callbacks                                                 */
/* ------------------------------------------------------------------ */

static bool host_peer_up(void *arg, const char *name, const char *addr,
                         uint32_t session)
{
    (void)arg;
    /* The transport announces it again. */
    if (!atomic_load(&g_dropped) || !link_peer_up(name, session))
        return false;
    logf_(2, "session with %s (%s)", name, addr);
    if (!tls_peer_up(name, addr, session)) {
        link_peer_down(name);
        return false;
    }
    return true;
}

/* tls.c accepted the peer. */
static void peer_ready(const char *name, const char *addr, uint32_t session)
{
    link_ready(name, session);
    logf_(1, "peer up: %s (%s)", name, addr);
    node_up(name);
}

static void host_peer_down(void *arg, const char *name)
{
    (void)arg;
    if (tls_peer_down(name))
        logf_(1, "peer down: %s", name);
    else
        logf_(2, "session ended: %s", name);
    node_down(name);
    link_peer_down(name);
    server_peer_down(name);
    client_peer_down(name);
}

static bool host_block(void *arg, const char *peer, const void *buf, size_t len)
{
    (void)arg;
    return tls_block(peer, buf, len);
}

static bool on_message(const char *peer, void *msg, size_t len, int err, bool *keep)
{
    struct qnot_hdr h;

    memcpy(&h, msg, sizeof h);
    if (h.type == QNOT_EVENT)
        client_event(peer, &h);
    else if (!(h.type & QNOT_REPLY))
        return server_request(peer, msg, len, err, keep);
    else
        client_reply(peer, msg, len, err);
    return true;
}

/* ------------------------------------------------------------------ */
/* Resource manager                                                    */
/* ------------------------------------------------------------------ */

/* What a path from a connect message, relative to /net, refers to. The node is
 * a copy: its slot can get another node at any time. */
struct target {
    unsigned      number;           /* slot; only valid with a name */
    char          name[QNOT_NAME_MAX + 1];  /* "": /net itself */
    iofunc_attr_t attr;             /* of /net/<name> */
    bool          self;             /* it is this node */
    const char   *path;             /* below the node; "" for the node itself */
};

static int resolve(const char *path, struct target *t)
{
    memset(t, 0, sizeof *t);
    t->path = "";
    if (path[0] == '\0')
        return EOK;

    const char *slash = strchr(path, '/');
    size_t len = slash ? (size_t)(slash - path) : strlen(path);
    if (len > QNOT_NAME_MAX)
        return ENAMETOOLONG;
    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(path, len);
    if (n && n->active) {
        t->number = (unsigned)(n - g_nodes);
        t->attr = n->attr;
        t->self = n == &g_nodes[0];
        memcpy(t->name, n->name, sizeof t->name);
    }
    pthread_mutex_unlock(&g_lock);
    if (!t->name[0])
        return ENOENT;
    if (slash)
        t->path = slash + 1;
    return EOK;
}

/* /net/<this node>/x is /x: send the client there, so that it costs nothing
 * after the open. */
static int redirect(resmgr_context_t *ctp, const struct _io_connect *c,
                    const char *path)
{
    char local[PATH_MAX];
    int n = snprintf(local, sizeof local, "/%s", path);
    if (n >= (int)sizeof local)
        return ENAMETOOLONG;
    return client_reply_link(ctp->rcvid, c,
                             (long)(_IO_CONNECT_RET_FLAG | _IO_CONNECT_RET_LINK),
                             local, (size_t)n);
}

/* Whether the client may use /net at all. It needs the right to search it, as for
 * any directory. A name below is then a matter for the other node. */
static int net_allowed(resmgr_context_t *ctp)
{
    struct _client_info *info = NULL;

    if ((g_net_attr.mode & 0111) == 0111 && !g_net_attr.acl)
        return EOK;
    int rc = iofunc_client_info_ext(ctp, 0, &info, IOFUNC_CLIENTINFO_GETGROUPS);
    if (rc == EOK) {
        rc = iofunc_check_access(ctp, &g_net_attr, S_IEXEC, info);
        (void)iofunc_client_info_ext_free(&info);
    }
    return rc;
}

/* An agent finds nothing here: the paths that it opens came from another node,
 * and a symbolic link could lead them back there. The programs of qnot-on are
 * other processes. */
static int net_open(resmgr_context_t *ctp, io_open_t *msg,
                    RESMGR_HANDLE_T *handle, void *extra)
{
    static struct target t;         /* single dispatch thread */
    int rc = resolve(msg->connect.path, &t);

    (void)handle;
    if (server_is_agent(ctp->info.pid))
        return ENOENT;
    if (msg->connect.path[0] == '\0')               /* /net */
        return iofunc_open_default(ctp, msg, &g_net_attr, extra);
    int allowed = net_allowed(ctp);
    if (allowed != EOK)
        return allowed;
    if (rc != EOK)
        return rc;
    /* stat() of /net/<node>: answered here, so that "ls -l /net" does not
     * depend on every node. The file is closed again with this message, so t
     * lives long enough. */
    if (t.path[0] == '\0' && msg->connect.subtype == _IO_CONNECT_COMBINE_CLOSE &&
        client_combined_type(ctp, msg) == _IO_STAT)
        return iofunc_open_default(ctp, msg, &t.attr, extra);
    if (t.self)
        return redirect(ctp, &msg->connect, t.path);
    return client_open(ctp, msg, t.name, t.number, t.path);
}

/* The calls that change or read a name. path2 is NULL if there is none. */
static int net_path_op(resmgr_context_t *ctp, io_open_t *msg, unsigned op,
                       const char *path, const char *path2)
{
    struct target t;
    int rc = resolve(msg->connect.path, &t);

    if (server_is_agent(ctp->info.pid))
        return ENOENT;
    int allowed = net_allowed(ctp);
    if (allowed != EOK)
        return allowed;
    if (rc == ENOENT && op == QNOT_C_MKNOD && !strchr(msg->connect.path, '/'))
        return EPERM;                               /* mkdir /net/new */
    if (rc != EOK)
        return rc;
    if (t.path[0] == '\0') {                        /* /net or /net/<node> */
        switch (op) {
        case QNOT_C_READLINK: return EINVAL;
        case QNOT_C_UNLINK:   return EBUSY;
        case QNOT_C_RENAME:   return EBUSY;
        default:              return EEXIST;
        }
    }
    if (t.self)
        return redirect(ctp, &msg->connect, t.path);
    return client_path_op(ctp, msg, t.name, op,
                          path ? path : t.path, path2 ? path2 : "");
}

static int net_unlink(resmgr_context_t *ctp, io_unlink_t *msg,
                      RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)handle;
    (void)reserved;
    return net_path_op(ctp, (io_open_t *)msg, QNOT_C_UNLINK, NULL, NULL);
}

static int net_mknod(resmgr_context_t *ctp, io_mknod_t *msg,
                     RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)handle;
    (void)reserved;
    return net_path_op(ctp, (io_open_t *)msg, QNOT_C_MKNOD, NULL, NULL);
}

static int net_readlink(resmgr_context_t *ctp, io_readlink_t *msg,
                        RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)handle;
    (void)reserved;
    return net_path_op(ctp, (io_open_t *)msg, QNOT_C_READLINK, NULL, NULL);
}

/* Rename and hard link: the connect path is the new name, the extra data the
 * existing one, both relative to /net. */
static int two_paths(resmgr_context_t *ctp, io_open_t *msg, unsigned op,
                     const char *oldpath)
{
    struct target from, to;
    int rc = resolve(oldpath, &from);
    if (rc == EOK)
        rc = resolve(msg->connect.path, &to);
    if (rc != EOK)
        return rc;
    if (strcmp(from.name, to.name) != 0)
        return EXDEV;
    if (from.path[0] == '\0')
        return EBUSY;
    return net_path_op(ctp, msg, op, from.path, to.path);
}

static int net_rename(resmgr_context_t *ctp, io_rename_t *msg,
                      RESMGR_HANDLE_T *handle, io_rename_extra_t *extra)
{
    (void)handle;
    if (msg->connect.extra_type != _IO_CONNECT_EXTRA_RENAME || !extra)
        return ENOSYS;
    return two_paths(ctp, (io_open_t *)msg, QNOT_C_RENAME, extra->path);
}

static int net_link(resmgr_context_t *ctp, io_link_t *msg,
                    RESMGR_HANDLE_T *handle, io_link_extra_t *extra)
{
    (void)handle;
    if (!extra)
        return ENOSYS;
    if (msg->connect.extra_type == _IO_CONNECT_EXTRA_LINK)
        return two_paths(ctp, (io_open_t *)msg, QNOT_C_LINK, extra->path);
    if (msg->connect.extra_type == _IO_CONNECT_EXTRA_SYMLINK)
        return net_path_op(ctp, (io_open_t *)msg, QNOT_C_SYMLINK, NULL,
                           extra->path);
    return ENOSYS;
}

static int net_unblock(resmgr_context_t *ctp, io_pulse_t *msg,
                       RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)msg;
    (void)handle;
    (void)reserved;
    return client_unblock(ctp);
}

/* Append one entry; return its size, or 0 if it does not fit. */
static size_t dirent_put(char *buf, size_t room, ino_t ino, off_t off,
                         const char *name)
{
    size_t namelen = strlen(name);
    size_t reclen = (offsetof(struct dirent, d_name) + namelen + 1 + 7) & ~(size_t)7;
    struct dirent *d = (struct dirent *)buf;

    if (reclen > room)
        return 0;
    memset(d, 0, reclen);
    d->d_ino = ino;
    d->d_offset = off;
    d->d_reclen = (int16_t)reclen;
    d->d_namelen = (int16_t)namelen;
    memcpy(d->d_name, name, namelen + 1);
    return reclen;
}

static int net_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    static _Alignas(8) char buf[DIRBUF_SIZE];   /* single dispatch thread */
    size_t room, used = 0;
    int status;

    if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK)
        return status;
    /* readdir() marks its reads with _IO_XTYPE_READDIR. */
    switch (msg->i.xtype & _IO_XTYPE_MASK) {
    case _IO_XTYPE_NONE:
    case _IO_XTYPE_READDIR:
        break;
    default:
        return ENOSYS;
    }

#ifdef _IO_READ_GET_NBYTES
    size_t want = _IO_READ_GET_NBYTES(msg);
#else
    size_t want = msg->i.nbytes;
#endif
    room = want < sizeof buf ? want : sizeof buf;

    if (ocb->attr == &g_net_attr) {
        /* ocb->offset is the next slot to report. */
        pthread_mutex_lock(&g_lock);
        while (ocb->offset < MAX_NODES) {
            struct node *n = &g_nodes[ocb->offset];
            if (n->used && n->active) {
                size_t sz = dirent_put(buf + used, room - used, n->attr.inode,
                                       ocb->offset, n->name);
                if (sz == 0)
                    break;
                used += sz;
            }
            ocb->offset++;
        }
        pthread_mutex_unlock(&g_lock);
    }

    if (used)
        ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    MsgReply(ctp->rcvid, (long)used, buf, used);
    return _RESMGR_NOREPLY;
}

/* ------------------------------------------------------------------ */
/* Startup                                                             */
/* ------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    /* The signal may be delivered to any thread; the pulse always wakes the
     * main one. MsgSendPulse() is safe in a signal handler. */
    MsgSendPulse(g_stop_coid, -1, g_stop_code, 0);
}

static int on_stop_pulse(message_context_t *ctp, int code, unsigned flags,
                         void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    g_stop = true;
    return 0;
}

static const struct qnot_transport *load_transport(const char *dir, const char *name,
                                                   void **dl)
{
    char path[512];
    const struct qnot_transport *t;

    snprintf(path, sizeof path, "%s/qnot-%s.so", dir, name);
    *dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!*dl) {
        logf_(0, "cannot load %s: %s", path, dlerror());
        return NULL;
    }
    t = dlsym(*dl, QNOT_TRANSPORT_SYMBOL);
    if (!t) {
        logf_(0, "%s: no symbol %s", path, QNOT_TRANSPORT_SYMBOL);
        return NULL;
    }
    if (t->abi != QNOT_TRANSPORT_ABI) {
        logf_(0, "%s: transport ABI %u, expected %u", path, t->abi, QNOT_TRANSPORT_ABI);
        return NULL;
    }
    return t;
}

int main(int argc, char **argv)
{
    char name[QNOT_NAME_MAX + 1] = "";
    const char *transport = "tcp", *topts = NULL, *dlldir = "/lib/dll";
    const char *agent = "/usr/sbin/qnot-agent";
    const char *config = NULL;
    char *fixed = NULL;
    unsigned announce_ms = 1000, lost_ms = 3000;
    unsigned max_prio = 63, net_prio = 21;
    int opt;

    while ((opt = getopt(argc, argv, "c:n:t:o:L:A:a:l:p:P:S:vqVh")) != -1) {
        switch (opt) {
        case 'c': config = optarg; break;
        case 'n': snprintf(name, sizeof name, "%s", optarg); break;
        case 't': transport = optarg; break;
        case 'o': topts = optarg; break;
        case 'L': dlldir = optarg; break;
        case 'A': agent = optarg; break;
        case 'a': announce_ms = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'l': lost_ms = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'p': max_prio = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'P': net_prio = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'S': fixed = optarg; break;
        case 'v': g_verbose++; break;
        case 'q': g_verbose--; break;
        case 'V': puts("qnotd " QNOT_VERSION); return 0;
        case 'h': fputs(USAGE, stdout); return 0;
        default:  fputs(USAGE, stderr); return 1;
        }
    }
    if (announce_ms == 0 || lost_ms <= announce_ms) {
        fprintf(stderr, "qnotd: need 0 < announce_ms < lost_ms\n");
        return 1;
    }
    if (!log_open())
        return 1;
    policy_open();
    if (!config_load(config ? config : QNOT_CONFIG, !config, logf_))
        return 1;
    if (strcmp(transport, "none") != 0 && !config_insecure() && !config_tls()) {
        fprintf(stderr, "qnotd: %s: needs the lines tls key, tls cert and tls ca, "
                "or the line insecure\n", config ? config : QNOT_CONFIG);
        return 1;
    }
    if (config_insecure())
        logf_(0, "insecure: without TLS, any computer of the network can claim "
                 "to be a node");
    /* Every thread is started by this one or by one of those, and inherits the
     * priority. This thread itself runs at that of the client it serves. */
    struct sched_param own;
    int policy;
    pthread_getschedparam(pthread_self(), &policy, &own);
    if (max_prio < 1 || max_prio > 255 ||
        pthread_setschedprio(pthread_self(), (int)net_prio) != 0) {
        fprintf(stderr, "qnotd: no such priority\n");
        return 1;
    }
    if (name[0] == '\0' && gethostname(name, sizeof name) != 0) {
        perror("qnotd: gethostname");
        return 1;
    }
    name[sizeof name - 1] = '\0';
    if (!tls_setup(name, config_tls()))
        return 1;

    /* /net and this node. */
    iofunc_attr_init(&g_net_attr, S_IFDIR | 0555, NULL, NULL);
    g_net_attr.inode = 1;
    pthread_mutex_lock(&g_lock);
    node_claim(&g_nodes[0], name);
    g_nodes[0].active = true;
    pthread_mutex_unlock(&g_lock);

    if (fixed) {
        for (char *save = NULL, *tok = strtok_r(fixed, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save))
            if (strcmp(tok, name) != 0)
                node_up(tok);
    }

    /* Resource manager for /net. */
    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("qnotd: dispatch_create");
        return 1;
    }
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    connect_funcs.open = net_open;
    connect_funcs.unlink = net_unlink;
    connect_funcs.rename = net_rename;
    connect_funcs.mknod = net_mknod;
    connect_funcs.readlink = net_readlink;
    connect_funcs.link = net_link;
    connect_funcs.unblock = net_unblock;
    io_funcs.read = net_read;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    /* The policy can have another owner, mode and ACL for /net. */
    if (secpol_resmgr_attach(NULL, dpp, &rattr, QNOT_MOUNT, _FTYPE_ANY,
                             _RESMGR_FLAG_DIR, &connect_funcs, &io_funcs,
                             &g_net_attr, NULL) == -1) {
        perror("qnotd: resmgr_attach " QNOT_MOUNT);
        return 1;
    }

    /* Server side: passes requests from other nodes to agents. */
    link_start(logf_, on_message, client_direct);
    link_set_alive(announce_ms);
    tls_start(&(struct tls_calls){ .log = logf_, .ready = peer_ready,
                                   .block = link_block, .flush = link_flush });
    struct server_options so = { .log = logf_, .verbose = g_verbose,
                                 .agent = agent, .max_prio = max_prio };
    int src = server_start(&so);
    if (src) {
        logf_(0, "server: %s", strerror(src));
        return 1;
    }

    /* Client side: forwards this node's requests. */
    int crc = client_start(dpp, logf_);
    if (crc) {
        logf_(0, "client: %s", strerror(crc));
        return 1;
    }

    /* Transport. */
    void *dl = NULL, *tctx = NULL;
    const struct qnot_transport *t = NULL;
    if (strcmp(transport, "none") != 0) {
        t = load_transport(dlldir, transport, &dl);
        if (!t)
            return 1;
        struct qnot_host host = {
            .abi = QNOT_TRANSPORT_ABI,
            .node_name = name,
            .announce_ms = announce_ms,
            .lost_ms = lost_ms,
            .arg = NULL,
            .peer_up = host_peer_up,
            .peer_down = host_peer_down,
            .block = host_block,
            .log = host_log,
        };
        int rc = t->start(&host, topts, &tctx);
        if (rc) {
            logf_(0, "transport %s: %s", transport, strerror(rc));
            return 1;
        }
        link_set_transport(t, tctx);
    }
    pthread_setschedprio(pthread_self(), own.sched_priority);
    int drc = rights_drop(net_prio);
    if (drc) {
        logf_(0, "cannot change to user %d: %s", (int)config_user()->uid,
              strerror(drc));
        return 1;
    }
    atomic_store(&g_dropped, true);

    g_stop_code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_stop_pulse, NULL);
    g_stop_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (g_stop_code == -1 || g_stop_coid == -1) {
        perror("qnotd: stop pulse");
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    /* Output in the background, or to a pipe that is closed, must not stop
     * qnotd. */
    signal(SIGTTOU, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    logf_(1, "%s serving " QNOT_MOUNT " (transport %s)", name, transport);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (!g_stop) {
        dispatch_context_t *got = dispatch_block(ctp);
        if (!got) {
            if (errno == EINTR)
                continue;
            logf_(0, "dispatch_block: %s", strerror(errno));
            break;
        }
        ctp = got;
        client_prepare(&ctp->resmgr_context);
        dispatch_handler(ctp);
    }

    logf_(1, "stopping");
    server_stop();
    link_stop();
    tls_stop();
    if (t)
        t->stop(tctx);
    return 0;
}
