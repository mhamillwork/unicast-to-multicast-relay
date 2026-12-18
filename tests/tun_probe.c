/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static uint32_t fnv1a_32(const uint8_t *data, size_t len)
{
	uint32_t h = 2166136261U;
	size_t i;

	for (i = 0; i < len; i++) {
		h ^= data[i];
		h *= 16777619U;
	}
	return h;
}

static int cmd_check_iface(const char *ifname)
{
	struct ifreq ifr;
	int fd;
	int flags;
	int mtu;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		perror("SIOCGIFFLAGS");
		close(fd);
		return 1;
	}
	flags = ifr.ifr_flags;

	if (ioctl(fd, SIOCGIFMTU, &ifr) < 0) {
		perror("SIOCGIFMTU");
		close(fd);
		return 1;
	}
	mtu = ifr.ifr_mtu;
	close(fd);

	printf("IFACE %s mtu=%d up=%d loopback=%d multicast=%d\n",
	       ifname, mtu,
	       (flags & IFF_UP) ? 1 : 0,
	       (flags & IFF_LOOPBACK) ? 1 : 0,
	       (flags & IFF_MULTICAST) ? 1 : 0);
	fflush(stdout);
	return ((flags & IFF_UP) && !(flags & IFF_LOOPBACK) &&
		(flags & IFF_MULTICAST)) ? 0 : 1;
}

static int cmd_recv(int argc, char **argv)
{
	const char *mcast_str;
	uint16_t port;
	const char *bind_mode;
	int reuse;
	int timeout_ms;
	const char *reply_tag = NULL;
	int fd;
	struct sockaddr_in sa;
	struct ip_mreq mreq;
	struct pollfd pfd;
	uint8_t buf[65536];
	struct sockaddr_in src;
	socklen_t slen = sizeof(src);
	ssize_t n;
	char src_ip[INET_ADDRSTRLEN];
	char head[33];
	size_t hlen;
	int pr;

	if (argc < 7) {
		fprintf(stderr,
			"usage: tun-probe recv <mcast_ip> <port> <any|mcast> <reuse 0|1> <timeout_ms> [reply_tag]\n");
		return 2;
	}
	mcast_str = argv[2];
	port = (uint16_t)atoi(argv[3]);
	bind_mode = argv[4];
	reuse = atoi(argv[5]);
	timeout_ms = atoi(argv[6]);
	if (argc >= 8)
		reply_tag = argv[7];

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	if (reuse) {
		int one = 1;

		if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
			       &one, sizeof(one)) < 0) {
			perror("SO_REUSEADDR");
			close(fd);
			return 1;
		}
	}

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (strcmp(bind_mode, "mcast") == 0) {
		if (inet_pton(AF_INET, mcast_str, &sa.sin_addr) != 1) {
			fprintf(stderr, "bad mcast ip\n");
			close(fd);
			return 1;
		}
	} else {
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
	}

	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		close(fd);
		return 1;
	}

	memset(&mreq, 0, sizeof(mreq));
	if (inet_pton(AF_INET, mcast_str, &mreq.imr_multiaddr) != 1) {
		fprintf(stderr, "bad mcast ip\n");
		close(fd);
		return 1;
	}
	mreq.imr_interface.s_addr = htonl(INADDR_ANY);
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       &mreq, sizeof(mreq)) < 0) {
		perror("IP_ADD_MEMBERSHIP");
		close(fd);
		return 1;
	}

	printf("READY\n");
	fflush(stdout);

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	pr = poll(&pfd, 1, timeout_ms);
	if (pr <= 0) {
		fprintf(stderr, "TIMEOUT\n");
		close(fd);
		return 1;
	}

	n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &slen);
	if (n < 0) {
		perror("recvfrom");
		close(fd);
		return 1;
	}

	inet_ntop(AF_INET, &src.sin_addr, src_ip, sizeof(src_ip));
	hlen = ((size_t)n < 32U) ? (size_t)n : 32U;
	memcpy(head, buf, hlen);
	head[hlen] = '\0';

	printf("RX src=%s:%u len=%zd hash=%08x head=%s\n",
	       src_ip, ntohs(src.sin_port), n,
	       fnv1a_32(buf, (size_t)n), head);
	fflush(stdout);

	if (reply_tag) {
		if (sendto(fd, reply_tag, strlen(reply_tag), 0,
			   (struct sockaddr *)&src, sizeof(src)) < 0) {
			perror("reply sendto");
			close(fd);
			return 1;
		}
		printf("REPLY_TX dst=%s:%u payload=%s\n",
		       src_ip, ntohs(src.sin_port), reply_tag);
		fflush(stdout);
	}

	close(fd);
	return 0;
}

static int cmd_send(int argc, char **argv)
{
	const char *mcast_str;
	uint16_t port;
	size_t payload_len;
	const char *tag;
	int wait_reply_ms = 0;
	int fd;
	struct sockaddr_in dst;
	uint8_t *buf;
	size_t i;
	size_t tlen;

	if (argc < 6) {
		fprintf(stderr,
			"usage: tun-probe send <mcast_ip> <port> <len> <tag> [wait_reply_ms]\n");
		return 2;
	}
	mcast_str = argv[2];
	port = (uint16_t)atoi(argv[3]);
	payload_len = (size_t)atoi(argv[4]);
	tag = argv[5];
	if (argc >= 7)
		wait_reply_ms = atoi(argv[6]);
	if (payload_len == 0 || payload_len > 60000U) {
		fprintf(stderr, "invalid payload_len\n");
		return 2;
	}

	buf = malloc(payload_len);
	if (!buf)
		return 1;
	for (i = 0; i < payload_len; i++)
		buf[i] = (uint8_t)('A' + (i % 26U));
	tlen = strlen(tag);
	if (tlen > payload_len)
		tlen = payload_len;
	memcpy(buf, tag, tlen);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		free(buf);
		return 1;
	}

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(port);
	if (inet_pton(AF_INET, mcast_str, &dst.sin_addr) != 1) {
		fprintf(stderr, "bad mcast ip\n");
		close(fd);
		free(buf);
		return 1;
	}

	if (sendto(fd, buf, payload_len, 0,
		   (struct sockaddr *)&dst, sizeof(dst)) < 0) {
		perror("sendto");
		close(fd);
		free(buf);
		return 1;
	}

	printf("TX dst=%s:%u len=%zu hash=%08x\n",
	       mcast_str, port, payload_len, fnv1a_32(buf, payload_len));
	fflush(stdout);
	free(buf);

	if (wait_reply_ms > 0) {
		struct pollfd pfd;
		uint8_t rbuf[512];
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);
		char src_ip[INET_ADDRSTRLEN];
		ssize_t rn;
		int pr;

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		pr = poll(&pfd, 1, wait_reply_ms);
		if (pr <= 0) {
			fprintf(stderr, "REPLY_TIMEOUT\n");
			close(fd);
			return 1;
		}
		rn = recvfrom(fd, rbuf, sizeof(rbuf) - 1, 0,
			      (struct sockaddr *)&src, &slen);
		if (rn < 0) {
			perror("reply recvfrom");
			close(fd);
			return 1;
		}
		rbuf[rn] = '\0';
		inet_ntop(AF_INET, &src.sin_addr, src_ip, sizeof(src_ip));
		printf("REPLY_RX src=%s:%u payload=%s\n",
		       src_ip, ntohs(src.sin_port), (char *)rbuf);
		fflush(stdout);
	}

	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: tun-probe <check-iface|recv|send> ...\n");
		return 2;
	}
	if (strcmp(argv[1], "check-iface") == 0 && argc >= 3)
		return cmd_check_iface(argv[2]);
	if (strcmp(argv[1], "recv") == 0)
		return cmd_recv(argc, argv);
	if (strcmp(argv[1], "send") == 0)
		return cmd_send(argc, argv);
	fprintf(stderr, "unknown subcommand '%s'\n", argv[1]);
	return 2;
}
