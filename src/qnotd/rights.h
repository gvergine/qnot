/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Takes root away from qnotd.
 */
#ifndef QNOTD_RIGHTS_H
#define QNOTD_RIGHTS_H

#define USER_PRIO 63                    /* the highest one that needs no right */

/*
 * Change to the user of the configuration. What remains is the right to start
 * processes as the users that the configuration lists and as QNOTD_NOBODY, to
 * send SIGPIPE, and to use priorities up to prio. A process without root cannot
 * get more rights than that. Returns 0 or an errno value. Does nothing if this
 * process is not root.
 */
int rights_drop(unsigned prio);

#endif /* QNOTD_RIGHTS_H */
