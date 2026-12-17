/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The paths of this node that the peer may open, as the configuration of qnotd
 * lists them.
 */
#ifndef QNOT_AGENT_PATHS_H
#define QNOT_AGENT_PATHS_H

#include <stdbool.h>

/* Rules are "r/path" or "rw/path", an array that stays. With programs the peer
 * may read "/" itself, the directory that qnot-on opens. */
void paths_start(char *const *rules, unsigned count, bool programs);

/*
 * Check an absolute path without "..". path has PATH_MAX bytes and gets the path
 * without symbolic links, which is the one to use then. follow: the last
 * component can be a link, too. *readonly tells what the rule allows.
 * Returns 0 or an errno value.
 */
int  paths_check(char *path, bool follow, bool write, bool *readonly);

#endif /* QNOT_AGENT_PATHS_H */
