/* SPDX-License-Identifier: MIT */
/*
 * Stubbed multicast application driver for testing group-plane on Linux
 * (lo / LAN) and Windows (KM-TEST Loopback Adapter).
 *
 * Sends periodic raw UDP payloads to a 239.x.x.x group and logs every
 * datagram received from peers (filtering its own TX source port).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define GP_CLOSE(s) closesocket(s)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define GP_CLOSE(s) close(s)
#endif

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_log.h"
#include "gp_net.h"

static volatile sig_atomic_t stop_flag;

static void on_sig(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"\n"
		"Options:\n"
		"  -g <ip>      Multicast group IP (default: 239.1.1.10)\n"
		"  -p <port>    UDP port (default: 5000)\n"
		"  -i <ip>      Local interface IP (default: 127.0.0.1)\n"
		"  -n <name>    Sender name tag (default: hostname)\n"
		"  -t <ms>      Send interval in ms (default: 1000)\n"
		"  -c <count>   Stop after sending count packets (0 = forever)\n"
		"  -r           Receive-only mode\n"
		"  -s           Send-only mode\n"
		"  -l <level>   Log level: off|error|warn|info|debug|trace\n"
		"  -h           Print this help\n",
		prog);
}

static int poll_readable(gp_sock_t sock, int timeout_ms)
{
#ifdef _WIN32
	WSAPOLLFD pfd;

	pfd.fd = sock;
	pfd.events = POLLRDNORM;
	pfd.revents = 0;
	if (WSAPoll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLRDNORM))
		return 1;
	return 0;
#else
	struct pollfd pfd;

	pfd.fd = sock;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN))
		return 1;
	return 0;
#endif
}

static gp_sock_t open_rx_sock(struct in_addr grp, uint16_t port,
			      struct in_addr iface_ip)
{
	struct sockaddr_in sa;
	struct ip_mreq mreq;
	int one = 1;
	gp_sock_t s;

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s == GP_INVALID_SOCK) {
		gp_err("rx socket failed");
		return GP_INVALID_SOCK;
	}

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
		   (const char *)&one, sizeof(one));

#ifdef _WIN32
	{
		DWORD mc_loop = 1;

		setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP,
			   (const char *)&mc_loop, sizeof(mc_loop));
	}
#endif

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
#ifdef _WIN32
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
#else
	sa.sin_addr = grp;
#endif
	sa.sin_port = htons(port);

	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		gp_err("rx bind(%u) failed", port);
		GP_CLOSE(s);
		return GP_INVALID_SOCK;
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr = grp;
	mreq.imr_interface = iface_ip;
	if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       (const char *)&mreq, sizeof(mreq)) < 0) {
		gp_err("rx IP_ADD_MEMBERSHIP failed");
		GP_CLOSE(s);
		return GP_INVALID_SOCK;
	}

	return s;
}

static gp_sock_t open_tx_sock(struct in_addr iface_ip, uint16_t *tx_port_out)
{
	struct sockaddr_in sa;
#ifdef _WIN32
	int slen = sizeof(sa);
	DWORD ttl = 1;
#else
	socklen_t slen = sizeof(sa);
	unsigned char ttl = 1;
#endif
	gp_sock_t s;

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s == GP_INVALID_SOCK) {
		gp_err("tx socket failed");
		return GP_INVALID_SOCK;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr = iface_ip;
	sa.sin_port = 0;

	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		gp_err("tx bind failed");
		GP_CLOSE(s);
		return GP_INVALID_SOCK;
	}

	if (getsockname(s, (struct sockaddr *)&sa, &slen) < 0) {
		gp_err("tx getsockname failed");
		GP_CLOSE(s);
		return GP_INVALID_SOCK;
	}
	*tx_port_out = ntohs(sa.sin_port);

	if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF,
		       (const char *)&iface_ip, sizeof(iface_ip)) < 0 ||
	    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL,
		       (const char *)&ttl, sizeof(ttl)) < 0) {
		gp_err("tx setsockopt multicast failed");
		GP_CLOSE(s);
		return GP_INVALID_SOCK;
	}

	return s;
}

int main(int argc, char **argv)
{
	const char *grp_str = "239.1.1.10";
	const char *if_str = "127.0.0.1";
	char node_name[64] = "dummy";
	uint16_t port = 5000;
	uint32_t interval_ms = 1000;
	uint64_t max_count = 0;
	bool recv_only = false;
	bool send_only = false;
	struct in_addr grp_ip;
	struct in_addr iface_ip;
	struct sockaddr_in dst;
	gp_sock_t rx_sock = GP_INVALID_SOCK;
	gp_sock_t tx_sock = GP_INVALID_SOCK;
	uint16_t tx_port = 0;
	uint64_t seq = 0;
	uint64_t rx_total = 0;
	uint64_t next_tx_ms;
	int i;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (gp_net_init() < 0)
		return EXIT_FAILURE;

	gethostname(node_name, sizeof(node_name) - 1);
	node_name[sizeof(node_name) - 1] = '\0';

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) {
			grp_str = argv[++i];
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			port = (uint16_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
			if_str = argv[++i];
		} else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
			snprintf(node_name, sizeof(node_name), "%s", argv[++i]);
		} else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
			interval_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
			max_count = strtoull(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "-r") == 0) {
			recv_only = true;
		} else if (strcmp(argv[i], "-s") == 0) {
			send_only = true;
		} else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
			enum gp_log_level lvl;

			if (gp_log_parse_level(argv[++i], &lvl) < 0) {
				gp_err("invalid log level '%s'", argv[i]);
				gp_net_cleanup();
				return EXIT_FAILURE;
			}
			gp_log_set_level(lvl);
		} else if (strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			gp_net_cleanup();
			return EXIT_SUCCESS;
		} else {
			usage(argv[0]);
			gp_net_cleanup();
			return EXIT_FAILURE;
		}
	}

	if (inet_pton(AF_INET, grp_str, &grp_ip) != 1 ||
	    !gp_is_multicast_ipv4(grp_ip) ||
	    inet_pton(AF_INET, if_str, &iface_ip) != 1 || port == 0) {
		gp_err("invalid group/interface/port arguments");
		gp_net_cleanup();
		return EXIT_FAILURE;
	}

	if (!send_only) {
		rx_sock = open_rx_sock(grp_ip, port, iface_ip);
		if (rx_sock == GP_INVALID_SOCK)
			goto out;
	}
	if (!recv_only) {
		tx_sock = open_tx_sock(iface_ip, &tx_port);
		if (tx_sock == GP_INVALID_SOCK)
			goto out;
	}

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr = grp_ip;
	dst.sin_port = htons(port);

	gp_info("mcast_dummy_driver started: node=%s group=%s:%u iface=%s "
		"tx_port=%u interval=%ums",
		node_name, grp_str, port, if_str, tx_port, interval_ms);

	next_tx_ms = gp_now_ms();

	while (!stop_flag) {
		uint64_t now = gp_now_ms();
		int wait_ms = 200;

		if (!recv_only && interval_ms > 0 && now >= next_tx_ms) {
			char payload[256];
			int plen;

			seq++;
			plen = snprintf(payload, sizeof(payload),
					"dummy node=%s seq=%llu",
					node_name, (unsigned long long)seq);
			if (plen > 0) {
				if (sendto(tx_sock, payload, plen, 0,
					   (struct sockaddr *)&dst,
					   sizeof(dst)) < 0)
					gp_warn("tx sendto failed");
				else
					gp_debug("TX seq=%llu payload=\"%s\"",
						 (unsigned long long)seq,
						 payload);
			}
			next_tx_ms = now + interval_ms;
			if (max_count > 0 && seq >= max_count)
				break;
		}

		if (!recv_only && interval_ms > 0) {
			now = gp_now_ms();
			if (next_tx_ms > now) {
				uint64_t diff = next_tx_ms - now;

				wait_ms = (diff < 200) ? (int)diff : 200;
			} else {
				wait_ms = 0;
			}
		}

		if (rx_sock != GP_INVALID_SOCK) {
			if (poll_readable(rx_sock, wait_ms) > 0) {
				char buf[2048];
				struct sockaddr_in src;
#ifdef _WIN32
				int slen = sizeof(src);
#else
				socklen_t slen = sizeof(src);
#endif
				int n;

				n = (int)recvfrom(rx_sock, buf,
						  (int)sizeof(buf) - 1, 0,
						  (struct sockaddr *)&src,
						  &slen);
				if (n >= 0) {
					char src_ip[INET_ADDRSTRLEN];

					if (tx_sock != GP_INVALID_SOCK &&
					    (iface_ip.s_addr == htonl(INADDR_ANY) ||
					     src.sin_addr.s_addr == iface_ip.s_addr) &&
					    ntohs(src.sin_port) == tx_port)
						continue;

					buf[n] = '\0';
					rx_total++;
					inet_ntop(AF_INET, &src.sin_addr,
						  src_ip, sizeof(src_ip));
					gp_info("RX #%llu from %s:%u len=%d "
						"payload=\"%s\"",
						(unsigned long long)rx_total,
						src_ip, ntohs(src.sin_port),
						n, buf);
				}
			}
		} else {
#ifdef _WIN32
			Sleep((DWORD)wait_ms);
#else
			usleep((useconds_t)wait_ms * 1000U);
#endif
		}
	}

	gp_info("mcast_dummy_driver stopped: tx=%llu rx=%llu",
		(unsigned long long)seq, (unsigned long long)rx_total);

out:
	if (tx_sock != GP_INVALID_SOCK)
		GP_CLOSE(tx_sock);
	if (rx_sock != GP_INVALID_SOCK)
		GP_CLOSE(rx_sock);
	gp_net_cleanup();
	return EXIT_SUCCESS;
}
