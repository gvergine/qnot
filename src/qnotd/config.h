/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The configuration file: what other nodes may do on this one.
 *
 *   # comment
 *   tls key|cert|ca|crl FILE           TLS between the nodes; before all nodes
 *   tls dates ignore                   accept certificates outside their dates
 *   tls rekey SIZE TIME                new keys after so many bytes or seconds
 *   insecure                           no TLS between the nodes; before all nodes
 *   user U:G                           of qnotd itself; before all nodes
 *   node node1                         or "node *" for nodes without an entry
 *       allow r|rw /path               the path and all below it
 *       map type=NAME|uid=N|gid=N|any to U:G [groups N ...] [type NAME]
 *       map type=NAME|uid=N|gid=N|any same [type NAME]
 *       run                            qnot-on may start programs
 */
#ifndef QNOTD_CONFIG_H
#define QNOTD_CONFIG_H

#include "proto.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* A user of this node, with a security type if typed is set. */
struct identity {
    bool     typed;
    uint32_t type;
    uid_t    uid;
    gid_t    gid;
    unsigned ngroups;
    gid_t    groups[NGROUPS_MAX];       /* the rest is 0 */
};

/* The user of qnotd without another one in the file, and that of the agents for
 * the descriptors of qnot-on. */
#define QNOTD_USER   65533
#define QNOTD_NOBODY 65534

struct map;

struct node_config {
    struct node_config *next;
    char               *name;
    struct map         *maps;
    char              **rules;          /* "r/path" or "rw/path" */
    unsigned            nrules;
    bool                run;
};

/* Read the file, once. With optional it may be missing. Returns false after a
 * message on the standard error. */
bool config_load(const char *path, bool optional,
                 void (*log)(int level, const char *fmt, ...));

/* The file has the line insecure. */
bool config_insecure(void);

/* The tls lines, or NULL without key, cert and ca. */
struct tls_config {
    const char *key, *cert, *ca, *crl;  /* crl may be NULL */
    bool        dates_ignore;
    uint64_t    rekey_bytes;            /* a new key after so many bytes sent */
    unsigned    rekey_s;                /* or after so many seconds */
};
const struct tls_config *config_tls(void);

/* The user of qnotd. */
const struct identity *config_user(void);

bool identity_equal(const struct identity *a, const struct identity *b);

/* Calls fn for each user that config_map() can return until it returns an error.
 * Returns that or 0. With same it is every user but root; id has the type. */
int config_users(int (*fn)(const struct identity *id, bool same));

/* The entry for a node, or NULL. */
const struct node_config *config_node(const char *peer);

/* The local user for a client on this node. Returns false if there is none. */
bool config_map(const struct node_config *n, const struct qnot_connect *c,
                struct identity *id);

#endif /* QNOTD_CONFIG_H */
