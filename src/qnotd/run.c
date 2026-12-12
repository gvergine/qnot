/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Programs that qnot-on started on this node for another one.
 *
 * A program belongs to the open directory that the request to start it came
 * on. It runs in a session of its own, without a controlling terminal: the
 * process ids that a terminal keeps for job control are only valid on the
 * terminal's node.
 */
#include "run.h"
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/queue.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_STRINGS 65536           /* arguments, and variables */

struct child {
    TAILQ_ENTRY(child) link;
    pid_t           pid;            /* also its process group */
    bool            done;
    bool            orphan;         /* the directory is closed */
    int             status;         /* done: as from waitpid() */
    bool            waited;         /* a WAIT has no reply yet */
    struct qnot_hdr wait;           /* its header */
    char            peer[QNOT_NAME_MAX + 1];
};

static void (*g_log)(int level, const char *fmt, ...);
static void (*g_send)(const char *peer, const struct qnot_hdr *h,
                      const void *data, size_t len);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;   /* a new child */
static TAILQ_HEAD(, child) g_children = TAILQ_HEAD_INITIALIZER(g_children);

/* ------------------------------------------------------------------ */
/* Replies                                                             */
/* ------------------------------------------------------------------ */

/* A reply to a devctl() with data. Returns NULL without memory. */
static unsigned char *devctl_reply(const void *data, size_t len, size_t *rlen)
{
    struct _io_devctl_reply r = { .nbytes = (uint32_t)len };
    unsigned char *p = malloc(sizeof r + len);
    if (p) {
        memcpy(p, &r, sizeof r);
        memcpy(p + sizeof r, data, len);
        *rlen = sizeof r + len;
    }
    return p;
}

static void send_status(const char *peer, const struct qnot_hdr *wait, int status)
{
    struct qnot_hdr h = { .type = QNOT_IO | QNOT_REPLY, .req_id = wait->req_id,
                          .handle = wait->handle };
    struct { struct _io_devctl_reply r; int32_t status; } m = {
        .r.nbytes = sizeof m.status, .status = status };
    g_send(peer, &h, &m, sizeof m.r + sizeof m.status);
}

/* ------------------------------------------------------------------ */
/* Start                                                               */
/* ------------------------------------------------------------------ */

/* The file of a command: as execvp(), but with the PATH, the directory and the
 * user of the new program. */
static int find_program(const char *name, const char *cwd, char *const *env,
                        uid_t uid, gid_t gid, char *out, size_t size)
{
    const char *path = "/proc/boot:/bin:/usr/bin";
    int rc = ENOENT;

    if (!name[0])
        return ENOENT;
    for (; *env; env++)
        if (strncmp(*env, "PATH=", 5) == 0)
            path = *env + 5;
    if (strchr(name, '/'))
        path = "";
    for (;;) {
        size_t len = strcspn(path, ":");
        const char *slash = len ? "/" : "";
        bool absolute = len ? path[0] == '/' : name[0] == '/';
        int n = snprintf(out, size, "%s%s%.*s%s%s", absolute ? "" : cwd,
                         absolute ? "" : "/", (int)len, path, slash, name);
        int err = n < (int)size ? server_check_program(out, uid, gid)
                                : ENAMETOOLONG;
        if (err == 0)
            return 0;
        if (err != ENOENT && err != ENOTDIR)
            rc = err;                   /* found, but */
        if (!path[len])
            return rc;
        path += len + 1;
    }
}

/*
 * The standard input, output and error, which are descriptors of qnot-on on the
 * peer, see QNOT_FD_PATH. The new program opens them: a process never reaches
 * its own /net, and qnotd would not find them there.
 */
static int add_stdio(posix_spawn_file_actions_t *acts,
                     const struct run_request *q, const uint64_t *handles)
{
    int rc = 0;
    for (int i = 0; i < 3 && rc == 0; i++) {
        char path[sizeof "/net//" QNOT_FD_PATH + QNOT_NAME_MAX + 16];
        snprintf(path, sizeof path, "/net/%s/" QNOT_FD_PATH "%llx", q->peer,
                 (unsigned long long)handles[i]);
        rc = posix_spawn_file_actions_addopen(acts, i,
                handles[i] ? path : "/dev/null", O_RDWR | O_NOCTTY, 0);
    }
    return rc;
}

static int spawn_program(const struct run_request *q, const char *path, int dir,
                         const uint64_t *handles, char *const *argv,
                         char *const *env,
                         pid_t *pid)
{
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t acts;
    sigset_t all, none;

    int rc = posix_spawnattr_init(&attr);
    if (rc)
        return rc;
    if ((rc = posix_spawn_file_actions_init(&acts)) != 0) {
        posix_spawnattr_destroy(&attr);
        return rc;
    }
    sigfillset(&all);
    sigemptyset(&none);
    rc = add_stdio(&acts, q, handles);
    if (rc == 0)
        rc = posix_spawnattr_setxflags(&attr, POSIX_SPAWN_SETSID |
            POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK |
            POSIX_SPAWN_SETCWD | POSIX_SPAWN_CHECK_SCRIPT |
            (q->uid ? POSIX_SPAWN_SETCRED : 0));
    if (rc == 0)
        rc = posix_spawnattr_setsigdefault(&attr, &all);
    if (rc == 0)
        rc = posix_spawnattr_setsigmask(&attr, &none);
    if (rc == 0)
        rc = posix_spawnattr_setcwd_np(&attr, dir);
    if (rc == 0 && q->uid)
        rc = posix_spawnattr_setcred(&attr, q->uid, q->gid);
    if (rc == 0)
        rc = posix_spawn(pid, path, &acts, &attr, argv, env);
    posix_spawn_file_actions_destroy(&acts);
    posix_spawnattr_destroy(&attr);
    return rc;
}

/* Sets pointers to count strings from *p on, and a NULL after them. */
static bool take_strings(const char **p, const char *end, char **out, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const char *nul = memchr(*p, '\0', (size_t)(end - *p));
        if (!nul)
            return false;
        out[i] = (char *)*p;
        *p = nul + 1;
    }
    out[count] = NULL;
    return true;
}

static void run_start(const struct run_request *q, const unsigned char *data,
                      size_t len, struct child **slot,
                      struct qnot_run_reply *r)
{
    struct qnot_run run;
    char *cwd[2], path[PATH_MAX];
    int dir = -1;
    struct child *c = NULL;

    r->error = EINVAL;
    r->what = QNOT_RUN_PROGRAM;
    if (len < sizeof run)
        return;
    memcpy(&run, data, sizeof run);
    if (run.argc < 1 || run.argc > MAX_STRINGS || run.envc > MAX_STRINGS)
        return;
    char **argv = calloc((size_t)run.argc + run.envc + 2, sizeof *argv);
    if (!argv || (c = calloc(1, sizeof *c)) == NULL) {
        r->error = ENOMEM;
        goto out;
    }
    char **env = argv + run.argc + 1;
    const char *p = (const char *)data + sizeof run, *end = (const char *)data + len;
    if (!take_strings(&p, end, cwd, 1) || !take_strings(&p, end, argv, run.argc) ||
        !take_strings(&p, end, env, run.envc))
        goto out;

    r->what = QNOT_RUN_DIR;
    if (cwd[0][0] != '/')
        goto out;
    if ((r->error = server_check_dir(cwd[0], q->uid, q->gid)) != 0)
        goto out;
    if ((dir = open(cwd[0], O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
        r->error = errno;
        goto out;
    }
    r->what = QNOT_RUN_PROGRAM;
    r->error = find_program(argv[0], cwd[0], env, q->uid, q->gid, path, sizeof path);
    if (r->error)
        goto out;
    snprintf(c->peer, sizeof c->peer, "%s", q->peer);
    pthread_mutex_lock(&g_lock);
    r->error = *slot ? EBUSY
                     : spawn_program(q, path, dir, run.fds, argv, env,
                                     &c->pid);
    if (r->error == 0) {
        r->pid = (int32_t)c->pid;
        TAILQ_INSERT_TAIL(&g_children, c, link);
        *slot = c;
        c = NULL;
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    if (r->error == 0)
        g_log(1, "%s runs %s, process %d, user %u", q->peer, path, (int)r->pid,
              (unsigned)q->uid);
out:
    if (dir >= 0)
        close(dir);
    free(c);
    free(argv);
}

/* ------------------------------------------------------------------ */
/* Requests                                                            */
/* ------------------------------------------------------------------ */

bool run_message(const struct run_request *q, struct child **slot,
                 int32_t *status, unsigned char **reply, size_t *rlen,
                 bool *later)
{
    struct _io_devctl d;

    if (q->len < sizeof d)
        return false;
    memcpy(&d, q->body, sizeof d);
    if (d.type != _IO_DEVCTL || (d.dcmd != QNOT_DCMD_RUN &&
        d.dcmd != QNOT_DCMD_WAIT && d.dcmd != QNOT_DCMD_SIGNAL))
        return false;

    const unsigned char *data = q->body + sizeof d;
    size_t len = q->len - sizeof d;
    *status = 0;
    *later = false;

    if (d.dcmd == QNOT_DCMD_RUN) {
        struct qnot_run_reply r = { 0 };
        run_start(q, data, len, slot, &r);
        if ((*reply = devctl_reply(&r, sizeof r, rlen)) == NULL)
            *status = -ENOMEM;
        return true;
    }

    int32_t value = 0;
    pthread_mutex_lock(&g_lock);
    struct child *c = *slot;
    if (!c) {
        *status = -ESRCH;
    } else if (d.dcmd == QNOT_DCMD_SIGNAL) {
        if (len < sizeof value)
            *status = -EINVAL;
        else
            memcpy(&value, data, sizeof value);
        if (*status == 0 && !c->done && kill(-c->pid, value) != 0)
            *status = -errno;
        value = 0;
    } else if (c->done) {
        value = c->status;
    } else {
        c->waited = true;
        c->wait = *q->h;
        *later = true;
    }
    pthread_mutex_unlock(&g_lock);
    if (*status == 0 && !*later &&
        (*reply = devctl_reply(&value, sizeof value, rlen)) == NULL)
        *status = -ENOMEM;
    return true;
}

void run_closed(struct child *c)
{
    if (!c)
        return;
    pthread_mutex_lock(&g_lock);
    c->orphan = true;
    c->waited = false;
    bool done = c->done;
    if (!done)
        kill(-c->pid, SIGHUP);          /* the reaper frees it */
    pthread_mutex_unlock(&g_lock);
    if (done)
        free(c);
}

void run_stop(void)
{
    struct child *c;
    pthread_mutex_lock(&g_lock);
    TAILQ_FOREACH(c, &g_children, link)
        kill(-c->pid, SIGHUP);
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* End                                                                 */
/* ------------------------------------------------------------------ */

static void *reaper(void *arg)
{
    (void)arg;
    for (;;) {
        siginfo_t info;
        struct child *c;

        pthread_mutex_lock(&g_lock);
        while (TAILQ_EMPTY(&g_children))
            pthread_cond_wait(&g_cond, &g_lock);
        pthread_mutex_unlock(&g_lock);

        /* The process stays until done is set: a signal must not go to another
         * one that got the same number. */
        if (waitid(P_ALL, 0, &info, WEXITED | WNOWAIT) != 0)
            continue;
        pthread_mutex_lock(&g_lock);
        TAILQ_FOREACH(c, &g_children, link)
            if (c->pid == info.si_pid)
                break;
        int status = 0;
        (void)waitpid(info.si_pid, &status, 0);
        if (!c) {
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        TAILQ_REMOVE(&g_children, c, link);
        c->done = true;
        c->status = status;
        bool send = c->waited, orphan = c->orphan;
        struct qnot_hdr wait = c->wait;
        char peer[sizeof c->peer];
        memcpy(peer, c->peer, sizeof peer);
        c->waited = false;
        pthread_mutex_unlock(&g_lock);
        g_log(2, "process %d of %s ends, status %#x", (int)info.si_pid, peer,
              (unsigned)status);
        if (send)
            send_status(peer, &wait, status);
        if (orphan)
            free(c);
    }
    return NULL;
}

int run_init(void (*log)(int level, const char *fmt, ...),
             void (*send)(const char *peer, const struct qnot_hdr *h,
                          const void *data, size_t len))
{
    pthread_t th;
    g_log = log;
    g_send = send;
    int rc = pthread_create(&th, NULL, reaper, NULL);
    if (rc == 0)
        pthread_detach(th);
    return rc;
}
