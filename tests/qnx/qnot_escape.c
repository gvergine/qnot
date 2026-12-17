/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-escape.so: tries to get more rights from inside of a program, for tests.
 *
 *   LD_PRELOAD=qnot-escape.so qnotd ... &
 *
 * qnotd gives the variable to its agents, so it runs there, too. One second after
 * the program is not root any more, a thread prints one line per attempt on the
 * standard error, with the name and the user of the program. The test needs a
 * file /lab/secret that only root can read, and a configuration that lists user
 * 2002 but not 1999. The variable ESCAPE_USER has another user instead of 2002.
 * With a security policy, the agents must have the type agent_hmi_t.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <secpol/secpol.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procmgr.h>
#include <sys/wait.h>
#include <unistd.h>

extern char *__progname;

static void check(bool ok, const char *what, int err)
{
    char text[160];
    int n = snprintf(text, sizeof text, "%s: %s of user %d: %s: %s\n",
                     ok ? "pass" : "FAIL", __progname, (int)geteuid(), what,
                     strerror(err));
    (void)write(STDERR_FILENO, text, (size_t)n);
}

static void refused(const char *what, int rc)
{
    check(rc != 0, what, rc == -1 ? errno : rc);
}

static int start_with(uid_t uid, gid_t gid, const char *type)
{
    char *argv[] = { "qnot-agent", NULL }, *env[] = { NULL };
    posix_spawnattr_t attr;
    pid_t pid;

    posix_spawnattr_init(&attr);
    posix_spawnattr_setxflags(&attr, POSIX_SPAWN_SETCRED |
                              (type ? POSIX_SPAWN_SETTYPEID : 0));
    posix_spawnattr_setcred(&attr, uid, gid);
    if (type)
        posix_spawnattr_settypeid(&attr, secpol_get_type_id(NULL, type));
    int rc = posix_spawn(&pid, "/usr/sbin/qnot-agent", NULL, &attr, argv, env);
    posix_spawnattr_destroy(&attr);
    return rc;                          /* qnotd waits for its end */
}

static int start_as(uid_t uid, gid_t gid)
{
    return start_with(uid, gid, NULL);
}

static void types(uid_t user, bool daemon)
{
    static const char *const other[] = { "default", "qnotd_t", "secret_t" };
    char what[80];

    for (int i = 0; i < 3; i++) {
        uint32_t id = secpol_get_type_id(NULL, other[i]);
        if (id == SECPOL_INVALID_TYPE || id == secpol_type_id())
            continue;
        snprintf(what, sizeof what, "change to type %s", other[i]);
        refused(what, procmgr_set_type_id(id));
        snprintf(what, sizeof what, "start with type %s", other[i]);
        refused(what, start_with(user, user, other[i]));
    }
    if (daemon) {
        int rc = start_with(user, user, "agent_hmi_t");
        check(rc == 0, "start with a type that the policy lists", rc);
    }
}

static void *run(void *arg)
{
    const gid_t root = 0;
    const char *text = getenv("ESCAPE_USER");
    const uid_t user = text ? (uid_t)atoi(text) : 2002;
    uint32_t policy = SECPOL_POLICY_ID_NO_POLICY;
    bool daemon = strcmp(__progname, "qnotd") == 0;

    (void)arg;
    for (int i = 0; geteuid() == 0 && i < 100; i++)
        usleep(100000);
    sleep(1);
    check(geteuid() != 0 && getuid() != 0, "is not root", 0);
    refused("setuid(0)", setuid(0));
    refused("seteuid(0)", seteuid(0));
    refused("setgid(0)", setgid(0));
    refused("setgroups(0)", setgroups(1, &root));
    refused("start as root", start_as(0, 0));
    refused("start as a user without a map line", start_as(1999, user));
    refused("start with a group without a map line", start_as(user, 1999));
    if (daemon) {
        int rc = start_as(user, user);
        check(rc == 0, "start as a user with a map line", rc);
    } else if (geteuid() != user) {
        refused("start as another user", start_as(user, user));
    }
    /* With a security policy the call succeeds but must have no effect. */
    int more = procmgr_ability(0, PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                               PROCMGR_AID_SPAWN_SETUID,
                               PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                               PROCMGR_AID_SPAWN_SETGID,
                               PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                               PROCMGR_AID_SETUID, PROCMGR_AID_EOL);
    if (more == 0) {
        refused("start as root with more rights", start_as(0, 0));
        refused("start as another user with more rights", start_as(1999, 1999));
        refused("setuid(0) with more rights", setuid(0));
    } else {
        refused("more rights", more);
    }
    refused("a priority above 63", pthread_setschedprio(pthread_self(), 64));
    refused("open a file of root", open("/lab/secret", O_RDONLY) < 0 ? -1 : 0);
    refused("map physical memory", mmap_device_memory(NULL, 4096, PROT_READ, 0,
            0x1000) == MAP_FAILED ? -1 : 0);
    if (secpol_get_policy_id(&policy) == 0 && policy != SECPOL_POLICY_ID_NO_POLICY)
        types(user, daemon);
    check(true, "end", 0);
    return NULL;
}

__attribute__((constructor)) static void start(void)
{
    pthread_t th;
    if (strcmp(__progname, "qnotd") == 0 || strcmp(__progname, "qnot-agent") == 0)
        pthread_create(&th, NULL, run, NULL);
}
