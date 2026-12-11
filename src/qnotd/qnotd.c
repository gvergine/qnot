/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnotd: the qnot daemon.
 *
 * Owns /net as a resource manager. /net lists this node and every peer
 * reported by the transport module; /net/<node> is a directory.
 *
 * Stage 1 (this version): discovery only. Paths below /net/<node>/ are not
 * forwarded yet and fail with ENOSYS.
 */
#include <qnot/transport.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>

#define QNOT_MOUNT     "/net"
#define MAX_NODES      64
#define DIRBUF_SIZE    4096

struct node {
    bool          used;        /* slot holds a name (kept after a peer is lost) */
    bool          active;      /* listed under /net */
    char          name[QNOT_NAME_MAX + 1];
    iofunc_attr_t attr;        /* /net/<name>, a directory */
};

static iofunc_attr_t   g_net_attr;                 /* /net itself */
static struct node     g_nodes[MAX_NODES];         /* slot 0 is this node */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_verbose = 1;
static volatile sig_atomic_t g_stop;

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

static void vlogf(int level, const char *fmt, va_list ap)
{
    if (level > g_verbose)
        return;
    fprintf(stderr, "qnotd: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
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

/* Mark a node active, reusing its slot if it was seen before. Slot 0 is
 * reserved for this node and claimed in main(). */
static void node_up(const char *name)
{
    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(name, strlen(name));
    if (!n) {
        for (int i = 1; i < MAX_NODES && !n; i++)
            if (!g_nodes[i].used)
                n = &g_nodes[i];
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

/* Slots are never freed: an open OCB may still point at the attr. */
static void node_down(const char *name)
{
    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(name, strlen(name));
    if (n && n != &g_nodes[0])
        n->active = false;
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Transport callbacks                                                 */
/* ------------------------------------------------------------------ */

static void host_peer_up(void *arg, const char *name, const char *addr)
{
    (void)arg;
    logf_(1, "peer up: %s (%s)", name, addr);
    node_up(name);
}

static void host_peer_down(void *arg, const char *name)
{
    (void)arg;
    logf_(1, "peer down: %s", name);
    node_down(name);
}

static void host_message(void *arg, const char *peer, const void *buf, size_t len)
{
    (void)arg; (void)buf;
    logf_(2, "message from %s, %zu bytes (ignored in this version)", peer, len);
}

/* ------------------------------------------------------------------ */
/* Resource manager                                                    */
/* ------------------------------------------------------------------ */

static int net_open(resmgr_context_t *ctp, io_open_t *msg,
                    RESMGR_HANDLE_T *handle, void *extra)
{
    const char *path = msg->connect.path;
    const char *slash;
    size_t len;
    int rc;

    (void)handle;
    if (path[0] == '\0')                            /* /net */
        return iofunc_open_default(ctp, msg, &g_net_attr, extra);

    slash = strchr(path, '/');
    len = slash ? (size_t)(slash - path) : strlen(path);
    if (len > QNOT_NAME_MAX)
        return ENAMETOOLONG;

    pthread_mutex_lock(&g_lock);
    struct node *n = node_find(path, len);
    if (!n || !n->active) {
        pthread_mutex_unlock(&g_lock);
        return ENOENT;
    }
    if (!slash || slash[1] == '\0') {               /* /net/<node> */
        rc = iofunc_open_default(ctp, msg, &n->attr, extra);
        pthread_mutex_unlock(&g_lock);
        return rc;
    }
    pthread_mutex_unlock(&g_lock);

    /* /net/<node>/<path>: forwarding comes in the next stage. */
    logf_(2, "open %s: not forwarded yet", path);
    return ENOSYS;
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
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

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
    /* /net/<node>: listed as empty until forwarding exists. */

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
    g_stop = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [-n name] [-t transport] [-o options] [-L dir]\n"
        "          [-a announce_ms] [-l lost_ms] [-S node,node,...] [-v|-q]\n"
        "  -n name       node name (default: hostname)\n"
        "  -t transport  load <dir>/qnot-<transport>.so (default tcp);\n"
        "                'none' runs without a transport\n"
        "  -o options    transport options, e.g. if=vtnet0,group=239.255.42.1\n"
        "  -L dir        directory of transport modules (default /lib/dll)\n"
        "  -a ms         announcement interval (default 1000)\n"
        "  -l ms         a peer not heard for this long is lost (default 3000)\n"
        "  -S list       add fixed nodes to /net, for tests without a network\n"
        "  -v / -q       more / less output\n", prog);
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
    char *fixed = NULL;
    unsigned announce_ms = 1000, lost_ms = 3000;
    int opt;

    while ((opt = getopt(argc, argv, "n:t:o:L:a:l:S:vqh")) != -1) {
        switch (opt) {
        case 'n': snprintf(name, sizeof name, "%s", optarg); break;
        case 't': transport = optarg; break;
        case 'o': topts = optarg; break;
        case 'L': dlldir = optarg; break;
        case 'a': announce_ms = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'l': lost_ms = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'S': fixed = optarg; break;
        case 'v': g_verbose++; break;
        case 'q': g_verbose--; break;
        default:  usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }
    if (announce_ms == 0 || lost_ms <= announce_ms) {
        fprintf(stderr, "qnotd: need 0 < announce_ms < lost_ms\n");
        return 1;
    }
    if (name[0] == '\0' && gethostname(name, sizeof name) != 0) {
        perror("qnotd: gethostname");
        return 1;
    }
    name[sizeof name - 1] = '\0';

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
    io_funcs.read = net_read;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    if (resmgr_attach(dpp, &rattr, QNOT_MOUNT, _FTYPE_ANY, _RESMGR_FLAG_DIR,
                      &connect_funcs, &io_funcs, &g_net_attr) == -1) {
        perror("qnotd: resmgr_attach " QNOT_MOUNT);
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
            .message = host_message,
            .log = host_log,
        };
        int rc = t->start(&host, topts, &tctx);
        if (rc) {
            logf_(0, "transport %s: %s", transport, strerror(rc));
            return 1;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;       /* no SA_RESTART: interrupt MsgReceive */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    logf_(1, "%s serving " QNOT_MOUNT " (transport %s)", name, transport);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (!g_stop) {
        dispatch_context_t *got = dispatch_block(ctp);
        if (!got) {
            if (errno == EINTR)
                continue;
            perror("qnotd: dispatch_block");
            break;
        }
        ctp = got;
        dispatch_handler(ctp);
    }

    logf_(1, "stopping");
    if (t)
        t->stop(tctx);
    return 0;
}
