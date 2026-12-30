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

int gp_resolve_ipv4(const char *host, struct in_addr *out);
int gp_route_src_ipv4(struct in_addr dst, struct in_addr *src_out);
/* Loopback sources are martians on a remote gp0; substitute a routable IP. */
uint32_t gp_visible_src_ipv4(uint32_t src_host, struct in_addr reflector_dst);
uint32_t gp_auto_gateway_id(const char *id_file);

#ifdef _WIN32
gp_sock_t gp_win_udp_open_bind(struct in_addr addr, uint16_t port,
			       bool reuse_addr, uint16_t *bound_port_out);
gp_sock_t gp_win_mcast_open_rx(struct in_addr group, uint16_t port,
			       struct in_addr iface_ip);
gp_sock_t gp_win_mcast_open_tx(struct in_addr iface_ip, uint8_t ttl,
			       uint16_t *bound_port_out);
void gp_win_request_stop(void);
void gp_win_request_reload(void);
bool gp_win_consume_reload(void);
bool gp_win_is_stopping(void);
void gp_win_reset_signals(void);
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
int gp_timerfd_set_ms(int fd, uint32_t interval_ms);
int gp_signalfd_create(void);
void gp_sd_notify_ready(void);
#endif

uint64_t gp_now_ms(void);
bool gp_is_multicast_ipv4(struct in_addr addr);
bool gp_sockaddr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b);

/* Role entry points */
int gp_run_reflector(struct gp_config *cfg);
int gp_run_gateway(struct gp_config *cfg);
int gp_run_tun(struct gp_config *cfg);
int gp_run_bridge(struct gp_config *cfg);

#endif /* GP_NET_H */
