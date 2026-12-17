/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Threads of qnot-agent, and its messages to qnotd, see agent_msg.h.
 *
 * Each worker executes one request at a time. One worker always waits for the
 * next request: the last one that gets something to do starts another. If that
 * fails, it is tried again. The main
 * thread waits for orders. If qnotd ends, so does the agent.
 */
#include "agent.h"
#include "paths.h"
#include "run.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define USER_PRIO  63               /* the highest one without root */
#define CANCEL_MS  100              /* until the signal is repeated */

struct worker {
    bool      used;
    pthread_t thread;
    uint32_t  number;               /* of its job, or 0 */
    uint32_t  cancel;               /* number of the job to be interrupted */
    bool      deaf;                 /* too late to interrupt it */
};

const char *g_peer;
bool        g_programs, g_only_fds;

static int             g_verbose;
static int             g_qnotd;         /* connection */
static int             g_own_prio;      /* of threads without a request */

static struct worker   g_workers[AGENT_THREADS];
static bool            g_missing;       /* no thread could be started */
static unsigned        g_idle;          /* workers that wait for a request */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond;          /* a request is to be interrupted */
static sigset_t        g_cancel_set;    /* CANCEL_SIG */

/* Messages go to slogger2: slog2info -b qnot-agent. If the type of the agent
 * may not reach slogger2, only errors appear, on the standard error. */
static slog2_buffer_t g_slog;
static bool           g_slog_ok;

static void log_open(void)
{
    slog2_buffer_set_config_t config = {
        .num_buffers = 1,
        .buffer_set_name = "qnot-agent",
        .verbosity_level = SLOG2_DEBUG2,
        .buffer_config = { { .buffer_name = "qnot-agent", .num_pages = 2 } },
    };
    g_slog_ok = slog2_register(&config, &g_slog, 0) == 0;
}

void agent_log(int level, const char *fmt, ...)
{
    static const uint8_t severity[] = { SLOG2_ERROR, SLOG2_INFO, SLOG2_DEBUG1,
                                        SLOG2_DEBUG2 };
    char text[512];
    va_list ap;

    if (level > g_verbose || (!g_slog_ok && level > 0))
        return;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (g_slog_ok) {
        slog2c(g_slog, 0, severity[level < 3 ? level : 3], text);
    } else {
        char line[540];
        snprintf(line, sizeof line, "qnot-agent: %s\n", text);
        (void)write(STDERR_FILENO, line, strlen(line));
    }
}

static void quit(void)
{
    run_stop();
    _exit(0);                       /* this closes all files */
}

/* ------------------------------------------------------------------ */
/* Interrupts                                                          */
/* ------------------------------------------------------------------ */

static void on_cancel(int sig)
{
    (void)sig;                      /* only there to end a blocking call */
}

static bool worker_start(void);

static bool to_interrupt(const struct worker *w)
{
    return w->used && w->number && w->cancel == w->number && !w->deaf;
}

bool job_cancelled(struct job *j)
{
    struct worker *w = &g_workers[j->worker];
    pthread_mutex_lock(&g_lock);
    bool c = w->cancel == j->number;
    pthread_mutex_unlock(&g_lock);
    return c;
}

/* From here on the job can be interrupted. Outside of a job the signal is blocked:
 * it would also end a message to qnotd. */
static void job_begin(const struct job *j)
{
    if (pthread_setschedprio(pthread_self(), j->h.prio) != 0)
        pthread_setschedprio(pthread_self(), USER_PRIO);
    pthread_sigmask(SIG_UNBLOCK, &g_cancel_set, NULL);
}

/* From here on it is not interrupted any more, and its priority only counts for
 * the order of sending. */
static void job_done(const struct job *j)
{
    struct worker *w = &g_workers[j->worker];

    pthread_sigmask(SIG_BLOCK, &g_cancel_set, NULL);
    pthread_mutex_lock(&g_lock);
    w->deaf = true;
    bool signalled = w->cancel == j->number;
    pthread_mutex_unlock(&g_lock);
    if (signalled) {                    /* not for the next job */
        struct timespec now = { 0 };
        (void)sigtimedwait(&g_cancel_set, NULL, &now);
    }
    pthread_setschedprio(pthread_self(), g_own_prio);
}

/*
 * Signals the threads of cancelled jobs. A signal that arrives just before
 * the thread blocks, after its last check, has no effect. So it is repeated until
 * the job has its result.
 */
static void *interrupter(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        if (g_missing)
            g_missing = !worker_start();
        bool again = g_missing;
        for (unsigned i = 0; i < AGENT_THREADS; i++) {
            if (to_interrupt(&g_workers[i])) {
                pthread_kill(g_workers[i].thread, CANCEL_SIG);
                again = true;
            }
        }
        if (again) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += CANCEL_MS * 1000000;
            ts.tv_sec += ts.tv_nsec / 1000000000;
            ts.tv_nsec %= 1000000000;
            (void)pthread_cond_timedwait(&g_cond, &g_lock, &ts);
        } else {
            pthread_cond_wait(&g_cond, &g_lock);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Replies                                                             */
/* ------------------------------------------------------------------ */

void job_reply(struct job *j, uint32_t handle, int32_t status,
               unsigned char *data, size_t len)
{
    j->flags = AGENT_REPLY;
    j->handle = handle;
    j->status = status;
    j->data = data;
    j->len = len;
}

/* Send a message with data to qnotd. Returns -1 with errno. */
static long tell(const struct agent_msg *m, const void *data,
                 const iov_t *reply, int parts)
{
    iov_t iov[2];
    SETIOV(&iov[0], (void *)m, sizeof *m);
    SETIOV(&iov[1], (void *)data, m->len);
    return MsgSendv(g_qnotd, iov, m->len ? 2 : 1, reply, parts);
}

void job_send(struct job *j, uint32_t handle, int32_t status,
              const void *data, size_t len)
{
    struct agent_msg m = {
        .type = AGENT_SEND, .worker = j->worker, .number = j->number,
        .len = (uint32_t)len, .h = { .handle = handle, .status = status },
    };
    job_done(j);
    (void)tell(&m, data, NULL, 0);
    j->flags = 0;
}

void agent_post(const struct qnot_hdr *h, const void *data, size_t len)
{
    struct agent_msg m = { .type = AGENT_POST, .len = (uint32_t)len, .h = *h };
    while (tell(&m, data, NULL, 0) == -1 && errno == ENOMEM)
        usleep(10000);
}

/* ------------------------------------------------------------------ */
/* Workers                                                             */
/* ------------------------------------------------------------------ */

static void execute(struct job *j, const unsigned char *body, size_t len)
{
    switch (j->h.type) {
    case QNOT_CONNECT: files_connect(j, body, len); break;
    case QNOT_IO:      files_io(j, body, len);      break;
    case QNOT_CLOSE:   files_close(j->h.handle);    break;
    }
}

/* The whole of a long request. Returns NULL without memory. */
static unsigned char *fetch(const struct job *j, const unsigned char *first,
                            size_t len)
{
    struct agent_msg m = { .type = AGENT_FETCH, .worker = j->worker,
                           .number = j->number };
    unsigned char *all = malloc(len);
    iov_t rest;

    if (!all)
        return NULL;
    memcpy(all, first, AGENT_INLINE);
    SETIOV(&rest, all + AGENT_INLINE, len - AGENT_INLINE);
    if (tell(&m, NULL, &rest, 1) == -1) {
        free(all);
        return NULL;
    }
    return all;
}

static void run_job(struct job *j, const unsigned char *body, size_t len)
{
    unsigned char *all = NULL;

    if (len > AGENT_INLINE && (all = fetch(j, body, len)) == NULL) {
        job_reply(j, 0, -ENOMEM, NULL, 0);
    } else {
        job_begin(j);
        execute(j, all ? all : body, len);
    }
    job_done(j);
    free(all);
    if (j->later)
        j->flags = AGENT_LATER;
}

static void *worker(void *arg)
{
    struct worker *w = arg;
    struct job j = { .worker = (uint32_t)(w - g_workers) };
    unsigned char body[AGENT_INLINE];
    struct agent_job next;
    iov_t reply[2];

    SETIOV(&reply[0], &next, sizeof next);
    SETIOV(&reply[1], body, sizeof body);
    for (;;) {
        struct agent_msg m = {
            .type = AGENT_NEXT, .flags = j.flags, .worker = j.worker,
            .number = j.number, .len = (uint32_t)j.len,
            .h = { .handle = j.handle, .status = j.status },
        };
        pthread_mutex_lock(&g_lock);
        w->number = 0;
        g_idle++;
        pthread_mutex_unlock(&g_lock);

        long rc = tell(&m, j.data, reply, 2);
        free(j.data);
        if (rc == -1)                   /* qnotd is gone, or ends this agent */
            for (;;)
                pause();

        pthread_mutex_lock(&g_lock);
        bool alone = --g_idle == 0;
        w->number = next.number;
        w->deaf = false;
        if (next.number == 0)
            w->used = false;
        else if (w->cancel == next.number)
            pthread_cond_signal(&g_cond);       /* the order was faster */
        if (alone && next.number && !worker_start()) {
            g_missing = true;
            pthread_cond_signal(&g_cond);
        }
        pthread_mutex_unlock(&g_lock);
        if (next.number == 0)
            return NULL;
        j = (struct job){ .h = next.h, .number = next.number,
                          .worker = j.worker };
        run_job(&j, body, next.len);
    }
}

/* Caller holds g_lock. */
static bool worker_start(void)
{
    for (unsigned i = 0; i < AGENT_THREADS; i++) {
        struct worker *w = &g_workers[i];
        if (w->used)
            continue;
        w->cancel = 0;
        if (pthread_create(&w->thread, NULL, worker, w) == 0) {
            pthread_detach(w->thread);
            w->used = true;
        }
        return w->used;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Start                                                               */
/* ------------------------------------------------------------------ */

/* Does what qnotd orders. Never returns. */
static void obey(void)
{
    struct agent_msg m = { .type = AGENT_ORDERS };
    struct agent_order o;

    for (;;) {
        if (MsgSend(g_qnotd, &m, sizeof m, &o, sizeof o) == -1) {
            if (errno == EINTR)
                continue;
            quit();
        }
        if (o.what == AGENT_QUIT)
            quit();
        if (o.what == AGENT_CANCEL && o.worker < AGENT_THREADS) {
            pthread_mutex_lock(&g_lock);
            g_workers[o.worker].cancel = o.number;
            pthread_cond_signal(&g_cond);
            pthread_mutex_unlock(&g_lock);
        }
    }
}

static int start(void)
{
    struct sched_param param;
    struct sigaction sa;
    pthread_condattr_t attr;
    pthread_t th;
    int policy, rc;

    /* New threads inherit the priority. */
    pthread_getschedparam(pthread_self(), &policy, &param);
    g_own_prio = param.sched_priority;
    sigemptyset(&g_cancel_set);
    sigaddset(&g_cancel_set, CANCEL_SIG);
    pthread_sigmask(SIG_BLOCK, &g_cancel_set, NULL);    /* inherited, too */
    umask(0);               /* modes arrive with the client's umask applied */
    /* The server of a FIFO without readers sends SIGPIPE to the process that
     * writes. The qnotd of the program signals the program. */
    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_cancel;
    if (sigaction(CANCEL_SIG, &sa, NULL) != 0)
        return errno;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cond, &attr);
    pthread_condattr_destroy(&attr);
    if ((rc = run_start_reaper()) != 0 || (rc = files_start()) != 0 ||
        (rc = pthread_create(&th, NULL, interrupter, NULL)) != 0)
        return rc;
    pthread_detach(th);
    pthread_mutex_lock(&g_lock);
    bool ok = worker_start();
    pthread_mutex_unlock(&g_lock);
    return ok ? 0 : EAGAIN;
}

/* For the arguments see agent_msg.h. */
int main(int argc, char **argv)
{
    if (argc < 6) {
        fputs("qnot-agent is started by qnotd\n", stderr);
        return 1;
    }
    /* Only the standard input, output and error. */
    for (int fd = 3, end = (int)sysconf(_SC_OPEN_MAX); fd < end; fd++)
        close(fd);
    g_verbose = atoi(argv[3]);
    log_open();
    g_peer = argv[4];
    g_programs = strcmp(argv[5], AGENT_FOR_RUN) == 0;
    g_only_fds = strcmp(argv[5], AGENT_FOR_FDS) == 0;
    paths_start(argv + 6, (unsigned)argc - 6, g_programs);
    g_qnotd = ConnectAttach(0, atoi(argv[1]), atoi(argv[2]), _NTO_SIDE_CHANNEL,
                            _NTO_COF_CLOEXEC);
    if (g_qnotd == -1) {
        int err = errno;
        agent_log(0, "no connection to qnotd: %s", strerror(err));
        return err;
    }
    int rc = start();
    if (rc) {
        agent_log(0, "cannot start: %s", strerror(rc));
        return rc;
    }
    obey();
}
