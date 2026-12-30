/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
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

int gp_resolve_ipv4(const char *host, struct in_addr *out)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	struct addrinfo *it;
	int rc;

	if (!host || !out || host[0] == '\0')
		return -EINVAL;

	if (inet_pton(AF_INET, host, out) == 1)
		return 0;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;

	rc = getaddrinfo(host, NULL, &hints, &res);
	if (rc != 0) {
		gp_warn("DNS resolve failed for '%s': %s",
			host, gai_strerror(rc));
		return -EHOSTUNREACH;
	}

	for (it = res; it != NULL; it = it->ai_next) {
		if (it->ai_family == AF_INET && it->ai_addr) {
			const struct sockaddr_in *sin =
				(const struct sockaddr_in *)it->ai_addr;

			*out = sin->sin_addr;
			freeaddrinfo(res);
			return 0;
		}
	}

	freeaddrinfo(res);
	return -EHOSTUNREACH;
}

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

int gp_route_src_ipv4(struct in_addr dst, struct in_addr *src_out)
{
	int fd;
	struct sockaddr_in sa;
	struct sockaddr_in local;
	socklen_t slen = sizeof(local);

	if (!src_out || dst.s_addr == 0)
		return -EINVAL;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr = dst;
	sa.sin_port = htons(GP_DEFAULT_CTRL_PORT);

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    getsockname(fd, (struct sockaddr *)&local, &slen) < 0) {
		int saved = errno;

		close(fd);
		return -saved;
	}

	close(fd);
	*src_out = local.sin_addr;
	return 0;
}

uint32_t gp_visible_src_ipv4(uint32_t src_host, struct in_addr reflector_dst)
{
	struct in_addr routed;
	uint32_t routed_host;

	if ((src_host >> 24) != 127U && src_host != 0)
		return src_host;
	if (gp_route_src_ipv4(reflector_dst, &routed) < 0)
		return src_host;
	routed_host = ntohl(routed.s_addr);
	if ((routed_host >> 24) == 127U || routed_host == 0)
		return src_host;
	return routed_host;
}

static bool load_id_file(const char *path, uint32_t *out)
{
	FILE *fp;
	unsigned long long v = 0;

	if (!path || path[0] == '\0')
		return false;
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (fscanf(fp, "%llu", &v) == 1 && v > 0 && v <= 0xffffffffULL) {
		*out = (uint32_t)v;
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

static void save_id_file(const char *path, uint32_t id)
{
	char tmp[GP_PATH_MAX + 8];
	FILE *fp;

	if (!path || path[0] == '\0')
		return;
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	fp = fopen(tmp, "w");
	if (!fp) {
		gp_warn("could not write gateway_id_file '%s': %s",
			path, strerror(errno));
		return;
	}
	fprintf(fp, "%u\n", id);
	if (fclose(fp) != 0 || rename(tmp, path) < 0) {
		gp_warn("could not persist gateway_id_file '%s': %s",
			path, strerror(errno));
		unlink(tmp);
	}
}

uint32_t gp_auto_gateway_id(const char *id_file)
{
	uint32_t id = 0;
	ssize_t n;

	if (load_id_file(id_file, &id))
		return id;

	/*
	 * Cryptographically random nonzero 32-bit instance ID (FM-08):
	 * prevents collisions between co-located daemons, hostNetwork pods,
	 * and NATed sites with overlapping RFC1918 subnets.
	 */
	n = getrandom(&id, sizeof(id), 0);
	if (n != (ssize_t)sizeof(id)) {
		int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

		if (fd >= 0) {
			n = read(fd, &id, sizeof(id));
			close(fd);
		}
	}

	if (n != (ssize_t)sizeof(id) || id == 0) {
		char hbuf[256];
		struct timespec ts;
		uint32_t h;

		memset(hbuf, 0, sizeof(hbuf));
		if (gethostname(hbuf, sizeof(hbuf) - 1) != 0)
			strcpy(hbuf, "group-plane");
		clock_gettime(CLOCK_MONOTONIC, &ts);
		h = fnv1a_32((const uint8_t *)hbuf, strlen(hbuf));
		h ^= (uint32_t)getpid() * 2654435761U;
		h ^= (uint32_t)ts.tv_nsec;
		id = (h == 0) ? 1U : h;
	}

	save_id_file(id_file, id);
	return id;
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

int gp_timerfd_set_ms(int fd, uint32_t interval_ms)
{
	struct itimerspec its;

	if (interval_ms == 0)
		interval_ms = 50U;

	memset(&its, 0, sizeof(its));
	its.it_interval.tv_sec = interval_ms / 1000U;
	its.it_interval.tv_nsec = (long)(interval_ms % 1000U) * 1000000L;
	its.it_value = its.it_interval;

	if (timerfd_settime(fd, 0, &its, NULL) < 0) {
		gp_err("timerfd_settime failed: %s", strerror(errno));
		return -errno;
	}
	return 0;
}

int gp_timerfd_create_ms(uint32_t interval_ms)
{
	int fd;
	int rc;

	fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (fd < 0) {
		gp_err("timerfd_create failed: %s", strerror(errno));
		return -errno;
	}

	rc = gp_timerfd_set_ms(fd, interval_ms);
	if (rc < 0) {
		close(fd);
		return rc;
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
	sigaddset(&mask, SIGHUP);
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

void gp_sd_notify_ready(void)
{
	const char *path = getenv("NOTIFY_SOCKET");
	struct sockaddr_un sun;
	size_t plen;
	socklen_t slen;
	int fd;

	if (!path || (path[0] != '/' && path[0] != '@'))
		return;
	plen = strlen(path);
	if (plen == 0 || plen >= sizeof(sun.sun_path))
		return;

	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	memcpy(sun.sun_path, path, plen);
	if (path[0] == '@') {
		sun.sun_path[0] = '\0';
		slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + plen);
	} else {
		slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + plen + 1);
	}

	(void)sendto(fd, "READY=1", 7, MSG_NOSIGNAL,
		     (const struct sockaddr *)&sun, slen);
	close(fd);
}
