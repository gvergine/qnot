/* SPDX-License-Identifier: Apache-2.0 */
/*
 * _IO_NOTIFY: what client.c and server.c both need to know about it.
 *
 * Conditions have two forms. A request can have the three old ones in the
 * upper bits of its flags (_NOTIFY_COND_*), and with _NOTIFY_COND_EXTEN also
 * the ones of poll() in the lower bits (_NOTIFY_CONDE_*). Here they are always
 * handled in the second form.
 *
 * A server that fires an event tells in the event which conditions are met,
 * if the event allows it: the first form is OR-ed into the value
 * (SIGEV_FLAG_UPDATEABLE), and the negative of the second form is the code
 * (SIGEV_FLAG_CODE_UPDATEABLE). poll() and select() rely on that and do not
 * ask the server again.
 */
#ifndef QNOTD_NOTIFY_H
#define QNOTD_NOTIFY_H

#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <sys/iomgr.h>
#include <sys/iomsg.h>
#include <sys/siginfo.h>

/* Reported whether they were asked for or not. */
#define NOTIFY_ALWAYS  (_NOTIFY_CONDE_ERR | _NOTIFY_CONDE_HUP | _NOTIFY_CONDE_NVAL)

static inline uint32_t notify_conditions(uint32_t flags)
{
    uint32_t c = 0;
    if (flags & _NOTIFY_COND_INPUT)
        c |= _NOTIFY_CONDE_RDNORM;
    if (flags & _NOTIFY_COND_OUTPUT)
        c |= _NOTIFY_CONDE_WRNORM;
    if (flags & _NOTIFY_COND_OBAND)
        c |= _NOTIFY_CONDE_RDBAND;
    if (flags & _NOTIFY_COND_EXTEN)
        c |= flags & _NOTIFY_DATA_MASK;
    return c;
}

/* The same conditions as flags, in the form that the request asked for. */
static inline uint32_t notify_flags(uint32_t conditions, int32_t request_flags)
{
    uint32_t f = 0;
    if (conditions & _NOTIFY_CONDE_RDNORM)
        f |= _NOTIFY_COND_INPUT;
    if (conditions & _NOTIFY_CONDE_WRNORM)
        f |= _NOTIFY_COND_OUTPUT;
    if (conditions & _NOTIFY_CONDE_RDBAND)
        f |= _NOTIFY_COND_OBAND;
    if (conditions && ((uint32_t)request_flags & _NOTIFY_COND_EXTEN))
        f |= _NOTIFY_COND_EXTEN | conditions;
    return f;
}

/* What the message asks for, without what is always reported. */
static inline uint32_t notify_wanted(const struct _io_notify *m)
{
    return notify_conditions((uint32_t)m->flags) & ~(uint32_t)NOTIFY_ALWAYS;
}

/* Does this message leave an event with the server if a condition is not
 * met? */
static inline bool notify_arms(const struct _io_notify *m)
{
    return (m->action & _NOTIFY_ACTION_MASK) != _NOTIFY_ACTION_POLL &&
           SIGEV_GET_TYPE(&m->event) != SIGEV_NONE;
}

/* Is this message of len bytes followed by the array of poll()? */
static inline bool notify_has_array(const struct _io_notify *m, size_t len)
{
    return ((uint32_t)m->flags & _NOTIFY_COND_EXTEN) && m->nfds > 0 &&
           m->fd_first >= 0 && m->fd_first < m->nfds &&
           (size_t)m->nfds <= (len - sizeof *m) / sizeof(struct pollfd);
}

#endif /* QNOTD_NOTIFY_H */
