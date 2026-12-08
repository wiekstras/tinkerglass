// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef TG_SCREENCAST_NET_H
#define TG_SCREENCAST_NET_H

#include <netinet/in.h>
#include <stddef.h>

/* ip: the dotted address to listen on, so other interfaces do not reach the stream; NULL: all */
int net_listen(const char *ip, int port, char *err, size_t n);
int net_accept(int ls);
/* Has the Network interface kept both its identity and its listener's IPv4 address? */
int net_link_matches(int fd, const char *name, unsigned index, struct in_addr ip);
/* on all addresses: a directed broadcast reaches only a socket bound to the wildcard */
int net_discovery_open(int udp_port, char *err, size_t n);
/* Only requests on the address and interface the TCP listener serves count towards activity. */
int net_discovery_handle(int fd, int tcp_port, unsigned ifindex, struct in_addr ip);

#endif
