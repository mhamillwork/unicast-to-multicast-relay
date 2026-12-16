/* SPDX-License-Identifier: MIT */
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_net.h"
#include "gp_proto.h"

static volatile sig_atomic_t stop_flag;

static void on_sig(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s pod-send <gw_ip> <group_port> <payload>\n"
		"  %s pod-recv <gw_ip> <mem_ctrl_port> <group_port> <listen_port> [count] [timeout_ms]\n"
		"  %s mcast-send <iface_ip> <group_ip> <port> <payload>\n"
		"  %s mcast-recv <iface_ip> <group_ip> <port> [count] [timeout_ms]\n",
		prog, prog, prog, prog);
}

static int parse_u16(const char *s, uint16_t *out)
{
	char *end = NULL;
	unsigned long v = strtoul(s, &end, 10);

	if (!s || *s == '\0' || !end || *end != '\0' || v == 0 || v > 65535UL)
		return -1;
	*out = (uint16_t)v;
	return 0;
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

static int cmd_pod_send(int argc, char **argv)
{
	struct sockaddr_in dst;
	uint16_t port;
	gp_sock_t fd;
	int n;

	if (argc != 5)
		return -1;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	if (inet_pton(AF_INET, argv[2], &dst.sin_addr) != 1)
		return -1;
	if (parse_u16(argv[3], &port) < 0)
		return -1;
	dst.sin_port = htons(port);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd == GP_INVALID_SOCK) {
		perror("socket");
		return -1;
	}

	n = (int)sendto(fd, argv[4], (int)strlen(argv[4]), 0,
			(struct sockaddr *)&dst, sizeof(dst));
	GP_CLOSE(fd);
	if (n < 0) {
		perror("sendto");
		return -1;
	}
	return 0;
}

static void send_mem_ctrl(gp_sock_t fd, const struct sockaddr_in *ctrl_dst,
			  uint8_t type, uint16_t group_port,
			  uint16_t listen_port)
{
	struct gp_mem_msg msg;
	uint8_t buf[GP_MEM_MSG_LEN];

	msg.type = type;
	msg.group_port = group_port;
	msg.member_port = listen_port;
	if (gp_encode_mem(buf, sizeof(buf), &msg) > 0)
		(void)sendto(fd, (const char *)buf, (int)sizeof(buf), 0,
			     (const struct sockaddr *)ctrl_dst,
			     sizeof(*ctrl_dst));
}

static int cmd_pod_recv(int argc, char **argv)
{
	struct sockaddr_in ctrl_dst;
	struct sockaddr_in bind_sa;
	uint16_t ctrl_port;
	uint16_t group_port;
	uint16_t listen_port;
	int want_count = 1;
	int timeout_ms = 5000;
	gp_sock_t rx_fd = GP_INVALID_SOCK;
	gp_sock_t ctrl_fd = GP_INVALID_SOCK;
	int got = 0;
	int one = 1;
	uint64_t start_ms;
	uint64_t last_join_ms = 0;
	uint8_t buf[65535];

	if (argc < 6 || argc > 8)
		return -1;

	memset(&ctrl_dst, 0, sizeof(ctrl_dst));
	ctrl_dst.sin_family = AF_INET;
	if (inet_pton(AF_INET, argv[2], &ctrl_dst.sin_addr) != 1)
		return -1;
	if (parse_u16(argv[3], &ctrl_port) < 0 ||
	    parse_u16(argv[4], &group_port) < 0 ||
	    parse_u16(argv[5], &listen_port) < 0)
		return -1;
	ctrl_dst.sin_port = htons(ctrl_port);

	if (argc >= 7)
		want_count = atoi(argv[6]);
	if (argc >= 8)
		timeout_ms = atoi(argv[7]);

	rx_fd = socket(AF_INET, SOCK_DGRAM, 0);
	ctrl_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx_fd == GP_INVALID_SOCK || ctrl_fd == GP_INVALID_SOCK) {
		perror("socket");
		goto err;
	}

	setsockopt(rx_fd, SOL_SOCKET, SO_REUSEADDR,
		   (const char *)&one, sizeof(one));
	memset(&bind_sa, 0, sizeof(bind_sa));
	bind_sa.sin_family = AF_INET;
	bind_sa.sin_addr.s_addr = htonl(INADDR_ANY);
	bind_sa.sin_port = htons(listen_port);
	if (bind(rx_fd, (struct sockaddr *)&bind_sa, sizeof(bind_sa)) < 0) {
		perror("bind");
		goto err;
	}

	start_ms = gp_now_ms();
	send_mem_ctrl(ctrl_fd, &ctrl_dst, GP_MEM_JOIN, group_port, listen_port);
	last_join_ms = start_ms;

	while (!stop_flag && (want_count == 0 || got < want_count)) {
		uint64_t now = gp_now_ms();
		int rem = timeout_ms;

		if (timeout_ms > 0) {
			if ((int)(now - start_ms) >= timeout_ms)
				break;
			rem = timeout_ms - (int)(now - start_ms);
		}
		if (rem > 500 || rem <= 0)
			rem = 500;

		if (poll_readable(rx_fd, rem) > 0) {
			int n = (int)recvfrom(rx_fd, (char *)buf,
					      (int)sizeof(buf) - 1, 0,
					      NULL, NULL);
			if (n >= 0) {
				buf[n] = '\0';
				printf("%s\n", (char *)buf);
				fflush(stdout);
				got++;
			}
		}

		now = gp_now_ms();
		if (now - last_join_ms >= 900) {
			send_mem_ctrl(ctrl_fd, &ctrl_dst, GP_MEM_JOIN,
				      group_port, listen_port);
			last_join_ms = now;
		}
	}

	send_mem_ctrl(ctrl_fd, &ctrl_dst, GP_MEM_LEAVE, group_port,
		      listen_port);
	GP_CLOSE(ctrl_fd);
	GP_CLOSE(rx_fd);
	return (want_count > 0 && got < want_count) ? 1 : 0;

err:
	if (ctrl_fd != GP_INVALID_SOCK)
		GP_CLOSE(ctrl_fd);
	if (rx_fd != GP_INVALID_SOCK)
		GP_CLOSE(rx_fd);
	return -1;
}

static int cmd_mcast_send(int argc, char **argv)
{
	struct in_addr if_ip;
	struct sockaddr_in dst;
	uint16_t port;
#ifdef _WIN32
	DWORD ttl = 1;
#else
	unsigned char ttl = 1;
#endif
	gp_sock_t fd;
	int n;

	if (argc != 6)
		return -1;
	if (inet_pton(AF_INET, argv[2], &if_ip) != 1)
		return -1;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	if (inet_pton(AF_INET, argv[3], &dst.sin_addr) != 1)
		return -1;
	if (parse_u16(argv[4], &port) < 0)
		return -1;
	dst.sin_port = htons(port);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd == GP_INVALID_SOCK) {
		perror("socket");
		return -1;
	}
	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
		       (const char *)&if_ip, sizeof(if_ip)) < 0 ||
	    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL,
		       (const char *)&ttl, sizeof(ttl)) < 0) {
		perror("setsockopt");
		GP_CLOSE(fd);
		return -1;
	}

	n = (int)sendto(fd, argv[5], (int)strlen(argv[5]), 0,
			(struct sockaddr *)&dst, sizeof(dst));
	GP_CLOSE(fd);
	if (n < 0) {
		perror("sendto");
		return -1;
	}
	return 0;
}

static int cmd_mcast_recv(int argc, char **argv)
{
	struct in_addr if_ip;
	struct in_addr grp_ip;
	struct sockaddr_in bind_sa;
	struct ip_mreq mreq;
	uint16_t port;
	int want_count = 1;
	int timeout_ms = 5000;
	int one = 1;
	gp_sock_t fd;
	int got = 0;
	uint64_t start_ms;
	uint8_t buf[65535];

	if (argc < 5 || argc > 7)
		return -1;
	if (inet_pton(AF_INET, argv[2], &if_ip) != 1 ||
	    inet_pton(AF_INET, argv[3], &grp_ip) != 1 ||
	    parse_u16(argv[4], &port) < 0)
		return -1;
	if (argc >= 6)
		want_count = atoi(argv[5]);
	if (argc >= 7)
		timeout_ms = atoi(argv[6]);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd == GP_INVALID_SOCK) {
		perror("socket");
		return -1;
	}

	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
		   (const char *)&one, sizeof(one));
#ifdef _WIN32
	{
		DWORD mc_loop = 1;

		setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP,
			   (const char *)&mc_loop, sizeof(mc_loop));
	}
#endif
	memset(&bind_sa, 0, sizeof(bind_sa));
	bind_sa.sin_family = AF_INET;
#ifdef _WIN32
	bind_sa.sin_addr.s_addr = htonl(INADDR_ANY);
#else
	bind_sa.sin_addr = grp_ip;
#endif
	bind_sa.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&bind_sa, sizeof(bind_sa)) < 0) {
		perror("bind");
		GP_CLOSE(fd);
		return -1;
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr = grp_ip;
	mreq.imr_interface = if_ip;
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       (const char *)&mreq, sizeof(mreq)) < 0) {
		perror("IP_ADD_MEMBERSHIP");
		GP_CLOSE(fd);
		return -1;
	}

	start_ms = gp_now_ms();
	while (!stop_flag && (want_count == 0 || got < want_count)) {
		uint64_t now = gp_now_ms();
		int rem = timeout_ms;

		if (timeout_ms > 0) {
			if ((int)(now - start_ms) >= timeout_ms)
				break;
			rem = timeout_ms - (int)(now - start_ms);
		}

		if (poll_readable(fd, rem > 0 ? rem : 500) > 0) {
			int n = (int)recvfrom(fd, (char *)buf,
					      (int)sizeof(buf) - 1, 0,
					      NULL, NULL);
			if (n >= 0) {
				buf[n] = '\0';
				printf("%s\n", (char *)buf);
				fflush(stdout);
				got++;
			}
		}
	}

	GP_CLOSE(fd);
	return (want_count > 0 && got < want_count) ? 1 : 0;
}

int main(int argc, char **argv)
{
	int rc;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (argc < 2) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	if (gp_net_init() < 0)
		return EXIT_FAILURE;

	if (strcmp(argv[1], "pod-send") == 0) {
		rc = cmd_pod_send(argc, argv);
	} else if (strcmp(argv[1], "pod-recv") == 0) {
		rc = cmd_pod_recv(argc, argv);
	} else if (strcmp(argv[1], "mcast-send") == 0) {
		rc = cmd_mcast_send(argc, argv);
	} else if (strcmp(argv[1], "mcast-recv") == 0) {
		rc = cmd_mcast_recv(argc, argv);
	} else {
		usage(argv[0]);
		gp_net_cleanup();
		return EXIT_FAILURE;
	}

	if (rc < 0)
		usage(argv[0]);

	gp_net_cleanup();
	return (rc == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
