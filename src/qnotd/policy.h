/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The security policy of this node, if it has one. See examples/qnot.policy.
 */
#ifndef QNOTD_POLICY_H
#define QNOTD_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* The type of the agents for the descriptors of qnot-on. */
#define QNOTD_FDS_TYPE "qnot_fds_t"

/* Call it first, once. */
void policy_open(void);

/* The name of a type, or NULL without a policy. The string stays valid. */
const char *policy_type_name(uint32_t id);

/* Returns false if there is no such type or no policy. */
bool policy_type_id(const char *name, uint32_t *id);

/* Whether qnotd has a type of its own. Agents must then have another one, or they
 * would have the rights of qnotd. */
bool policy_wants_types(void);

#endif /* QNOTD_POLICY_H */
