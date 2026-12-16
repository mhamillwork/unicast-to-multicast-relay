/* SPDX-License-Identifier: MIT */
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>

#include <errno.h>
#include <string.h>

#include "gp_log.h"
#include "gp_net.h"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

int gp_net_init(void)
{
	WSADATA wsa;
	int rc;

	rc = WSAStartup(MAKEWORD(2, 2), &wsa);
	if (rc != 0) {
		gp_err("WSAStartup failed: %d", rc);
		return -1;
	}
	return 0;
}

void gp_net_cleanup(void)
{
	WSACleanup();
}

bool gp_is_multicast_ipv4(struct in_addr addr)
{
	uint32_t host = ntohl(addr.s_addr);

	return (host & 0xf0000000U) == 0xe0000000U;
}

bool gp_sockaddr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr &&
	       a->sin_port == b->sin_port;
}

uint64_t gp_now_ms(void)
{
	return (uint64_t)GetTickCount64();
}

static void configure_udp_common(SOCKET s)
{
	u_long nonblock = 1;
	int buf_sz = GP_SOCK_BUF_BYTES;
	BOOL new_behavior = FALSE;
	DWORD bytes_returned = 0;

	ioctlsocket(s, FIONBIO, &nonblock);
	setsockopt(s, SOL_SOCKET, SO_RCVBUF,
		   (const char *)&buf_sz, sizeof(buf_sz));
	setsockopt(s, SOL_SOCKET, SO_SNDBUF,
		   (const char *)&buf_sz, sizeof(buf_sz));

	/*
	 * Prevent ICMP Port Unreachable (e.g. dead reflector VM) from causing
	 * WSAECONNRESET on subsequent recvfrom() calls on UDP sockets.
	 */
	WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
		 NULL, 0, &bytes_returned, NULL, NULL);
}

gp_sock_t gp_win_udp_open_bind(struct in_addr addr, uint16_t port,
			       bool reuse_addr, uint16_t *bound_port_out)
{
	struct sockaddr_in sa;
	int slen = sizeof(sa);
	BOOL one = TRUE;
	SOCKET s;

	s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET) {
		gp_err("socket(AF_INET, SOCK_DGRAM) failed: wsa=%d",
		       WSAGetLastError());
		return INVALID_SOCKET;
	}

	if (reuse_addr) {
		if (setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
			       (const char *)&one, sizeof(one)) == SOCKET_ERROR) {
			gp_err("SO_REUSEADDR failed: wsa=%d",
			       WSAGetLastError());
			goto err_close;
		}
	}

	configure_udp_common(s);

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr = addr;
	sa.sin_port = htons(port);

	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) == SOCKET_ERROR) {
		char ip_str[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &addr, ip_str, sizeof(ip_str));
		gp_err("bind(%s:%u) failed: wsa=%d", ip_str, port,
		       WSAGetLastError());
		goto err_close;
	}

	if (bound_port_out) {
		if (getsockname(s, (struct sockaddr *)&sa, &slen) ==
		    SOCKET_ERROR) {
			gp_err("getsockname failed: wsa=%d",
			       WSAGetLastError());
			goto err_close;
		}
		*bound_port_out = ntohs(sa.sin_port);
	}

	return s;

err_close:
	closesocket(s);
	return INVALID_SOCKET;
}

gp_sock_t gp_win_mcast_open_rx(struct in_addr group, uint16_t port,
			       struct in_addr iface_ip)
{
	struct in_addr any_addr;
	struct ip_mreq mreq;
	DWORD mc_loop = 1;
	SOCKET s;
	char grp_str[INET_ADDRSTRLEN];
	char if_str[INET_ADDRSTRLEN];

	/*
	 * Winsock rejects bind() to a 239.x.x.x multicast address.
	 * Bind INADDR_ANY:<port> with SO_REUSEADDR and join on iface_ip.
	 */
	any_addr.s_addr = htonl(INADDR_ANY);
	s = gp_win_udp_open_bind(any_addr, port, true, NULL);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;

	/*
	 * In Winsock, IP_MULTICAST_LOOP is a receive-side option and takes a
	 * 4-byte DWORD. Enable it so local apps on this VM reach our RX socket;
	 * our own injects are filtered by dedicated TX source port.
	 */
	if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP,
		       (const char *)&mc_loop, sizeof(mc_loop)) ==
	    SOCKET_ERROR) {
		gp_warn("IP_MULTICAST_LOOP=1 failed: wsa=%d",
			WSAGetLastError());
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr = group;
	mreq.imr_interface = iface_ip;

	if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       (const char *)&mreq, sizeof(mreq)) == SOCKET_ERROR) {
		inet_ntop(AF_INET, &group, grp_str, sizeof(grp_str));
		inet_ntop(AF_INET, &iface_ip, if_str, sizeof(if_str));
		gp_err("IP_ADD_MEMBERSHIP(%s on %s) failed: wsa=%d",
		       grp_str, if_str, WSAGetLastError());
		closesocket(s);
		return INVALID_SOCKET;
	}

	return s;
}

gp_sock_t gp_win_mcast_open_tx(struct in_addr iface_ip, uint8_t ttl,
			       uint16_t *bound_port_out)
{
	DWORD mc_ttl = ttl;
	SOCKET s;

	s = gp_win_udp_open_bind(iface_ip, 0, false, bound_port_out);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;

	if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF,
		       (const char *)&iface_ip, sizeof(iface_ip)) ==
	    SOCKET_ERROR) {
		gp_err("IP_MULTICAST_IF failed: wsa=%d", WSAGetLastError());
		goto err_close;
	}

	if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL,
		       (const char *)&mc_ttl, sizeof(mc_ttl)) == SOCKET_ERROR) {
		gp_err("IP_MULTICAST_TTL failed: wsa=%d", WSAGetLastError());
		goto err_close;
	}

	return s;

err_close:
	closesocket(s);
	return INVALID_SOCKET;
}

int gp_run_reflector(const struct gp_config *cfg)
{
	(void)cfg;
	gp_err("reflector role is supported on Linux VMs; run gateway roles "
	       "(cloud, lan, node) on Windows");
	return -1;
}

#endif /* _WIN32 */
