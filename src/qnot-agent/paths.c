/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Compares paths with the list of the configuration.
 *
 * The list is a second barrier. The first one is that this process has only the
 * rights of its user. Symbolic links are resolved before the comparison, but
 * somebody who can change links in an allowed directory can still do that between
 * the check and the use of the path.
 */
#include "paths.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_LINKS 32

static char *const *g_rules;
static unsigned     g_count;
static bool         g_programs;
static bool         g_all;              /* the only rule is "rw/" */

void paths_start(char *const *rules, unsigned count, bool programs)
{
    g_rules = rules;
    g_count = count;
    g_programs = programs;
    g_all = count == 1 && strcmp(rules[0], "rw/") == 0;
}

/* Reads a link. Returns 0 with an empty text if the path is something else, or
 * does not exist. */
static int read_link(const char *path, char *text)
{
    ssize_t n = readlink(path, text, PATH_MAX - 1);

    text[n > 0 ? n : 0] = '\0';
    if (n >= 0)
        return 0;
    switch (errno) {
    case EINVAL:
    case ENOENT:                        /* also from devices */
    case ENOSYS:
    case ENOTSUP:
    case EBUSY:                         /* /proc */
        return 0;
    default:
        return errno;
    }
}

/* out gets path without links. Both have PATH_MAX bytes. */
static int resolve(const char *path, bool follow, char *out)
{
    char rest[PATH_MAX], link[PATH_MAX], joined[PATH_MAX];
    size_t len = 0;
    int links = 0;

    if (strlen(path) >= sizeof rest)
        return ENAMETOOLONG;
    strcpy(rest, path);
    for (char *p = rest;;) {
        p += strspn(p, "/");
        size_t n = strcspn(p, "/");
        if (n == 0)
            break;
        char *after = p + n;
        bool last = after[strspn(after, "/")] == '\0';
        if (n == 1 && p[0] == '.') {
            p = after;
            continue;
        }
        if (n == 2 && p[0] == '.' && p[1] == '.') {     /* of a link */
            while (len > 0 && out[--len] != '/')
                ;
            p = after;
            continue;
        }
        if (len + 1 + n >= PATH_MAX)
            return ENAMETOOLONG;
        out[len] = '/';
        memcpy(out + len + 1, p, n);
        out[len + 1 + n] = '\0';
        link[0] = '\0';
        if (!last || follow || *after == '/') {
            int rc = read_link(out, link);
            if (rc)
                return rc;
        }
        if (!link[0]) {
            len += 1 + n;
            p = after;
            continue;
        }
        if (++links > MAX_LINKS)
            return ELOOP;
        if (snprintf(joined, sizeof joined, "%s%s", link, after) >=
            (int)sizeof joined)
            return ENAMETOOLONG;
        if (link[0] == '/')
            len = 0;
        strcpy(rest, joined);
        p = rest;
    }
    if (len == 0)
        out[len++] = '/';
    out[len] = '\0';
    return 0;
}

/* Whether path is dir or below it. */
static bool below(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n == 1)
        return true;
    return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

int paths_check(char *path, bool follow, bool write, bool *readonly)
{
    char real[PATH_MAX], dir[PATH_MAX];
    size_t best = 0;
    bool writable = false;

    *readonly = false;
    if (g_all)
        return 0;
    int rc = resolve(path, follow, real);
    if (rc)
        return rc;
    /* The longest path that covers this one counts. */
    for (unsigned i = 0; i < g_count; i++) {
        const char *text = strchr(g_rules[i], '/');
        if (resolve(text, true, dir) != 0)
            strcpy(dir, text);
        size_t n = strlen(dir);
        if (below(real, dir) && n >= best) {
            bool w = g_rules[i][1] == 'w';
            writable = n > best ? w : writable && w;
            best = n;
        }
    }
    if (best == 0 && g_programs && strcmp(real, "/") == 0)
        best = 1;
    if (best == 0 || (write && !writable))
        return EACCES;
    *readonly = !writable;

    size_t len = strlen(path);
    bool slash = path[len - 1] == '/' && strlen(real) > 1;
    if (strlen(real) + slash >= PATH_MAX)
        return ENAMETOOLONG;
    sprintf(path, "%s%s", real, slash ? "/" : "");
    return 0;
}
