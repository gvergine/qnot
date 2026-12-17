/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The network of the fake nodes: TCP, or SCTP if the variable QNOT_LAB is
 * "sctp". With SCTP, each HELLO lists the addresses of its node; a fake node
 * has only its first one.
 */
#ifndef LAB_NET_H
#define LAB_NET_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>

/* A socket of this protocol, with the settings of qnotd that matter here. */
int lab_socket(void);

/* Read exactly len bytes. */
bool lab_read(int fd, void *buf, size_t len);

/* The address of this node on the first link. */
struct in_addr lab_own(void);

/* "<name> <instance>" as the HELLO of the protocol, and "QNOT5 <verb> <name>
 * <instance>" as its announcement, for a node with this address. Another text
 * is only copied. Returns out. */
const char *lab_hello(const char *text, struct in_addr own, char *out, size_t size);
const char *lab_announcement(const char *text, struct in_addr own, char *out,
                             size_t size);

#endif
