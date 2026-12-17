/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-on: runs a command on another node.
 *
 * Opens /net/<node>, and asks the qnotd of that node to start the command, to
 * pass on signals and to wait for the end; see "Programs" in proto.h. The
 * command uses the standard input, output and error of qnot-on itself: they are
 * offered to the agent of the local qnotd with dupfd_register(), which works for
 * files, terminals and pipes.
 */
#include "../qnotd/proto.h"
#include "usage.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <qnot/transport.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dupfd.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include <unistd.h>

#define EXIT_FAILED        255         /* qnot-on or the connection failed */
#define EXIT_NO_EXEC    126         /* as a shell does */
#define EXIT_NOT_FOUND  127

extern char **environ;

static const int g_signals[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGUSR1,
                                 SIGUSR2, SIGWINCH };

static int fail(const char *what, const char *why)
{
    fprintf(stderr, "qnot-on: %s: %s\n", what, why);
    return EXIT_FAILED;
}

/* The process that serves this file. */
static pid_t server_of(int fd)
{
    struct _server_info info;
    return ConnectServerInfo(0, fd, &info) == fd ? info.pid : -1;
}

static void signal_set(sigset_t *set)
{
    sigemptyset(set);
    for (size_t i = 0; i < sizeof g_signals / sizeof g_signals[0]; i++)
        sigaddset(set, g_signals[i]);
}

/* Passes the signals on to the command. */
static void *signal_thread(void *arg)
{
    int fd = *(int *)arg, sig;
    sigset_t set;

    signal_set(&set);
    while (sigwait(&set, &sig) == 0) {
        int32_t value = sig;
        (void)devctl(fd, QNOT_DCMD_SIGNAL, &value, sizeof value, NULL);
    }
    return NULL;
}

/* On this node there is nothing to ask for. */
static int run_here(const char *dir, char **argv)
{
    if (dir && chdir(dir) != 0)
        return fail(dir, strerror(errno));
    execvp(argv[0], argv);
    int err = errno;
    (void)fail(argv[0], strerror(err));
    return err == ENOENT ? EXIT_NOT_FOUND : EXIT_NO_EXEC;
}

/* The request: struct qnot_run, the directory, the arguments, the variables. */
static char *request(const char *dir, char **argv, const struct qnot_fds *fds,
                     size_t *len)
{
    struct qnot_run run = { 0 };
    size_t size = sizeof run + strlen(dir) + 1;

    for (char **s = argv; *s; s++, run.argc++)
        size += strlen(*s) + 1;
    for (char **s = environ; *s; s++, run.envc++)
        size += strlen(*s) + 1;
    memcpy(run.fds, fds->fd, sizeof run.fds);
    char *buf = malloc(size), *p = buf;
    if (!buf)
        return NULL;
    memcpy(p, &run, sizeof run);
    p = stpcpy(p + sizeof run, dir) + 1;
    for (char **s = argv; *s; s++)
        p = stpcpy(p, *s) + 1;
    for (char **s = environ; *s; s++)
        p = stpcpy(p, *s) + 1;
    *len = size;
    return buf;
}

int main(int argc, char **argv)
{
    const char *dir = NULL;
    char path[8 + QNOT_NAME_MAX], cwd[PATH_MAX];
    int opt;

    while ((opt = getopt(argc, argv, "+d:hV")) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 'h': fputs(USAGE, stdout); return 0;
        case 'V': puts("qnot-on " QNOT_VERSION); return 0;
        default:  fputs(USAGE, stderr); return EXIT_FAILED;
        }
    }
    if (argc - optind < 2) {
        fputs(USAGE, stderr);
        return EXIT_FAILED;
    }
    const char *node = argv[optind];
    argv += optind + 1;
    if (!node[0] || strchr(node, '/') || strlen(node) > QNOT_NAME_MAX)
        return fail(node, "not a node name");
    if (dir && dir[0] != '/')
        return fail(dir, "not an absolute path");

    int net = open("/net", O_RDONLY | O_CLOEXEC);
    if (net < 0)
        return fail("/net", "qnotd does not run");
    pid_t qnotd = server_of(net);
    close(net);
    snprintf(path, sizeof path, "/net/%s", node);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return fail(node, errno == ENOENT ? "no such node" : strerror(errno));
    if (server_of(fd) != qnotd) {       /* qnotd leads this node's name to / */
        close(fd);
        return run_here(dir, argv);
    }
    if (!dir && (dir = getcwd(cwd, sizeof cwd)) == NULL)
        return fail("current directory", strerror(errno));

    int32_t agent;
    int rc = devctl(fd, QNOT_DCMD_AGENT, &agent, sizeof agent, NULL);
    if (rc != EOK)
        return fail("agent for this node", strerror(rc));

    struct qnot_fds fds = { { 0 } };
    for (int i = 0; i < 3; i++) {       /* 0 for one that is closed */
        dupfd_handle_t handle;
        if (dupfd_register(agent, i, 0, &handle) == 0)
            fds.fd[i] = handle;
    }
    rc = devctl(fd, QNOT_DCMD_FDS, &fds, sizeof fds, NULL);
    if (rc != EOK)
        return fail("standard input and output", strerror(rc));

    size_t len;
    char *buf = request(dir, argv, &fds, &len);
    if (!buf)
        return fail(node, strerror(ENOMEM));

    /* Signals from now on are for the command. */
    sigset_t set;
    signal_set(&set);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    struct qnot_run_reply r = { 0 };
    iov_t to, from;
    SETIOV(&to, buf, len);
    SETIOV(&from, &r, sizeof r);
    rc = devctlv(fd, QNOT_DCMD_RUN, 1, 1, &to, &from, NULL);
    if (rc != EOK)
        return fail(node, rc == ENOTTY || rc == ENOSYS || rc == EISDIR
                              ? "its qnotd does not support qnot-on" : strerror(rc));
    free(buf);
    if (r.error) {
        (void)fail(r.what == QNOT_RUN_DIR ? dir : argv[0], strerror(r.error));
        return r.what != QNOT_RUN_PROGRAM ? EXIT_FAILED :
               r.error == ENOENT ? EXIT_NOT_FOUND : EXIT_NO_EXEC;
    }

    pthread_t th;
    if ((rc = pthread_create(&th, NULL, signal_thread, &fd)) != 0)
        return fail("signals", strerror(rc));
    int32_t status = 0;
    do
        rc = devctl(fd, QNOT_DCMD_WAIT, &status, sizeof status, NULL);
    while (rc == EINTR);
    if (rc != EOK)
        return fail(node, strerror(rc));
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
