/* SPDX-License-Identifier: MIT */
#ifndef GP_NET_H
#define GP_NET_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET gp_sock_t;
#define GP_INVALID_SOCK INVALID_SOCKET
#else
#include <netinet/in.h>
typedef int gp_sock_t;
#define GP_INVALID_SOCK (-1)
#endif

#include <stdbool.h>
#include <stdint.h>

#include "gp_config.h"

#define GP_SOCK_BUF_BYTES	(4 * 1024 * 1024)

int gp_net_init(void);
void gp_net_cleanup(void);

#ifdef _WIN32
gp_sock_t gp_win_udp_open_bind(struct in_addr addr, uint16_t port,
			       bool reuse_addr, uint16_t *bound_port_out);
gp_sock_t gp_win_mcast_open_rx(struct in_addr group, uint16_t port,
			       struct in_addr iface_ip);
gp_sock_t gp_win_mcast_open_tx(struct in_addr iface_ip, uint8_t ttl,
			       uint16_t *bound_port_out);
void gp_win_request_stop(void);
#else
int gp_udp_open_bind(struct in_addr addr, uint16_t port, bool reuse_addr,
		     uint16_t *bound_port_out);
int gp_mcast_open_rx(struct in_addr group, uint16_t port,
		     struct in_addr iface_ip, unsigned int ifindex);
int gp_mcast_open_tx(struct in_addr iface_ip, uint8_t ttl, bool loop,
		     uint16_t *bound_port_out);

int gp_iface_info(const char *ifname, struct in_addr *ip_out,
		  unsigned int *ifindex_out);

int gp_timerfd_create_ms(uint32_t interval_ms);
int gp_signalfd_create(void);
#endif

uint64_t gp_now_ms(void);
bool gp_is_multicast_ipv4(struct in_addr addr);
bool gp_sockaddr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b);

/* Role entry points */
int gp_run_reflector(const struct gp_config *cfg);
int gp_run_gateway(const struct gp_config *cfg);

#endif /* GP_NET_H */
