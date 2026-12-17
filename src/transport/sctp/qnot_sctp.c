/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-sctp: transport module over SCTP, with one or two links between the
 * nodes. ip.c does the rest.
 *
 * Each connection knows all addresses of both nodes. SCTP sends on the first
 * link. When a packet is not acknowledged in time, it sends it again on the
 * other link, and stays there until the first one answers again.
 *
 * Option, besides those of ip.c:
 *   rto=<ms>    shortest time after which a packet is sent again (default 100)
 */
#include "../ip/ip.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/sctp.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define RTO_MS        100
#define RTO_MIN_MS    20                /* above the delay of SCTP_DELAYED_SACK */
#define RTO_MAX_MS    1000
#define SACK_MS       10
#define CLOCK_MS      3000              /* longest wait for the clock of io-sock */
#define HEARTBEAT_MS  1000              /* on a link without traffic */

static uint32_t g_rto = RTO_MS;
static uint16_t g_retries;

static bool sctp_options(const struct qnot_host *host, const char *opts)
{
    char val[12], *end;
    unsigned long rto = RTO_MS;

    if (opts && opt_get(opts, "rto", val, sizeof val)) {
        rto = strtoul(val, &end, 10);
        if (*end || rto < RTO_MIN_MS || rto > RTO_MAX_MS)
            return false;
    }
    g_rto = (uint32_t)rto;
    /* ip.c ends the session of a silent node after lost_ms. SCTP must not give
     * up before that: both links may fail for a moment. Each link counts. */
    uint64_t retries = LINKS_MAX * (host->lost_ms / rto + 10);
    g_retries = retries < 1000 ? (uint16_t)retries : 1000;
    return true;
}

static bool set(int fd, int option, const void *value, socklen_t len)
{
    return setsockopt(fd, IPPROTO_SCTP, option, value, len) == 0;
}

/* A socket with the settings of both directions. Accepted ones inherit them. */
static int sctp_socket(void)
{
    const struct sockaddr_in any = { .sin_len = sizeof any, .sin_family = AF_INET };
    struct sctp_rtoinfo rto = { .srto_initial = g_rto, .srto_min = g_rto,
                                .srto_max = 4 * g_rto };
    struct sctp_assocparams assoc = { .sasoc_asocmaxrxt = g_retries };
    struct sctp_paddrparams path = { .spp_hbinterval = HEARTBEAT_MS,
                                     .spp_flags = SPP_HB_ENABLE,
                                     .spp_pathmaxrxt = g_retries };
    /* To the other link after the first timeout. 65535: no other limit. */
    struct sctp_paddrthlds limits = { .spt_pathmaxrxt = g_retries,
                                      .spt_pathpfthld = 0,
                                      .spt_pathcpthld = 65535 };
    /* The default delay of 200 ms is longer than rto. */
    struct sctp_sack_info sack = { .sack_delay = SACK_MS, .sack_freq = 2 };
    /* close() ends the connection at once, also if qnotd crashes. Else one to a
     * dead node would keep the port for a long time. */
    struct linger linger = { .l_onoff = 1, .l_linger = 0 };
    int one = 1, fd = socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP);

    if (fd < 0)
        return -errno;
    set_socket_flags(fd);
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof linger);
    *(struct sockaddr_in *)&path.spp_address = any;
    *(struct sockaddr_in *)&limits.spt_address = any;
    if (!set(fd, SCTP_NODELAY, &one, sizeof one) ||
        !set(fd, SCTP_RTOINFO, &rto, sizeof rto) ||
        !set(fd, SCTP_ASSOCINFO, &assoc, sizeof assoc) ||
        !set(fd, SCTP_PEER_ADDR_PARAMS, &path, sizeof path) ||
        !set(fd, SCTP_PEER_ADDR_THLDS, &limits, sizeof limits) ||
        !set(fd, SCTP_DELAYED_SACK, &sack, sizeof sack)) {
        int rc = errno;
        close(fd);
        return -rc;
    }
    return fd;
}

static void sockaddrs(const struct addrs *a, uint16_t port, struct sockaddr_in *sa)
{
    for (int i = 0; i < a->n; i++)
        sa[i] = (struct sockaddr_in){ .sin_len = sizeof sa[i], .sin_family = AF_INET,
                                      .sin_port = port, .sin_addr = a->in[i] };
}

/*
 * Wait until the clock of the network stack runs before the first association:
 * the timers of SCTP depend on it. The age of a TCP socket shows the clock.
 */
static void wait_for_clock(void)
{
    struct tcp_info info = { .tcpi_last_data_recv = 0 };
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    for (int ms = 0; fd >= 0 && ms < CLOCK_MS; ms += 10) {
        socklen_t len = sizeof info;
        poll(NULL, 0, 10);
        if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) != 0 ||
            info.tcpi_last_data_recv > 0)
            break;
    }
    poll(NULL, 0, 20);                  /* for the timers that end now */
    if (fd >= 0)
        close(fd);
}

static int sctp_listen(const struct addrs *own, uint16_t port)
{
    struct sockaddr_in sa[LINKS_MAX];
    int one = 1;

    wait_for_clock();
    int fd = sctp_socket();
    if (fd < 0)
        return fd;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddrs(own, port, sa);
    if (sctp_bindx(fd, (struct sockaddr *)sa, own->n, SCTP_BINDX_ADD_ADDR) != 0 ||
        listen(fd, 16) != 0) {
        int rc = errno;
        close(fd);
        return -rc;
    }
    return fd;
}

static int sctp_connect(const struct addrs *own, const struct addrs *peer,
                        uint16_t port, int sndbuf, int ms)
{
    struct sockaddr_in from[LINKS_MAX], to[LINKS_MAX];
    int rc = 0, fd = sctp_socket();

    if (fd < 0)
        return fd;
    sockaddrs(own, 0, from);
    sockaddrs(peer, port, to);
    /* An urgent block waits behind all that is in the buffer. */
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (sctp_bindx(fd, (struct sockaddr *)from, own->n, SCTP_BINDX_ADD_ADDR) != 0)
        rc = errno;
    else if (sctp_connectx(fd, (struct sockaddr *)to, peer->n, NULL) != 0)
        rc = errno == EINPROGRESS ? wait_connected(fd, ms) : errno;
    if (rc) {
        close(fd);
        return -rc;
    }
    fcntl(fd, F_SETFL, fl);
    return fd;
}

/* shutdown() does not wake a thread that waits in send(). An abort does, but
 * drops what is on its way, for example why the other node was refused. */
static void sctp_cut(int fd, bool sending)
{
    struct sctp_sndrcvinfo info = { .sinfo_flags = SCTP_ABORT };

    if (!sending)
        shutdown(fd, SHUT_RDWR);
    else
        (void)sctp_send(fd, NULL, 0, &info, MSG_NOSIGNAL);
}

const struct ip_proto ip_proto = {
    .module     = "qnot-sctp",
    .label      = "sctp",
    .word       = "QNOT5-SCTP",
    .links      = LINKS_MAX,
    .sndbuf     = 36864,                /* two blocks with their headers */
    .sndbuf_min = QNOT_BLOCK_MAX + 8,   /* SCTP takes a whole frame or nothing */
    .options    = sctp_options,
    .listen     = sctp_listen,
    .connect    = sctp_connect,
    .cut        = sctp_cut,
};

IP_TRANSPORT("sctp");
