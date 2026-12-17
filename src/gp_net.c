/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <signal.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "gp_log.h"
#include "gp_net.h"

static void set_sock_bufs(int fd)
{
	int sz = GP_SOCK_BUF_BYTES;

	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) < 0)
		gp_debug("SO_RCVBUF=%d skipped: %s", sz, strerror(errno));
	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) < 0)
		gp_debug("SO_SNDBUF=%d skipped: %s", sz, strerror(errno));
}

int gp_net_init(void)
{
	return 0;
}

void gp_net_cleanup(void)
{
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
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL +
	       (uint64_t)(ts.tv_nsec / 1000000L);
}

int gp_udp_open_bind(struct in_addr addr, uint16_t port, bool reuse_addr,
		     uint16_t *bound_port_out)
{
	struct sockaddr_in sa;
	socklen_t slen = sizeof(sa);
	int fd;
	int one = 1;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		gp_err("socket(AF_INET, SOCK_DGRAM) failed: %s",
		       strerror(errno));
		return -errno;
	}

	if (reuse_addr) {
		if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
			       &one, sizeof(one)) < 0) {
			gp_err("SO_REUSEADDR failed: %s", strerror(errno));
			goto err_close;
		}
	}

	set_sock_bufs(fd);

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr = addr;
	sa.sin_port = htons(port);

	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		char ip_str[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &addr, ip_str, sizeof(ip_str));
		gp_err("bind(%s:%u) failed: %s", ip_str, port,
		       strerror(errno));
		goto err_close;
	}

	if (bound_port_out) {
		if (getsockname(fd, (struct sockaddr *)&sa, &slen) < 0) {
			gp_err("getsockname failed: %s", strerror(errno));
			goto err_close;
		}
		*bound_port_out = ntohs(sa.sin_port);
	}

	return fd;

err_close:
	{
		int saved = errno;

		close(fd);
		return -saved;
	}
}

int gp_mcast_open_rx(struct in_addr group, uint16_t port,
		     struct in_addr iface_ip, unsigned int ifindex)
{
	struct ip_mreqn mreq;
	int fd;
	char grp_str[INET_ADDRSTRLEN];
	char if_str[INET_ADDRSTRLEN];

	fd = gp_udp_open_bind(group, port, true, NULL);
	if (fd < 0)
		return fd;

	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_multiaddr = group;
	mreq.imr_address = iface_ip;
	mreq.imr_ifindex = (int)ifindex;

	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       &mreq, sizeof(mreq)) < 0) {
		int saved = errno;

		inet_ntop(AF_INET, &group, grp_str, sizeof(grp_str));
		inet_ntop(AF_INET, &iface_ip, if_str, sizeof(if_str));
		gp_err("IP_ADD_MEMBERSHIP(%s on %s ifindex=%u) failed: %s",
		       grp_str, if_str, ifindex, strerror(saved));
		close(fd);
		return -saved;
	}

	return fd;
}

int gp_mcast_open_tx(struct in_addr iface_ip, uint8_t ttl, bool loop,
		     uint16_t *bound_port_out)
{
	unsigned char mc_ttl = ttl;
	unsigned char mc_loop = loop ? 1 : 0;
	int fd;

	fd = gp_udp_open_bind(iface_ip, 0, false, bound_port_out);
	if (fd < 0)
		return fd;

	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
		       &iface_ip, sizeof(iface_ip)) < 0) {
		gp_err("IP_MULTICAST_IF failed: %s", strerror(errno));
		goto err_close;
	}

	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL,
		       &mc_ttl, sizeof(mc_ttl)) < 0) {
		gp_err("IP_MULTICAST_TTL failed: %s", strerror(errno));
		goto err_close;
	}

	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP,
		       &mc_loop, sizeof(mc_loop)) < 0) {
		gp_err("IP_MULTICAST_LOOP failed: %s", strerror(errno));
		goto err_close;
	}

	return fd;

err_close:
	{
		int saved = errno;

		close(fd);
		return -saved;
	}
}

int gp_iface_info(const char *ifname, struct in_addr *ip_out,
		  unsigned int *ifindex_out)
{
	struct ifaddrs *ifap = NULL;
	struct ifaddrs *ifa;
	unsigned int idx;
	bool found = false;
	bool has_mcast = false;
	bool is_up = false;

	if (!ifname || !ip_out || !ifindex_out)
		return -EINVAL;

	idx = if_nametoindex(ifname);
	if (idx == 0) {
		gp_err("interface '%s' not found: %s", ifname,
		       strerror(errno));
		return -ENODEV;
	}

	if (getifaddrs(&ifap) < 0) {
		gp_err("getifaddrs failed: %s", strerror(errno));
		return -errno;
	}

	for (ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		if (!ifa->ifa_name || strcmp(ifa->ifa_name, ifname) != 0)
			continue;
		if (ifa->ifa_flags & IFF_UP)
			is_up = true;
		if (ifa->ifa_flags & IFF_MULTICAST)
			has_mcast = true;
		if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
			struct sockaddr_in *sin;

			sin = (struct sockaddr_in *)ifa->ifa_addr;
			*ip_out = sin->sin_addr;
			found = true;
			break;
		}
	}

	freeifaddrs(ifap);

	if (!is_up) {
		gp_err("interface '%s' is down", ifname);
		return -ENETDOWN;
	}
	if (!has_mcast) {
		if (strcmp(ifname, "lo") == 0) {
			gp_warn("interface 'lo' lacks IFF_MULTICAST; run "
				"'ip link set lo multicast on' and "
				"'ip route replace 239.0.0.0/8 dev lo' "
				"for local apps without IP_MULTICAST_IF");
		} else {
			gp_err("interface '%s' lacks IFF_MULTICAST (run: ip link set %s multicast on)",
			       ifname, ifname);
			return -EOPNOTSUPP;
		}
	}
	if (!found) {
		gp_err("interface '%s' has no IPv4 address", ifname);
		return -EADDRNOTAVAIL;
	}

	*ifindex_out = idx;
	return 0;
}

int gp_timerfd_create_ms(uint32_t interval_ms)
{
	struct itimerspec its;
	int fd;

	fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (fd < 0) {
		gp_err("timerfd_create failed: %s", strerror(errno));
		return -errno;
	}

	memset(&its, 0, sizeof(its));
	its.it_interval.tv_sec = interval_ms / 1000U;
	its.it_interval.tv_nsec = (long)(interval_ms % 1000U) * 1000000L;
	its.it_value = its.it_interval;

	if (timerfd_settime(fd, 0, &its, NULL) < 0) {
		int saved = errno;

		gp_err("timerfd_settime failed: %s", strerror(saved));
		close(fd);
		return -saved;
	}

	return fd;
}

int gp_signalfd_create(void)
{
	sigset_t mask;
	int fd;

	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGUSR2);

	if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
		gp_err("sigprocmask failed: %s", strerror(errno));
		return -errno;
	}

	fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
	if (fd < 0) {
		gp_err("signalfd failed: %s", strerror(errno));
		return -errno;
	}

	return fd;
}
