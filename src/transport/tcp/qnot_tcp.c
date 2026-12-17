/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-tcp: transport module over TCP. ip.c does the rest.
 */
#include "../ip/ip.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

static int tcp_listen(const struct addrs *own, uint16_t port)
{
    int one = 1;
    struct sockaddr_in sa = {
        .sin_family = AF_INET,
        .sin_port = port,
        .sin_addr = own->in[0],
    };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -errno;
    set_socket_flags(fd);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 16) != 0) {
        int rc = errno;
        close(fd);
        return -rc;
    }
    return fd;
}

static int tcp_connect(const struct addrs *own, const struct addrs *peer,
                       uint16_t port, int sndbuf, int ms)
{
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = port,
                              .sin_addr = peer->in[0] };
    int fd = socket(AF_INET, SOCK_STREAM, 0), rc = 0, one = 1;

    (void)own;
    if (fd < 0)
        return -errno;
    set_socket_flags(fd);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0)
        rc = errno == EINPROGRESS ? wait_connected(fd, ms) : errno;
    if (rc) {
        close(fd);
        return -rc;
    }
    fcntl(fd, F_SETFL, fl);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* The default grows to some MiB, and an urgent block would wait behind all
     * of it. */
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    return fd;
}

static void tcp_cut(int fd, bool sending)
{
    (void)sending;                      /* shutdown() wakes it */
    shutdown(fd, SHUT_RDWR);
}

const struct ip_proto ip_proto = {
    .module     = "qnot-tcp",
    .label      = "tcp",
    .word       = "QNOT5",
    .links      = 1,
    .sndbuf     = 32768,
    .sndbuf_min = 4096,
    .listen     = tcp_listen,
    .connect    = tcp_connect,
    .cut        = tcp_cut,
};

IP_TRANSPORT("tcp");
