/* SPDX-License-Identifier: Apache-2.0 */
#include "rights.h"
#include "config.h"
#include "policy.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <sys/procmgr.h>
#include <unistd.h>

/* Allow an ability for a range of values after root is gone, in addition to
 * earlier ranges. Processes that qnotd starts do not inherit it. */
static int allow(unsigned ability, unsigned from, unsigned to)
{
    return procmgr_ability(0, PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW |
                           PROCMGR_AOP_SUBRANGE | PROCMGR_AOP_INHERIT_NO | ability,
                           (uint64_t)from, (uint64_t)to, PROCMGR_AID_EOL);
}

static int allow_user(const struct identity *id, bool same)
{
    int rc = id->typed ? allow(PROCMGR_AID_SETTYPEID, id->type, id->type) : 0;

    if (rc)
        return rc;
    if (same) {                         /* all but root */
        rc = allow(PROCMGR_AID_SPAWN_SETUID, 1, INT_MAX);
        if (rc == 0)
            rc = allow(PROCMGR_AID_SPAWN_SETGID, 0, INT_MAX);
        return rc ? rc : allow(PROCMGR_AID_SETGID, 0, INT_MAX);
    }
    rc = allow(PROCMGR_AID_SPAWN_SETUID, (unsigned)id->uid, (unsigned)id->uid);
    if (rc == 0)
        rc = allow(PROCMGR_AID_SPAWN_SETGID, (unsigned)id->gid, (unsigned)id->gid);
    for (unsigned i = 0; rc == 0 && i < id->ngroups; i++)   /* setgroups() */
        rc = allow(PROCMGR_AID_SETGID, (unsigned)id->groups[i],
                   (unsigned)id->groups[i]);
    return rc;
}

int rights_drop(unsigned prio)
{
    struct identity nobody = { .uid = QNOTD_NOBODY, .gid = QNOTD_NOBODY };
    const struct identity *own = config_user();
    gid_t none = 0;
    int rc;

    if (geteuid() != 0)
        return 0;
    nobody.typed = policy_type_id(QNOTD_FDS_TYPE, &nobody.type);
    if ((rc = allow_user(&nobody, false)) != 0 || (rc = config_users(allow_user)) != 0)
        return rc;
    /* For a program whose pipe on another node has no reader any more. */
    if ((rc = allow(PROCMGR_AID_SIGNAL, SIGPIPE, SIGPIPE)) != 0)
        return rc;
    if (prio > USER_PRIO &&
        (rc = allow(PROCMGR_AID_PRIORITY, USER_PRIO + 1, prio)) != 0)
        return rc;
    if (setgroups(0, &none) != 0 || setgid(own->gid) != 0 || setuid(own->uid) != 0)
        return errno;
    return geteuid() == own->uid ? 0 : EPERM;
}
