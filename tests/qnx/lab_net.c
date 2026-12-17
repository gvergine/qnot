/* SPDX-License-Identifier: Apache-2.0 */
/* See lab_net.h. */
#include "lab_net.h"

#include <arpa/inet.h>
#include <netinet/sctp.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define WORD       "QNOT5 "
#define WORD_SCTP  "QNOT5-SCTP "

static bool sctp(void)
{
    const char *lab = getenv("QNOT_LAB");
    return lab && strcmp(lab, "sctp") == 0;
}

int lab_socket(void)
{
    int one = 1;

    if (!sctp()) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        return fd;
    }
    struct sctp_sack_info sack = { .sack_delay = 10, .sack_freq = 2 };
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP);
    setsockopt(fd, IPPROTO_SCTP, SCTP_NODELAY, &one, sizeof one);
    setsockopt(fd, IPPROTO_SCTP, SCTP_DELAYED_SACK, &sack, sizeof sack);
    return fd;
}

bool lab_read(int fd, void *buf, size_t len)
{
    for (size_t at = 0; at < len;) {
        ssize_t n = recv(fd, (char *)buf + at, len - at, 0);
        if (n <= 0)
            return false;
        at += (size_t)n;
    }
    return true;
}

struct in_addr lab_own(void)
{
    char host[64] = "", text[INET_ADDRSTRLEN];
    struct in_addr own = { 0 };

    gethostname(host, sizeof host - 1);
    snprintf(text, sizeof text, "10.0.0.%c", host[0] ? host[strlen(host) - 1] : '1');
    inet_pton(AF_INET, text, &own);
    return own;
}

const char *lab_hello(const char *text, struct in_addr own, char *out, size_t size)
{
    char name[65], instance[65], addr[INET_ADDRSTRLEN];

    if (sctp() && sscanf(text, "%64s %64s", name, instance) == 2) {
        inet_ntop(AF_INET, &own, addr, sizeof addr);
        snprintf(out, size, "%s %s %s", name, instance, addr);
    } else {
        snprintf(out, size, "%s", text);
    }
    return out;
}

const char *lab_announcement(const char *text, struct in_addr own, char *out,
                             size_t size)
{
    char verb[16], hello[160];
    int at = 0;
    const char *rest = strncmp(text, WORD, strlen(WORD)) == 0 ? text + strlen(WORD) :
        strncmp(text, WORD_SCTP, strlen(WORD_SCTP)) == 0 ? text + strlen(WORD_SCTP) : NULL;

    if (sctp() && rest && sscanf(rest, "%15s %n", verb, &at) == 1)
        snprintf(out, size, WORD_SCTP "%s %s\n", verb,
                 lab_hello(rest + at, own, hello, sizeof hello));
    else
        snprintf(out, size, "%s%s", text, strchr(text, '\n') ? "" : "\n");
    return out;
}
