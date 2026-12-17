/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Server side of qnotd.
 *
 * Requests of a peer are executed by processes of their own (src/qnot-agent/):
 * one agent for each local user that the configuration gives to users of this
 * peer. The agent runs as this user, so the kernel and the local servers decide
 * what it may do. It starts with the first request. If the peer is lost the agent
 * ends, and the system closes the files.
 *
 * A request occupies a thread of the agent until the local server answers it,
 * which can take long (a read from a serial port, say). One peer occupies at
 * most PEER_WORKERS threads, so that its requests to a server that does not answer
 * leave room for the others. Beyond that requests wait here, up to a limit per
 * peer.
 *
 * A request has the priority of its client, up to a limit. Its thread runs at
 * this priority, and so the local server does. Waiting requests start in the
 * order of their priority, and the last PEER_RESERVED threads of a peer are for
 * requests that are more urgent than one which is running.
 *
 * Agents ask for requests, see agent_msg.h. So nothing here waits for an
 * agent: a request is given to a thread that is blocked, and a reply is sent by
 * link.c, which reads the data from the blocked thread.
 *
 * Requests arrive on threads of the transport, which must not block.
 *
 * Handles belong to the agent that opened them. An agent cannot send anything
 * for a request or a handle that it does not have.
 */
#include "server.h"
#include "agent_msg.h"
#include "config.h"
#include "link.h"
#include "policy.h"
#include "proto.h"
#include "rights.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/queue.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_WORKERS   256           /* requests that run, of all peers */
#define PEER_WORKERS  64
#define PEER_RESERVED 8
#define AGENT_CLOSERS 16            /* for CLOSE, of one agent */
#define MAX_IDLE      4             /* idle threads of an agent beyond this end */
#define RECEIVERS     4             /* one can be busy with a long request */
#define STOP_MS       1000          /* for the agents to end at exit */
#define IDLE_MS       30000         /* an agent without work ends */
#define LOOK_MS       5000          /* between looks for such agents */

_Static_assert(AGENT_THREADS >= PEER_WORKERS + AGENT_CLOSERS + MAX_IDLE + 1,
               "an agent needs a thread for each request and one to wait");

/* What one peer can have waiting. Beyond it a request fails with EAGAIN. */
#define MAX_PEERS     64
#define PEER_JOBS     256
#define PEER_BYTES    (16u << 20)

/* Those that end count too: they may wait for a local server. */
#define MAX_AGENTS    128
#define PEER_AGENTS   8             /* without those that end */

/* What a peer has waiting and running, without CLOSE. Not used if all counters
 * are 0. */
struct load {
    char     peer[QNOT_NAME_MAX + 1];
    unsigned running;
    unsigned jobs;                  /* waiting, or their reply comes later */
    size_t   bytes;                 /* of these */
};

struct job {
    TAILQ_ENTRY(job) link;          /* g_queue, g_running or g_later */
    struct agent   *a;
    struct load    *load;           /* NULL: a CLOSE */
    struct slot    *slot;           /* while running */
    struct qnot_hdr h;
    uint32_t        number;         /* for the agent; not 0 */
    size_t          len;            /* of the whole message */
    unsigned char  *buf;            /* NULL when the agent has all of it */
    bool            fetching;       /* buf is in use without g_lock */
    bool            answering;      /* link.c uses error */
    bool            orphan;         /* free it after these two */
    struct out      error;          /* an answer that needs no memory */
    bool            opens;          /* h.handle is for the file it opens */
    bool            opened;
    bool            replied;        /* the reply is on its way */
    bool            cancelled;
    bool            told;           /* the agent knows that */
};

TAILQ_HEAD(joblist, job);

/* A thread of an agent. */
struct slot {
    struct out    m;                /* must be first; its reply */
    struct agent *a;
    rcvid_t       rcvid;            /* it is blocked; 0: it is busy */
    struct job   *j;                /* NULL: it waits for one */
    bool          last;             /* after m it is done with the job */
};

/* A client that waits for the process id of an agent. */
struct asker {
    struct asker *next;
    rcvid_t       rcvid;
};

struct agent {
    bool          used;
    bool          started;          /* pid is valid, or the start failed */
    bool          ready;
    bool          dead;             /* gets no requests any more */
    bool          gone;             /* the process has ended */
    char          peer[QNOT_NAME_MAX + 1];
    uint32_t      session;
    const struct node_config *config;   /* NULL: for descriptors of qnot-on */
    struct identity id;
    pid_t         pid;
    int           scoid;            /* its connection, or 0 */
    rcvid_t       orders;           /* its thread that waits for orders */
    struct asker *askers;
    struct slot  *slots;
    unsigned      idle;             /* slots without a job */
    unsigned      jobs;             /* waiting, running, later */
    unsigned      closing;          /* CLOSE, running */
    unsigned      files;
    unsigned      posts;            /* slots whose m is in link.c */
    uint32_t      number;           /* of the last job */
    uint64_t      since;            /* ms; it had no work */
};

/*
 * An open file of a peer. The number the peer uses (id) combines the slot
 * with a counter, so that a number from before a CLOSE, a lost peer or a
 * restart of qnotd does not match what was opened later.
 */
struct handle {
    struct agent *a;                /* NULL: not used */
    uint32_t      id;
    struct job   *close;            /* for the CLOSE; NULL: it is asked for */
};

/* For the descriptors of qnot-on. */
static struct identity g_nobody = { .uid = QNOTD_NOBODY, .gid = QNOTD_NOBODY };

/* A descriptor of a qnot-on that a program on a peer may open once. */
struct grant {
    struct grant *next;
    const void   *owner;
    uint64_t      key;
    uint64_t      handle;               /* of dupfd_register() */
    char          peer[QNOT_NAME_MAX + 1];
};

static struct grant *g_grants;
static int           g_random = -1;     /* /dev/random */

static void (*g_log)(int level, const char *fmt, ...);
static struct server_options g_opt;

static struct agent    g_agents[MAX_AGENTS];
static struct handle   g_handles[AGENT_HANDLES];
static uint32_t        g_hcount;        /* upper part of the next handle id */
static struct load     g_load[MAX_PEERS];

/* Waiting requests, by priority; those that an agent executes; and those whose
 * reply comes later, without a thread. */
static struct joblist  g_queue = TAILQ_HEAD_INITIALIZER(g_queue);
static struct joblist  g_running = TAILQ_HEAD_INITIALIZER(g_running);
static struct joblist  g_later = TAILQ_HEAD_INITIALIZER(g_later);
static unsigned        g_busy;          /* in g_running, without CLOSE */
static bool            g_stopping;
static unsigned        g_processes;     /* that have not ended */
static int             g_chid = -1;

/* Protects everything above. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_scond;         /* an agent is to be started */
static pthread_cond_t  g_pcond;         /* a process was started or has ended */

/* Held from before a process starts until its pid is known. Before g_lock. */
static pthread_mutex_t g_spawn_lock = PTHREAD_MUTEX_INITIALIZER;

/* From here on the caller of every function holds g_lock, except where a comment
 * tells otherwise. */

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void wait_ms(pthread_cond_t *cond, unsigned ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    ts.tv_sec += (time_t)(ms / 1000) + ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    (void)pthread_cond_timedwait(cond, &g_lock, &ts);
}

/* Answer a request with an error. Returns false if that is not possible; the
 * client would wait forever, so the session must end. Needs no lock. */
static bool answer(const char *peer, const struct qnot_hdr *req, int err)
{
    struct qnot_hdr h = {
        .type = (uint16_t)(req->type | QNOT_REPLY),
        .prio = req->prio,
        .req_id = req->req_id,
        .status = -err,
    };
    return link_post_copy(peer, &h, NULL, 0) != ENOMEM;
}

/* The error for a request that is refused for now. EAGAIN would tell the client
 * of an _IO_NOTIFY that its event is armed. */
static int refusal(const struct qnot_hdr *h, const void *buf, size_t len)
{
    uint16_t type = 0;
    if (h->type == QNOT_IO && len >= sizeof *h + sizeof type)
        memcpy(&type, (const char *)buf + sizeof *h, sizeof type);
    return type == _IO_NOTIFY || type == _IO_NOTIFY64 ? ENOMEM : EAGAIN;
}

/* The error for a request whose agent has ended. Calls on open files then fail
 * as after the restart of a server. */
static int lost_error(const struct qnot_hdr *h)
{
    return h->type == QNOT_IO ? EBADF : EIO;
}

/* ------------------------------------------------------------------ */
/* Jobs                                                                */
/* ------------------------------------------------------------------ */

static void job_free(struct job *j)
{
    if (j->fetching || j->answering) {
        j->orphan = true;
        return;
    }
    free(j->buf);
    free(j);
}

static void job_answered(struct out *m, int err)
{
    struct job *j = (struct job *)((char *)m - offsetof(struct job, error));

    (void)err;
    pthread_mutex_lock(&g_lock);
    j->answering = false;
    if (j->orphan)
        job_free(j);
    pthread_mutex_unlock(&g_lock);
}

/* Answer a job with an error. Unlike answer() it cannot fail: without an answer
 * the client would wait forever. The job ends after that. */
static void job_answer(struct job *j, int err)
{
    j->replied = true;
    j->error = (struct out){
        .h = { .type = (uint16_t)(j->h.type | QNOT_REPLY), .prio = j->h.prio,
               .req_id = j->h.req_id, .status = -err },
        .done = job_answered,
    };
    j->answering = true;
    if (link_post(j->a->peer, j->a->session, &j->error) != 0)
        j->answering = false;           /* the peer is lost */
}

/* The counters of a peer, or NULL if the table is full. */
static struct load *load_of(const char *peer)
{
    struct load *unused = NULL;
    for (int i = 0; i < MAX_PEERS; i++) {
        struct load *l = &g_load[i];
        if (l->jobs == 0 && l->running == 0)
            unused = unused ? unused : l;
        else if (strcmp(l->peer, peer) == 0)
            return l;
    }
    if (unused) {
        *unused = (struct load){ 0 };
        snprintf(unused->peer, sizeof unused->peer, "%s", peer);
    }
    return unused;
}

static void agent_work(struct agent *a, int jobs, int files)
{
    a->jobs += (unsigned)jobs;
    a->files += (unsigned)files;
    if (a->jobs == 0 && a->files == 0)
        a->since = now_ms();
}

static void handle_free(struct handle *h)
{
    if (h->close)
        job_free(h->close);
    agent_work(h->a, 0, -1);
    *h = (struct handle){ 0 };
}

/* The handle with this id, if it belongs to this peer and is not being
 * closed. */
static struct handle *handle_of(const char *peer, uint32_t id)
{
    struct handle *h = &g_handles[id % AGENT_HANDLES];
    return h->a && h->id == id && h->close && strcmp(h->a->peer, peer) == 0
               ? h : NULL;
}

/* For a file that is to be opened. Returns 0 or an errno value. */
static int handle_new(struct agent *a, uint32_t *id)
{
    for (uint32_t i = 0; i < AGENT_HANDLES; i++) {
        struct handle *h = &g_handles[i];
        if (h->a)
            continue;
        /* Now, so that a lack of memory never keeps a file open. */
        if ((h->close = calloc(1, sizeof *h->close)) == NULL)
            return ENOMEM;
        if (++g_hcount >= UINT32_MAX / AGENT_HANDLES)
            g_hcount = 1;                       /* id 0 is never used */
        h->a = a;
        h->id = *id = g_hcount * AGENT_HANDLES + i;
        h->close->a = a;
        h->close->h = (struct qnot_hdr){ .type = QNOT_CLOSE, .handle = h->id };
        h->close->len = sizeof(struct qnot_hdr);
        agent_work(a, 0, 1);
        return 0;
    }
    return EMFILE;
}

/* Take a waiting job off the queue. */
static void job_dequeue(struct job *j)
{
    TAILQ_REMOVE(&g_queue, j, link);
    if (j->load) {
        j->load->jobs--;
        j->load->bytes -= j->len;
    }
}

/* A job that is on no list any more. */
static void job_end(struct job *j)
{
    struct handle *h = &g_handles[j->h.handle % AGENT_HANDLES];
    bool mine = h->a == j->a && h->id == j->h.handle;

    if (mine && (j->h.type == QNOT_CLOSE || (j->opens && !j->opened)))
        handle_free(h);
    agent_work(j->a, -1, 0);
    job_free(j);
}

static void job_running_end(struct job *j)
{
    TAILQ_REMOVE(&g_running, j, link);
    if (j->h.type == QNOT_CLOSE) {
        j->a->closing--;
    } else {
        j->load->running--;
        g_busy--;
    }
    j->slot->j = NULL;
    j->slot = NULL;
}

/* Whether this job may run now, next to the others of its peer. */
static bool may_run(const struct job *j)
{
    const struct load *l = j->load;
    const struct job *r;

    if (j->h.type == QNOT_CLOSE)
        return j->a->closing < AGENT_CLOSERS;
    if (g_busy >= MAX_WORKERS)
        return false;
    if (l->running < PEER_WORKERS - PEER_RESERVED)
        return true;
    if (l->running < PEER_WORKERS)
        TAILQ_FOREACH(r, &g_running, link)
            if (r->h.type != QNOT_CLOSE && r->h.prio < j->h.prio &&
                r->load == l)
                return true;
    return false;
}

/* Give a waiting job to an idle thread of its agent. */
static void job_start(struct job *j)
{
    struct agent *a = j->a;
    struct slot *s = a->slots;

    while (!s->rcvid || s->j)
        s++;
    job_dequeue(j);
    TAILQ_INSERT_TAIL(&g_running, j, link);
    if (j->h.type == QNOT_CLOSE) {
        a->closing++;
    } else {
        j->load->running++;
        g_busy++;
    }
    if (++a->number == 0)
        a->number = 1;
    j->number = a->number;
    j->slot = s;
    s->j = j;
    a->idle--;

    size_t len = j->len - sizeof j->h;
    size_t now = len < AGENT_INLINE ? len : AGENT_INLINE;
    struct agent_job d = { .number = j->number, .len = (uint32_t)len, .h = j->h };
    iov_t iov[2];
    SETIOV(&iov[0], &d, sizeof d);
    SETIOV(&iov[1], j->buf ? j->buf + sizeof j->h : NULL, now);
    rcvid_t rcvid = s->rcvid;
    s->rcvid = 0;
    /* If this fails the agent is gone, and its end answers the job. */
    (void)MsgReplyv(rcvid, 0, iov, now ? 2 : 1);
    if (now == len) {
        free(j->buf);
        j->buf = NULL;
    }
}

/* Start all waiting jobs that can start. */
static void schedule(void)
{
    struct job *j, *next;

    for (j = TAILQ_FIRST(&g_queue); j; j = next) {
        next = TAILQ_NEXT(j, link);
        if (j->a->idle > 0 && may_run(j))
            job_start(j);
    }
}

/* Behind all waiting jobs of the same priority. */
static void job_queue(struct job *j)
{
    struct job *o;

    TAILQ_FOREACH_REVERSE(o, &g_queue, joblist, link)
        if (o->h.prio >= j->h.prio)
            break;
    if (o)
        TAILQ_INSERT_AFTER(&g_queue, o, j, link);
    else
        TAILQ_INSERT_HEAD(&g_queue, j, link);
    if (j->load) {
        j->load->jobs++;
        j->load->bytes += j->len;
    }
    agent_work(j->a, 1, 0);
}

/* ------------------------------------------------------------------ */
/* Agents                                                              */
/* ------------------------------------------------------------------ */

static struct agent *agent_by_pid(pid_t pid)
{
    for (int i = 0; i < MAX_AGENTS; i++)
        if (g_agents[i].used && g_agents[i].started && g_agents[i].pid == pid)
            return &g_agents[i];
    return NULL;
}

static void agent_end(struct agent *a, int err);

static bool agent_has_work(const struct agent *a)
{
    return !a->ready || a->jobs > 0 || a->files > 0 || a->askers;
}

/* The agent of a peer for a local user, or for descriptors of qnot-on if config
 * is NULL; a new one if there is none. Returns 0 or an errno value. */
static int agent_for(const char *peer, const struct node_config *config,
                     const struct identity *id, struct agent **out)
{
    struct agent *unused = NULL, *idle = NULL;
    unsigned live = 0, ending = 0;

    for (int i = 0; i < MAX_AGENTS; i++) {
        struct agent *a = &g_agents[i];
        if (!a->used) {
            unused = unused ? unused : a;
        } else if (strcmp(a->peer, peer) != 0) {
            continue;
        } else if (a->dead) {
            ending++;
        } else if (a->config == config && identity_equal(&a->id, id)) {
            *out = a;
            return 0;
        } else if (a->config) {
            live++;
            if (!agent_has_work(a) && (!idle || a->since < idle->since))
                idle = a;
        }
    }
    if (!id->typed && policy_wants_types())
        return EACCES;                  /* only g_nobody, see server_start() */
    if (!unused || ending >= PEER_AGENTS ||
        (config && live >= PEER_AGENTS && !idle))
        return EAGAIN;
    if (config && live >= PEER_AGENTS)
        agent_end(idle, 0);
    struct slot *slots = calloc(AGENT_THREADS, sizeof *slots);
    if (!slots)
        return ENOMEM;
    *unused = (struct agent){ .used = true, .slots = slots, .since = now_ms(),
                              .session = link_session(peer), .config = config,
                              .id = *id };
    for (unsigned i = 0; i < AGENT_THREADS; i++)
        slots[i].a = unused;
    snprintf(unused->peer, sizeof unused->peer, "%s", peer);
    pthread_cond_signal(&g_scond);
    *out = unused;
    return 0;
}

/* Once nothing refers to it any more. */
static void agent_free(struct agent *a)
{
    if (!a->dead || !a->gone || a->posts > 0)
        return;
    free(a->slots);
    *a = (struct agent){ 0 };
}

static void answer_pid(rcvid_t client, pid_t pid)
{
    struct { struct _io_devctl_reply r; int32_t pid; } m = {
        .r.nbytes = sizeof m.pid, .pid = (int32_t)pid };
    (void)MsgReply(client, 0, &m, sizeof m.r + sizeof m.pid);
}

static void askers_answer(struct agent *a, int err)
{
    struct asker *k;

    while ((k = a->askers) != NULL) {
        a->askers = k->next;
        if (err)
            (void)MsgError(k->rcvid, err);
        else
            answer_pid(k->rcvid, a->pid);
        free(k);
    }
}

/* Tell the agent what it has to do, if its thread waits for that. */
static void agent_order(struct agent *a)
{
    struct agent_order o = { 0 };
    struct job *j;

    if (!a->orders)
        return;
    if (a->dead) {
        o.what = AGENT_QUIT;
    } else {
        TAILQ_FOREACH(j, &g_running, link)
            if (j->a == a && j->cancelled && !j->told)
                break;
        if (!j)
            return;
        j->told = true;
        o = (struct agent_order){ .what = AGENT_CANCEL, .number = j->number,
                                  .worker = (uint32_t)(j->slot - a->slots) };
    }
    rcvid_t rcvid = a->orders;
    a->orders = 0;
    (void)MsgReply(rcvid, 0, &o, sizeof o);
}

/* The agent gets nothing more to do, and ends. Its requests are dropped, as the
 * peer is lost or there are none; or answered, if the agent failed. err is then
 * the reason why it has not started, or EIO; else 0. */
static void agent_end(struct agent *a, int err)
{
    struct joblist *const lists[] = { &g_queue, &g_running, &g_later };
    struct job *j, *next;

    if (a->dead)
        return;
    a->dead = true;
    for (int i = 0; i < 3; i++) {
        for (j = TAILQ_FIRST(lists[i]); j; j = next) {
            next = TAILQ_NEXT(j, link);
            if (j->a != a)
                continue;
            if (err && !j->replied && j->h.type != QNOT_CLOSE)
                job_answer(j, a->ready ? lost_error(&j->h) : err);
            if (lists[i] == &g_queue) {
                job_dequeue(j);
            } else if (lists[i] == &g_running) {
                job_running_end(j);
            } else {
                TAILQ_REMOVE(&g_later, j, link);
                j->load->jobs--;
            }
            job_end(j);
        }
    }
    for (unsigned i = 0; i < AGENT_HANDLES; i++)
        if (g_handles[i].a == a)
            handle_free(&g_handles[i]);
    askers_answer(a, err ? err : EIO);
    agent_order(a);
    agent_free(a);
    schedule();                         /* others were possibly waiting */
}

/* Without g_lock, by one thread only. */
static int agent_spawn(const char *peer, const struct node_config *config,
                       const struct identity *id, pid_t *pid)
{
    char chid[16], own[16], verbose[16];
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t acts;
    sigset_t all, none;
    struct sched_param param;
    int policy;
    unsigned n = 0, nrules = config ? config->nrules : 0;

    char **argv = calloc(nrules + 7, sizeof *argv);
    if (!argv)
        return ENOMEM;
    argv[n++] = "qnot-agent";
    argv[n++] = own;
    argv[n++] = chid;
    argv[n++] = verbose;
    argv[n++] = (char *)peer;
    argv[n++] = !config ? AGENT_FOR_FDS : config->run ? AGENT_FOR_RUN
                                                      : AGENT_FOR_FILES;
    for (unsigned i = 0; i < nrules; i++)
        argv[n++] = config->rules[i];

    /* posix_spawn() sets uid and gid, but the other groups are those of this
     * process. Without groups in the configuration it may not even clear them.
     * If it has any, then the agent does not start. */
    static unsigned ngroups;
    static bool known;
    if (!known) {
        ngroups = getgroups(0, NULL) != 0;
        known = true;
    }
    if (id->ngroups || ngroups) {
        if (setgroups((int)id->ngroups, id->groups) != 0) {
            int err = errno;
            free(argv);
            return err;
        }
        ngroups = id->ngroups;
    }
    snprintf(own, sizeof own, "%d", (int)getpid());
    snprintf(chid, sizeof chid, "%d", g_chid);
    snprintf(verbose, sizeof verbose, "%d", g_opt.verbose);
    int rc = posix_spawnattr_init(&attr);
    if (rc) {
        free(argv);
        return rc;
    }
    if ((rc = posix_spawn_file_actions_init(&acts)) != 0) {
        posix_spawnattr_destroy(&attr);
        free(argv);
        return rc;
    }
    /* This thread can have a priority that only root may use. */
    pthread_getschedparam(pthread_self(), &policy, &param);
    param.sched_priority = param.sched_curpriority < USER_PRIO
                               ? param.sched_curpriority : USER_PRIO;
    sigfillset(&all);
    sigemptyset(&none);
    rc = posix_spawn_file_actions_addopen(&acts, 0, "/dev/null", O_RDWR, 0);
    if (rc == 0)
        rc = posix_spawn_file_actions_adddup2(&acts, 0, 1);
    /* A session of its own: no terminal sends it signals. */
    if (rc == 0)
        rc = posix_spawnattr_setxflags(&attr, POSIX_SPAWN_SETSID |
            POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK |
            POSIX_SPAWN_SETCRED | POSIX_SPAWN_SETSCHEDPARAM |
            (id->typed ? POSIX_SPAWN_SETTYPEID : 0));
    if (rc == 0 && id->typed)
        rc = posix_spawnattr_settypeid(&attr, id->type);
    if (rc == 0)
        rc = posix_spawnattr_setcred(&attr, id->uid, id->gid);
    if (rc == 0)
        rc = posix_spawnattr_setschedparam(&attr, &param);
    if (rc == 0)
        rc = posix_spawnattr_setsigdefault(&attr, &all);
    if (rc == 0)
        rc = posix_spawnattr_setsigmask(&attr, &none);
    if (rc == 0)
        rc = posix_spawn(pid, g_opt.agent, &acts, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&acts);
    posix_spawnattr_destroy(&attr);
    free(argv);
    return rc;
}

static struct agent *agent_to_start(void)
{
    for (int i = 0; i < MAX_AGENTS; i++)
        if (g_agents[i].used && !g_agents[i].started)
            return &g_agents[i];
    return NULL;
}

/* Starts agents, and ends those without work. */
static void *starter(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        struct agent *a = agent_to_start();
        if (!a) {
            uint64_t now = now_ms();
            for (int i = 0; i < MAX_AGENTS; i++) {
                a = &g_agents[i];
                if (a->used && !a->dead && !agent_has_work(a) &&
                    now - a->since >= IDLE_MS)
                    agent_end(a, 0);
            }
            wait_ms(&g_scond, LOOK_MS);
            continue;
        }
        char peer[sizeof a->peer];
        memcpy(peer, a->peer, sizeof peer);
        const struct node_config *config = a->config;
        struct identity id = a->id;
        bool needed = !a->dead;
        pthread_mutex_unlock(&g_lock);

        pid_t pid = 0;
        pthread_mutex_lock(&g_spawn_lock);
        int rc = needed ? agent_spawn(peer, config, &id, &pid) : ECANCELED;
        if (rc && needed)
            g_log(0, "cannot start %s: %s", g_opt.agent, strerror(rc));

        pthread_mutex_lock(&g_lock);
        a->started = true;
        a->pid = pid;
        if (rc) {
            a->gone = true;
            agent_end(a, rc);
            agent_free(a);
        } else {
            g_processes++;
            pthread_cond_broadcast(&g_pcond);
        }
        pthread_mutex_unlock(&g_spawn_lock);
    }
    return NULL;
}

/* Waits for the end of agents. */
static void *reaper(void *arg)
{
    (void)arg;
    for (;;) {
        siginfo_t info;

        pthread_mutex_lock(&g_lock);
        while (g_processes == 0)
            pthread_cond_wait(&g_pcond, &g_lock);
        pthread_mutex_unlock(&g_lock);
        if (waitid(P_ALL, 0, &info, WEXITED) != 0)
            continue;

        pthread_mutex_lock(&g_spawn_lock);
        pthread_mutex_lock(&g_lock);
        struct agent *a = agent_by_pid(info.si_pid);
        if (a) {
            if (!a->dead)
                g_log(0, "agent %d for %s, user %d, has ended, status %d",
                      (int)a->pid, a->peer, (int)a->id.uid, info.si_status);
            a->gone = true;
            a->pid = 0;
            /* Before it is ready it exits with an errno value. */
            agent_end(a, info.si_code == CLD_EXITED && info.si_status
                             ? info.si_status : EIO);
            agent_free(a);
            g_processes--;
            pthread_cond_broadcast(&g_pcond);
        }
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_unlock(&g_spawn_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Messages of agents                                                  */
/* ------------------------------------------------------------------ */

/* The thread is blocked and waits for a job. If it had one before, its place is
 * free now, perhaps for a job of another agent. */
static void slot_idle(struct slot *s)
{
    s->a->idle++;
    schedule();
    if (!s->j && s->a->idle > MAX_IDLE) {
        struct agent_job none = { 0 };
        rcvid_t rcvid = s->rcvid;
        s->rcvid = 0;
        s->a->idle--;
        (void)MsgReply(rcvid, 0, &none, sizeof none);
    }
}

static void slot_sent(struct out *m, int err);

/* link.c does not use s->m any more. */
static void slot_sent_locked(struct slot *s, int err)
{
    struct agent *a = s->a;

    /* The agent died while its data were read: the same without data. */
    if (err && err != ENOTCONN) {
        struct qnot_hdr h = s->m.h;
        h.type &= (uint16_t)~QNOT_REPLY;
        h.status = -lost_error(&h);
        h.type |= QNOT_REPLY;
        s->m = (struct out){ .h = h, .done = slot_sent };
        if (link_post(a->peer, a->session, &s->m) == 0)
            return;
    }
    a->posts--;
    if (a->dead) {
        agent_free(a);
    } else if (s->last) {
        struct job *j = s->j;
        job_running_end(j);
        job_end(j);
        slot_idle(s);
    } else {
        rcvid_t rcvid = s->rcvid;
        s->rcvid = 0;
        (void)MsgReply(rcvid, 0, NULL, 0);
    }
}

/* Called by link.c, without g_lock. */
static void slot_sent(struct out *m, int err)
{
    pthread_mutex_lock(&g_lock);
    slot_sent_locked((struct slot *)m, err);
    pthread_mutex_unlock(&g_lock);
}

/* Send the reply for the job of a blocked thread. */
static void slot_send(struct slot *s, const struct agent_msg *m, bool last)
{
    struct job *j = s->j;

    j->replied = true;
    j->opened = j->opens && m->h.handle == j->h.handle;
    s->last = last;
    s->m = (struct out){
        .h = { .type = (uint16_t)(j->h.type | QNOT_REPLY), .prio = j->h.prio,
               .req_id = j->h.req_id,
               .handle = j->opens && !j->opened ? 0 : m->h.handle,
               .status = m->h.status },
        .rcvid = s->rcvid, .offset = sizeof *m, .rest = m->len,
        .done = slot_sent,
    };
    s->a->posts++;
    if (link_post(s->a->peer, s->a->session, &s->m) != 0)
        slot_sent_locked(s, ENOTCONN);
}

static void on_next(struct slot *s, const struct agent_msg *m)
{
    struct job *j = s->j;

    if (!j) {
        slot_idle(s);
        return;
    }
    if (!j->replied && (m->flags & AGENT_REPLY)) {
        slot_send(s, m, true);
        return;
    }
    job_running_end(j);
    if (!j->replied && (m->flags & AGENT_LATER) && !j->cancelled &&
        j->h.type == QNOT_IO) {
        TAILQ_INSERT_TAIL(&g_later, j, link);
        j->load->jobs++;
    } else {
        if (!j->replied && j->h.type != QNOT_CLOSE)
            job_answer(j, m->flags & AGENT_LATER ? EINTR : EIO);
        job_end(j);
    }
    slot_idle(s);
}

/* Returns 0 or an errno value. */
static int on_post(struct agent *a, const struct agent_msg *m, const void *data)
{
    struct job *j;

    if (m->h.type == QNOT_EVENT) {
        struct handle *h = handle_of(a->peer, m->h.handle);
        if (!h || h->a != a)
            return 0;
        return link_post_copy(a->peer, &m->h, NULL, 0) == ENOMEM ? ENOMEM : 0;
    }
    if (m->h.type != (QNOT_IO | QNOT_REPLY))
        return EINVAL;
    TAILQ_FOREACH(j, &g_later, link)
        if (j->a == a && j->h.req_id == m->h.req_id)
            break;
    bool later = j != NULL;
    if (!j)                             /* sooner than the NEXT of its thread */
        TAILQ_FOREACH(j, &g_running, link)
            if (j->a == a && j->h.req_id == m->h.req_id && !j->replied &&
                j->h.type == QNOT_IO)
                break;
    if (!j)
        return 0;                       /* interrupted */
    if (link_post_copy(a->peer, &m->h, data, m->len) == ENOMEM)
        return ENOMEM;
    j->replied = true;
    if (later) {
        TAILQ_REMOVE(&g_later, j, link);
        j->load->jobs--;
        job_end(j);
    }
    return 0;
}

/* The rest of a long request. g_lock is released meanwhile: it can be 1 MiB. */
static void on_fetch(struct job *j, rcvid_t rcvid)
{
    size_t at = sizeof j->h + AGENT_INLINE;

    if (!j->buf || j->len <= at) {
        (void)MsgError(rcvid, EINVAL);
        return;
    }
    j->fetching = true;
    pthread_mutex_unlock(&g_lock);
    (void)MsgReply(rcvid, 0, j->buf + at, j->len - at);
    pthread_mutex_lock(&g_lock);
    j->fetching = false;
    if (j->orphan) {
        job_free(j);
    } else {
        free(j->buf);
        j->buf = NULL;
    }
}

static void on_agent_message(struct agent *a, const struct agent_msg *m,
                             const void *data, size_t len, rcvid_t rcvid,
                             const struct _msg_info *info)
{
    struct slot *s = m->worker < AGENT_THREADS ? &a->slots[m->worker] : NULL;

    if (m->type == AGENT_ORDERS) {
        a->orders = rcvid;
        if (!a->ready && !a->dead) {
            a->ready = true;
            askers_answer(a, 0);
        }
        agent_order(a);
        return;
    }
    if (a->dead) {
        (void)MsgError(rcvid, ESHUTDOWN);
        return;
    }
    if (m->type == AGENT_POST && m->len <= len) {
        int rc = on_post(a, m, data);
        (void)(rc ? MsgError(rcvid, rc) : MsgReply(rcvid, 0, NULL, 0));
        return;
    }
    /* The rest is about the job of this thread. */
    if (!s || s->rcvid || (s->j ? s->j->number : 0) != m->number ||
        m->len > (size_t)info->srcmsglen - sizeof *m ||
        m->len > QNOT_MSG_MAX - sizeof(struct qnot_hdr)) {
        (void)MsgError(rcvid, EINVAL);
        return;
    }
    if (m->type == AGENT_NEXT) {
        s->rcvid = rcvid;
        on_next(s, m);
    } else if (m->type == AGENT_FETCH && s->j) {
        on_fetch(s->j, rcvid);
    } else if (m->type == AGENT_SEND && s->j && !s->j->replied) {
        s->rcvid = rcvid;
        slot_send(s, m, false);
    } else {
        (void)MsgError(rcvid, EINVAL);
    }
}

/* Receives the messages of all agents, one of RECEIVERS threads. */
static void *receiver(void *arg)
{
    struct { struct agent_msg m; unsigned char data[AGENT_POST_MAX]; } b;

    (void)arg;
    for (;;) {
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(g_chid, &b, sizeof b, &info);

        if (rcvid == -1)
            continue;
        if (rcvid == 0) {
            struct _pulse p;
            memcpy(&p, &b, sizeof p);
            if (p.code != _PULSE_CODE_DISCONNECT)
                continue;
            pthread_mutex_lock(&g_lock);
            struct agent *a = NULL;
            for (int i = 0; i < MAX_AGENTS && !a; i++)
                if (g_agents[i].used && g_agents[i].scoid == p.scoid)
                    a = &g_agents[i];
            if (a) {
                a->scoid = 0;
                a->orders = 0;
                if (a->ready)           /* faster than reaper() */
                    agent_end(a, EIO);
            }
            pthread_mutex_unlock(&g_lock);
            ConnectDetach(p.scoid);
            continue;
        }
        pthread_mutex_lock(&g_lock);
        struct agent *a = agent_by_pid(info.pid);
        if (!a) {                       /* possibly just started */
            pthread_mutex_unlock(&g_lock);
            pthread_mutex_lock(&g_spawn_lock);
            pthread_mutex_lock(&g_lock);
            a = agent_by_pid(info.pid);
            pthread_mutex_unlock(&g_spawn_lock);
        }
        if (a && !a->dead)
            a->scoid = info.scoid;
        if (a && (size_t)info.msglen >= sizeof b.m)
            on_agent_message(a, &b.m, b.data, (size_t)info.msglen - sizeof b.m,
                             rcvid, &info);
        else
            (void)MsgError(rcvid, EPERM);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Requests of peers. These functions are called without g_lock.       */
/* ------------------------------------------------------------------ */

static bool cancel(const char *peer, const struct qnot_hdr *h)
{
    struct qnot_hdr req = { .type = QNOT_IO, .prio = h->prio,
                            .req_id = h->req_id };
    struct joblist *const lists[] = { &g_queue, &g_later, &g_running };
    struct job *j = NULL;
    bool ok = true;
    int i;

    pthread_mutex_lock(&g_lock);
    for (i = 0; i < 3 && !j; i++)
        TAILQ_FOREACH(j, lists[i], link)
            if (j->h.req_id == h->req_id && j->h.type != QNOT_CLOSE &&
                strcmp(j->a->peer, peer) == 0)
                break;
    if (j && i == 3) {                  /* running: its agent answers */
        if (!j->replied) {
            j->cancelled = true;
            agent_order(j->a);
        }
    } else {
        if (j) {
            req = j->h;
            if (i == 1) {
                job_dequeue(j);
            } else {
                TAILQ_REMOVE(&g_later, j, link);
                j->load->jobs--;
            }
            job_end(j);
        }
        ok = answer(peer, &req, EINTR);
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

/* The label h replaces the one in buf. */
static struct job *job_new(const struct qnot_hdr *h, void *buf, size_t len,
                           bool *keep)
{
    struct job *j = calloc(1, sizeof *j);
    if (!j || (j->buf = keep ? buf : malloc(len)) == NULL) {
        free(j);
        return NULL;
    }
    if (keep)
        *keep = true;
    else
        memcpy(j->buf, buf, len);
    j->h = *h;
    j->len = len;
    return j;
}

/* Finds the descriptor of a qnot-on that this path names, and puts the number for
 * the agent in its place. Returns NULL if this peer may not open it. */
static struct grant **grant_use(const char *peer, char *digits, size_t len)
{
    char text[17], *end;

    if (len < sizeof text || digits[16] != '\0')
        return NULL;
    memcpy(text, digits, sizeof text);
    uint64_t key = strtoull(text, &end, 16);
    if (*end)
        return NULL;
    for (struct grant **g = &g_grants; *g; g = &(*g)->next) {
        if ((*g)->key == key && strcmp((*g)->peer, peer) == 0) {
            snprintf(text, sizeof text, "%016llx",
                     (unsigned long long)(*g)->handle);
            memcpy(digits, text, sizeof text);
            return g;
        }
    }
    return NULL;
}

static int fd_admit(const char *peer, struct job *j, size_t at, bool once)
{
    struct grant **g = grant_use(peer, (char *)j->buf + at, j->len - at);

    if (!g) {
        g_log(2, "%s has no right to this descriptor", peer);
        return ENOENT;
    }
    int rc = agent_for(peer, NULL, &g_nobody, &j->a);
    if (rc == 0 && !once) {
        struct grant *used = *g;
        *g = used->next;
        free(used);
    }
    return rc;
}

/* The agent for a CONNECT. Returns 0 or an errno value. */
static int connect_admit(const char *peer, struct job *j)
{
    static const char fd_path[] = QNOT_FD_PATH;
    const size_t path = sizeof j->h + sizeof(struct qnot_connect);
    const struct node_config *config;
    struct identity id;
    struct qnot_connect c;

    j->h.handle = 0;
    if (j->len <= sizeof j->h + sizeof c)
        return EINVAL;
    memcpy(&c, j->buf + sizeof j->h, sizeof c);
    j->opens = c.op == QNOT_C_OPEN && !(c.flags & QNOT_CF_ONCE);
    if (c.op == QNOT_C_OPEN &&
        j->len >= path + sizeof fd_path - 1 &&
        memcmp(j->buf + path, fd_path, sizeof fd_path - 1) == 0)
        return fd_admit(peer, j, path + sizeof fd_path - 1,
                        c.flags & QNOT_CF_ONCE);
    c.type[sizeof c.type - 1] = '\0';
    if (c.ngroups > QNOT_GROUPS)
        return EINVAL;
    if ((config = config_node(peer)) == NULL || !config_map(config, &c, &id)) {
        g_log(2, "%s, user %u, group %u, type \"%s\": no access", peer,
              (unsigned)c.uid, (unsigned)c.gid, c.type);
        return EACCES;
    }
    return agent_for(peer, config, &id, &j->a);
}

/* Find the agent for a job, its counters, and the handle for a new file. Caller
 * holds g_lock. Returns 0 or an errno value. */
static int job_admit(const char *peer, struct job *j)
{
    struct handle *h = NULL;
    int rc;

    if (j->h.type == QNOT_IO) {
        if ((h = handle_of(peer, j->h.handle)) == NULL)
            return EBADF;
        j->a = h->a;
    } else if (j->h.type != QNOT_CONNECT) {
        return EINVAL;
    } else if ((rc = connect_admit(peer, j)) != 0) {
        return rc;
    }
    struct load *l = j->load = load_of(peer);
    if (!l || ((l->jobs >= PEER_JOBS || l->bytes + j->len > PEER_BYTES) &&
               !may_run(j)))
        return EAGAIN;
    return j->opens ? handle_new(j->a, &j->h.handle) : 0;
}

bool server_request(const char *peer, void *buf, size_t len, int err, bool *keep)
{
    struct qnot_hdr h;
    struct job *j = NULL;
    bool ok = true;

    memcpy(&h, buf, sizeof h);
    if (h.prio > g_opt.max_prio)
        h.prio = (uint16_t)g_opt.max_prio;
    if (h.prio < 1)
        h.prio = 1;
    if (h.type == QNOT_CANCEL)
        return cancel(peer, &h);

    if (h.type == QNOT_CLOSE) {
        /* Never refused. One per open file is enough, which bounds them. */
        pthread_mutex_lock(&g_lock);
        struct handle *f = handle_of(peer, h.handle);
        if (f) {
            j = f->close;
            f->close = NULL;
            j->h.prio = h.prio;
            job_queue(j);
            schedule();
        }
        pthread_mutex_unlock(&g_lock);
        return true;
    }

    if (!err && (j = job_new(&h, buf, len, keep)) == NULL)
        err = ENOMEM;
    pthread_mutex_lock(&g_lock);
    if (!err && !g_stopping) {
        err = job_admit(peer, j);
        if (err == EAGAIN)
            err = refusal(&h, j->buf, len);
    }
    if (g_stopping || err) {
        if (!g_stopping)
            ok = answer(peer, &h, err);
        if (j)
            job_free(j);
    } else {
        job_queue(j);
        schedule();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void server_peer_down(const char *peer)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_AGENTS; i++)
        if (g_agents[i].used && strcmp(g_agents[i].peer, peer) == 0)
            agent_end(&g_agents[i], 0);
    for (struct grant **p = &g_grants; *p;) {
        struct grant *g = *p;
        if (strcmp(g->peer, peer) == 0) {
            *p = g->next;
            free(g);
        } else {
            p = &g->next;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* Without g_lock. */
static int random_key(uint64_t *key)
{
    ssize_t n;

    do
        n = read(g_random, key, sizeof *key);
    while (n == -1 && errno == EINTR);
    return n == sizeof *key && *key ? 0 : n == -1 ? errno : EIO;
}

int server_fds_grant(const char *peer, const void *owner, struct qnot_fds *fds)
{
    struct grant *new[3] = { NULL };
    int rc = 0;

    server_fds_revoke(owner);
    for (int i = 0; i < 3 && rc == 0; i++) {
        if (!fds->fd[i])
            continue;
        if ((new[i] = calloc(1, sizeof *new[i])) == NULL) {
            rc = ENOMEM;
        } else if ((rc = random_key(&new[i]->key)) == 0) {
            new[i]->owner = owner;
            new[i]->handle = fds->fd[i];
            snprintf(new[i]->peer, sizeof new[i]->peer, "%s", peer);
        }
    }
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < 3; i++) {
        if (rc) {
            free(new[i]);
        } else if (new[i]) {
            fds->fd[i] = new[i]->key;
            new[i]->next = g_grants;
            g_grants = new[i];
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

void server_fds_revoke(const void *owner)
{
    pthread_mutex_lock(&g_lock);
    for (struct grant **p = &g_grants; *p;) {
        struct grant *g = *p;
        if (g->owner == owner) {
            *p = g->next;
            free(g);
        } else {
            p = &g->next;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

bool server_is_agent(pid_t pid)
{
    pthread_mutex_lock(&g_lock);
    bool is = agent_by_pid(pid) != NULL;
    pthread_mutex_unlock(&g_lock);
    return is;
}

int server_agent_pid(const char *peer, rcvid_t client)
{
    struct agent *a;

    pthread_mutex_lock(&g_lock);
    int rc = g_stopping ? EAGAIN : agent_for(peer, NULL, &g_nobody, &a);
    if (rc == 0) {
        a->since = now_ms();
        if (a->ready) {
            answer_pid(client, a->pid);
        } else {
            struct asker *k = malloc(sizeof *k);
            if (k) {
                *k = (struct asker){ .next = a->askers, .rcvid = client };
                a->askers = k;
            } else {
                rc = ENOMEM;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

void server_stop(void)
{
    uint64_t from = now_ms(), t;

    pthread_mutex_lock(&g_lock);
    g_stopping = true;
    for (int i = 0; i < MAX_AGENTS; i++)
        if (g_agents[i].used)
            agent_end(&g_agents[i], 0);
    /* An agent may wait for a local server that never answers. */
    while (g_processes > 0 && (t = now_ms()) < from + STOP_MS)
        wait_ms(&g_pcond, (unsigned)(from + STOP_MS - t));
    pthread_mutex_unlock(&g_lock);
}

static int thread_new(void *(*run)(void *))
{
    pthread_t th;
    int rc = pthread_create(&th, NULL, run, NULL);
    if (rc == 0)
        pthread_detach(th);
    return rc;
}

int server_start(const struct server_options *o)
{
    pthread_condattr_t attr;
    int rc;

    g_opt = *o;
    g_log = o->log;
    g_hcount = (uint32_t)time(NULL) % (UINT32_MAX / AGENT_HANDLES / 2);
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_scond, &attr);
    pthread_cond_init(&g_pcond, &attr);
    pthread_condattr_destroy(&attr);
    g_nobody.typed = policy_type_id(QNOTD_FDS_TYPE, &g_nobody.type);
    if (!g_nobody.typed && policy_wants_types())
        g_log(0, "the security policy has no type " QNOTD_FDS_TYPE
                 ". qnot-on does not work here");
    g_random = open("/dev/random", O_RDONLY | O_CLOEXEC);
    if (g_random == -1)
        g_log(0, "/dev/random: %s. qnot-on does not work here", strerror(errno));
    /* Other processes can connect to it, but only agents are answered. */
    g_chid = ChannelCreate(_NTO_CHF_DISCONNECT);
    if (g_chid == -1)
        return errno;
    for (int i = 0; i < RECEIVERS; i++)
        if ((rc = thread_new(receiver)) != 0)
            return rc;
    if ((rc = thread_new(starter)) != 0)
        return rc;
    return thread_new(reaper);
}
