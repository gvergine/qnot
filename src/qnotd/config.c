/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Reads the configuration file, see config.h. Nothing changes after that, so the
 * other functions need no lock.
 */
#include "config.h"
#include "policy.h"

#include <errno.h>
#include <qnot/transport.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_WORDS 32
#define BLANKS    " \t\r\n"

/* The first map that matches applies. */
struct map {
    struct map     *next;
    enum { BY_TYPE, BY_UID, BY_GID, ANY } by;
    unsigned        value;
    char           *type;               /* BY_TYPE */
    bool            same;               /* keep uid, gid and groups */
    struct identity id;
};

static struct node_config *g_nodes;
static struct identity     g_user = { .uid = QNOTD_USER, .gid = QNOTD_USER };
static bool                g_insecure;
static struct tls_config   g_tls = { .rekey_bytes = 1ull << 30, .rekey_s = 3600 };
static bool                g_tls_seen;  /* a tls line */

static const char *g_path;              /* only while the file is read */
static unsigned    g_line;
static void      (*g_log)(int level, const char *fmt, ...);

static bool bad(const char *what, const char *word)
{
    fprintf(stderr, "qnotd: %s:%u: %s%s%s\n", g_path, g_line, what,
            word ? ": " : "", word ? word : "");
    return false;
}

static void *need(void *p)
{
    if (!p) {
        fputs("qnotd: no memory for the configuration\n", stderr);
        exit(1);
    }
    return p;
}

/* A uid or gid at *s. Moves *s behind it. */
static bool number(const char **s, unsigned *out)
{
    char *end;

    if (**s < '0' || **s > '9')
        return false;
    errno = 0;
    unsigned long v = strtoul(*s, &end, 10);
    if (errno || v > INT_MAX)
        return false;
    *out = (unsigned)v;
    *s = end;
    return true;
}

static bool whole_number(const char *s, unsigned *out)
{
    return number(&s, out) && !*s;
}

/* "<uid>:<gid>" */
static bool user(const char *s, struct identity *id)
{
    unsigned uid, gid;

    if (!number(&s, &uid) || *s != ':' || !whole_number(s + 1, &gid))
        return false;
    id->uid = (uid_t)uid;
    id->gid = (gid_t)gid;
    return true;
}

/* Processes of the same user have power over each other. */
static bool reserved(uid_t uid)
{
    return uid == g_user.uid || uid == QNOTD_NOBODY;
}

static bool parse_user(char **w, int n)
{
    static bool seen;

    if (n != 2 || !user(w[1], &g_user))
        return bad("expected: user <uid>:<gid>", NULL);
    if (seen || g_nodes)
        return bad("only one such line, before all nodes", w[0]);
    seen = true;
    if (g_user.uid == 0 || g_user.uid == QNOTD_NOBODY)
        return bad("not possible for qnotd", w[1]);
    return true;
}

static bool parse_insecure(int n)
{
    if (n != 1)
        return bad("expected: insecure", NULL);
    if (g_insecure || g_nodes)
        return bad("only one such line, before all nodes", "insecure");
    if (g_tls_seen)
        return bad("not together with tls lines", "insecure");
    g_insecure = true;
    return true;
}

/* "64K", "1G": bytes. */
static bool size(const char *s, uint64_t *out)
{
    char *end;

    if (*s < '0' || *s > '9')
        return false;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    unsigned shift = 0;
    if (*end == 'K')
        shift = 10;
    else if (*end == 'M')
        shift = 20;
    else if (*end == 'G')
        shift = 30;
    if (errno || (shift && end[1]) || (!shift && *end) || v > (1ull << 40))
        return false;
    *out = (uint64_t)v << shift;
    return true;
}

/* "30s", "10m", "1h": seconds. */
static bool duration(const char *s, unsigned *out)
{
    char *end;

    if (*s < '0' || *s > '9')
        return false;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    unsigned long unit = *end == 's' ? 1 : *end == 'm' ? 60 : *end == 'h' ? 3600 : 0;
    if (errno || !unit || end[1] || v > 1000000)
        return false;
    *out = (unsigned)(v * unit);
    return true;
}

static bool parse_tls(char **w, int n)
{
    static bool dates, rekey;
    const char **file = NULL;
    bool *once = NULL;

    if (n == 3 && strcmp(w[1], "key") == 0)
        file = &g_tls.key;
    else if (n == 3 && strcmp(w[1], "cert") == 0)
        file = &g_tls.cert;
    else if (n == 3 && strcmp(w[1], "ca") == 0)
        file = &g_tls.ca;
    else if (n == 3 && strcmp(w[1], "crl") == 0)
        file = &g_tls.crl;
    else if (n == 3 && strcmp(w[1], "dates") == 0 && strcmp(w[2], "ignore") == 0)
        once = &dates;
    else if (n == 4 && strcmp(w[1], "rekey") == 0)
        once = &rekey;
    else
        return bad("expected: tls key|cert|ca|crl <file>, tls dates ignore or "
                   "tls rekey <size> <time>", NULL);
    if ((file && *file) || (once && *once) || g_nodes)
        return bad("only one such line, before all nodes", w[1]);
    if (g_insecure)
        return bad("not together with the line insecure", w[0]);
    g_tls_seen = true;
    if (once == &dates) {
        g_tls.dates_ignore = true;
    } else if (once == &rekey) {
        if (!size(w[2], &g_tls.rekey_bytes) || g_tls.rekey_bytes < (64u << 10) ||
            g_tls.rekey_bytes > (64ull << 30))
            return bad("a size from 64K to 64G, such as 1G", w[2]);
        if (!duration(w[3], &g_tls.rekey_s) || g_tls.rekey_s < 1 ||
            g_tls.rekey_s > 24 * 3600)
            return bad("a time from 1s to 24h, such as 1h", w[3]);
    } else if (w[2][0] != '/') {
        return bad("not an absolute path", w[2]);
    } else {
        *file = need(strdup(w[2]));
    }
    if (once)
        *once = true;
    return true;
}

static bool parse_node(char **w, int n, struct node_config **cur)
{
    struct node_config **end = &g_nodes;

    if (n != 2)
        return bad("expected: node <name>", NULL);
    if (strlen(w[1]) > QNOT_NAME_MAX || strchr(w[1], '/'))
        return bad("not a node name", w[1]);
    for (; *end; end = &(*end)->next)
        if (strcmp((*end)->name, w[1]) == 0)
            return bad("this node has an entry already", w[1]);
    *cur = *end = need(calloc(1, sizeof **end));
    (*cur)->name = need(strdup(w[1]));
    return true;
}

static bool parse_allow(char **w, int n, struct node_config *node)
{
    if (n != 3 || (strcmp(w[1], "r") != 0 && strcmp(w[1], "rw") != 0))
        return bad("expected: allow r|rw <path>", NULL);
    if (w[2][0] != '/' || strlen(w[2]) >= PATH_MAX)
        return bad("not an absolute path", w[2]);

    char *rule = need(malloc(strlen(w[1]) + strlen(w[2]) + 2)), *save = NULL;
    size_t len = strlen(strcpy(rule, w[1]));
    for (char *p = strtok_r(w[2], "/", &save); p; p = strtok_r(NULL, "/", &save)) {
        if (strcmp(p, ".") == 0 || strcmp(p, "..") == 0) {
            free(rule);
            return bad("a path must not contain", p);
        }
        len += (size_t)sprintf(rule + len, "/%s", p);
    }
    if (!strchr(rule, '/'))
        strcat(rule, "/");
    node->rules = need(realloc(node->rules,
                               (node->nrules + 1) * sizeof *node->rules));
    node->rules[node->nrules++] = rule;
    return true;
}

static bool parse_map(char **w, int n, struct node_config *node)
{
    static const char syntax[] = "expected: map type=<name>|uid=<n>|gid=<n>|any "
                                 "to <uid>:<gid> [groups <gid> ...] [type <name>]"
                                 ", or ... same [type <name>]";
    struct map m = { 0 };

    if (n < 3)
        return bad(syntax, NULL);
    if (strcmp(w[1], "any") == 0)
        m.by = ANY;
    else if (strncmp(w[1], "type=", 5) == 0 && w[1][5] &&
             strlen(w[1] + 5) <= QNOT_TYPE_MAX)
        m.by = BY_TYPE, m.type = need(strdup(w[1] + 5));
    else if (strncmp(w[1], "uid=", 4) == 0 && whole_number(w[1] + 4, &m.value))
        m.by = BY_UID;
    else if (strncmp(w[1], "gid=", 4) == 0 && whole_number(w[1] + 4, &m.value))
        m.by = BY_GID;
    else
        return bad(syntax, NULL);

    if (strcmp(w[n - 2], "type") == 0) {
        if (!policy_type_id(w[n - 1], &m.id.type))
            return bad("not a type of the security policy", w[n - 1]);
        m.id.typed = true;
        n -= 2;
    } else if (policy_wants_types()) {
        return bad("with a security policy this line needs a type", w[0]);
    }
    if (n == 3 && strcmp(w[2], "same") == 0) {
        m.same = true;
    } else {
        unsigned gid;
        if (strcmp(w[2], "to") != 0 || n < 4 || !user(w[3], &m.id) ||
            (n > 4 && (n == 5 || strcmp(w[4], "groups") != 0)))
            return bad(syntax, NULL);
        if (reserved(m.id.uid))
            return bad("this user is only for qnotd", w[3]);
        for (int i = 5; i < n; i++) {
            if (m.id.ngroups == NGROUPS_MAX)
                return bad("too many groups", NULL);
            if (!whole_number(w[i], &gid))
                return bad("not a group number", w[i]);
            m.id.groups[m.id.ngroups++] = (gid_t)gid;
        }
        if (m.id.uid == 0)
            g_log(0, "%s:%u: node %s can be root here", g_path, g_line, node->name);
    }
    struct map **end = &node->maps;
    while (*end)
        end = &(*end)->next;
    *end = need(malloc(sizeof m));
    **end = m;
    return true;
}

static bool parse_line(char *line, struct node_config **cur)
{
    char *w[MAX_WORDS], *save = NULL;
    int n = 0;

    line[strcspn(line, "#")] = '\0';
    for (char *p = strtok_r(line, BLANKS, &save); p; p = strtok_r(NULL, BLANKS, &save)) {
        if (n == MAX_WORDS)
            return bad("too many words", NULL);
        w[n++] = p;
    }
    if (n == 0)
        return true;
    if (strcmp(w[0], "user") == 0)
        return parse_user(w, n);
    if (strcmp(w[0], "insecure") == 0)
        return parse_insecure(n);
    if (strcmp(w[0], "tls") == 0)
        return parse_tls(w, n);
    if (strcmp(w[0], "node") == 0)
        return parse_node(w, n, cur);

    bool allow = strcmp(w[0], "allow") == 0, map = strcmp(w[0], "map") == 0;
    if (!allow && !map && strcmp(w[0], "run") != 0)
        return bad("unknown word", w[0]);
    if (!*cur)
        return bad("this line must follow a node", w[0]);
    if (allow)
        return parse_allow(w, n, *cur);
    if (map)
        return parse_map(w, n, *cur);
    if (n != 1)
        return bad("expected: run", NULL);
    (*cur)->run = true;
    return true;
}

bool config_load(const char *path, bool optional,
                 void (*log)(int level, const char *fmt, ...))
{
    struct node_config *cur = NULL;
    char *line = NULL;
    size_t size = 0;
    bool ok = true;

    g_path = path;
    g_log = log;
    FILE *f = fopen(path, "r");
    if (!f) {
        if (optional && errno == ENOENT) {
            log(1, "no %s: other nodes have no access to this one", path);
            return true;
        }
        fprintf(stderr, "qnotd: %s: %s\n", path, strerror(errno));
        return false;
    }
    while (ok && getline(&line, &size, f) != -1) {
        g_line++;
        ok = parse_line(line, &cur);
    }
    if (ok && ferror(f)) {
        fprintf(stderr, "qnotd: %s: %s\n", path, strerror(errno));
        ok = false;
    }
    free(line);
    fclose(f);
    return ok;
}

bool config_insecure(void)
{
    return g_insecure;
}

const struct tls_config *config_tls(void)
{
    return g_tls.key && g_tls.cert && g_tls.ca ? &g_tls : NULL;
}

const struct identity *config_user(void)
{
    return &g_user;
}

int config_users(int (*fn)(const struct identity *id, bool same))
{
    int rc = 0;

    for (const struct node_config *n = g_nodes; n; n = n->next)
        for (const struct map *m = n->maps; m && rc == 0; m = m->next)
            rc = fn(&m->id, m->same);
    return rc;
}

const struct node_config *config_node(const char *peer)
{
    const struct node_config *others = NULL;

    for (const struct node_config *n = g_nodes; n; n = n->next) {
        if (strcmp(n->name, peer) == 0)
            return n;
        if (strcmp(n->name, "*") == 0)
            others = n;
    }
    return others;
}

bool identity_equal(const struct identity *a, const struct identity *b)
{
    return a->uid == b->uid && a->gid == b->gid && a->typed == b->typed &&
           a->type == b->type && a->ngroups == b->ngroups &&
           memcmp(a->groups, b->groups, a->ngroups * sizeof a->groups[0]) == 0;
}

bool config_map(const struct node_config *n, const struct qnot_connect *c,
                struct identity *id)
{
    uid_t uid = (uid_t)c->uid;
    gid_t gid = (gid_t)c->gid;
    bool valid = uid > 0 && gid >= 0;

    for (unsigned i = 0; i < c->ngroups; i++)
        valid = valid && (gid_t)c->groups[i] >= 0;
    for (const struct map *m = n->maps; m; m = m->next) {
        if ((m->by == BY_UID && uid != (uid_t)m->value) ||
            (m->by == BY_GID && gid != (gid_t)m->value) ||
            (m->by == BY_TYPE && strcmp(c->type, m->type) != 0))
            continue;
        if (!m->same) {
            *id = m->id;
            return true;
        }
        /* Root only with a line that says so. Negative: not valid, and -1 would
         * mean "unchanged". */
        if (valid && !reserved(uid)) {
            *id = (struct identity){ .typed = m->id.typed, .type = m->id.type,
                                     .uid = uid, .gid = gid,
                                     .ngroups = c->ngroups };
            for (unsigned i = 0; i < c->ngroups; i++)
                id->groups[i] = (gid_t)c->groups[i];
            return true;
        }
    }
    return false;
}
