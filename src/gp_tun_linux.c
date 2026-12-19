/* SPDX-License-Identifier: MIT */
#ifndef _WIN32

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/route.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_igmp.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define TUN_MAX_EVENTS		16
#define TUN_MAX_DRAIN		256
#define TUN_PKT_BUF_SIZE	(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)

struct mcast_cidr {
	uint32_t net_host;
	uint32_t mask_host;
};

/*
 * Exact minimal CIDR decomposition of 224.0.1.0 - 239.255.255.255
 * (all IPv4 multicast excluding 224.0.0.0/24 link-local control).
 */
static const struct mcast_cidr non_linklocal_mcast_cidrs[] = {
	{ 0xe0000100U, 0xffffff00U }, /* 224.0.1.0/24 */
	{ 0xe0000200U, 0xfffffe00U }, /* 224.0.2.0/23 */
	{ 0xe0000400U, 0xfffffc00U }, /* 224.0.4.0/22 */
	{ 0xe0000800U, 0xfffff800U }, /* 224.0.8.0/21 */
	{ 0xe0001000U, 0xfffff000U }, /* 224.0.16.0/20 */
	{ 0xe0002000U, 0xffffe000U }, /* 224.0.32.0/19 */
	{ 0xe0004000U, 0xffffc000U }, /* 224.0.64.0/18 */
	{ 0xe0008000U, 0xffff8000U }, /* 224.0.128.0/17 */
	{ 0xe0010000U, 0xffff0000U }, /* 224.1.0.0/16 */
	{ 0xe0020000U, 0xfffe0000U }, /* 224.2.0.0/15 */
	{ 0xe0040000U, 0xfffc0000U }, /* 224.4.0.0/14 */
	{ 0xe0080000U, 0xfff80000U }, /* 224.8.0.0/13 */
	{ 0xe0100000U, 0xfff00000U }, /* 224.16.0.0/12 */
	{ 0xe0200000U, 0xffe00000U }, /* 224.32.0.0/11 */
	{ 0xe0400000U, 0xffc00000U }, /* 224.64.0.0/10 */
	{ 0xe0800000U, 0xff800000U }, /* 224.128.0.0/9 */
	{ 0xe1000000U, 0xff000000U }, /* 225.0.0.0/8 */
	{ 0xe2000000U, 0xfe000000U }, /* 226.0.0.0/7 */
	{ 0xe4000000U, 0xfc000000U }, /* 228.0.0.0/6 */
	{ 0xe8000000U, 0xf8000000U }, /* 232.0.0.0/5 */
};

struct tun_stats {
	uint64_t tun_rx_pkts;
	uint64_t tun_tx_pkts;
	uint64_t igmp_rx_pkts;
	uint64_t igmp_queries_tx;
	uint64_t igw_rx_pkts;
	uint64_t igw_tx_pkts;
	uint64_t loop_drops;
	uint64_t bad_src_drops;
	uint64_t bad_cluster_drops;
	uint64_t oversize_drops;
	uint64_t non_ipv4_drops;
	uint64_t tx_errors;
	uint64_t failovers;
};

struct tun_ctx {
	struct gp_config	*cfg;
	int			epfd;
	int			tun_fd;
	int			igw_data_fd;
	int			igw_ctrl_fd;
	int			hb_timer_fd;
	int			igmp_timer_fd;
	int			sig_fd;

	uint32_t		gateway_id;
	uint16_t		igw_data_port;
	struct in_addr		tun_ip;
	uint32_t		querier_ip_host;
	char			tun_name[IFNAMSIZ];

	bool			ref_resolved[2];
	struct sockaddr_in	ref_data_addr[2];
	struct sockaddr_in	ref_ctrl_addr[2];
	bool			ref_learned_data[2];
	struct sockaddr_in	ref_learned_data_addr[2];
	int			active_ref;
	uint32_t		hb_seq;
	bool			hb_inflight;
	uint32_t		missed_acks;

	struct gp_igmp_table	igmp;
	struct tun_stats	stats;

	uint8_t			rx_buf[TUN_PKT_BUF_SIZE];
	uint8_t			frame_buf[TUN_PKT_BUF_SIZE];
};

static uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static int read_sysctl_int(const char *path, int *val_out)
{
	FILE *fp = fopen(path, "r");
	int v = 0;

	if (!fp)
		return -errno;
	if (fscanf(fp, "%d", &v) != 1) {
		fclose(fp);
		return -EINVAL;
	}
	fclose(fp);
	*val_out = v;
	return 0;
}

static int write_sysctl_int(const char *path, int val)
{
	FILE *fp = fopen(path, "w");

	if (!fp)
		return -errno;
	fprintf(fp, "%d\n", val);
	if (fclose(fp) != 0)
		return -errno;
	return 0;
}

static void check_and_relax_rp_filter(const char *ifname)
{
	char path[128];
	int if_val = -1;
	int all_val = -1;

	snprintf(path, sizeof(path),
		 "/proc/sys/net/ipv4/conf/%s/rp_filter", ifname);
	if (write_sysctl_int(path, 0) < 0) {
		if (read_sysctl_int(path, &if_val) == 0 && if_val == 1) {
			gp_warn("strict rp_filter=1 on '%s' will drop remote "
				"multicast packets; set %s=0 or 2",
				ifname, path);
		}
	} else {
		if_val = 0;
	}

	if (read_sysctl_int("/proc/sys/net/ipv4/conf/all/rp_filter",
			    &all_val) == 0 && all_val == 1) {
		if (write_sysctl_int("/proc/sys/net/ipv4/conf/all/rp_filter",
				     2) == 0) {
			gp_info("relaxed net.ipv4.conf.all.rp_filter from 1 to 2 "
				"(loose) for L3 TUN '%s'", ifname);
		} else {
			gp_warn("net.ipv4.conf.all.rp_filter=1 overrides '%s' "
				"and will drop injected remote multicast packets; "
				"run 'sysctl -w net.ipv4.conf.all.rp_filter=2'",
				ifname);
		}
	}
}

static struct in_addr pick_auto_tun_ip(const struct tun_ctx *ctx)
{
	struct in_addr ip;

	if (ctx->cfg->has_tun_addr)
		return ctx->cfg->tun_addr;

	/* Prefer primary outbound IPv4 toward the reflector so remote apps see real host/pod IP */
	if (ctx->ref_resolved[0] &&
	    gp_route_src_ipv4(ctx->ref_data_addr[0].sin_addr, &ip) == 0 &&
	    ip.s_addr != 0 && ntohl(ip.s_addr) != INADDR_LOOPBACK)
		return ip;

	/* Fallback: first UP non-loopback IPv4 interface address */
	{
		struct ifaddrs *ifap = NULL;
		struct ifaddrs *ifa;

		if (getifaddrs(&ifap) == 0) {
			for (ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
				if (!ifa->ifa_addr ||
				    ifa->ifa_addr->sa_family != AF_INET)
					continue;
				if (!(ifa->ifa_flags & IFF_UP) ||
				    (ifa->ifa_flags & IFF_LOOPBACK))
					continue;
				ip = ((const struct sockaddr_in *)
				      ifa->ifa_addr)->sin_addr;
				if (ip.s_addr != 0 &&
				    ntohl(ip.s_addr) != INADDR_LOOPBACK) {
					freeifaddrs(ifap);
					return ip;
				}
			}
			freeifaddrs(ifap);
		}
	}

	/* Final fallback: RFC 2544 benchmark IP */
	ip.s_addr = htonl(0xc6120001U); /* 198.18.0.1 */
	return ip;
}

static int setup_tun_device(struct tun_ctx *ctx)
{
	struct ifreq ifr;
	int fd;
	int ioctl_fd = -1;
	struct sockaddr_in *sin;
	size_t i;
	int ret = 0;

	fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		gp_err("open(/dev/net/tun) failed: %s "
		       "(ensure /dev/net/tun is mounted and CAP_NET_ADMIN is granted)",
		       strerror(errno));
		return ret;
	}

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->cfg->tun_iface);
	if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
		ret = -errno;
		gp_err("ioctl(TUNSETIFF, '%s') failed: %s",
		       ctx->cfg->tun_iface, strerror(errno));
		close(fd);
		return ret;
	}
	snprintf(ctx->tun_name, sizeof(ctx->tun_name), "%s", ifr.ifr_name);

	/*
	 * Persist the TUN netdev across daemon restarts/upgrades so its
	 * ifindex, IPv4 address, routes, and running applications'
	 * IP_ADD_MEMBERSHIP subscriptions survive systemctl restart.
	 */
	if (ioctl(fd, TUNSETPERSIST, 1) < 0) {
		gp_warn("ioctl(TUNSETPERSIST, '%s') failed: %s",
			ctx->tun_name, strerror(errno));
	}

	ioctl_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (ioctl_fd < 0) {
		ret = -errno;
		gp_err("ioctl socket failed: %s", strerror(errno));
		goto err_close;
	}

	/* Set MTU = max_payload (default 1350) for fragmentation-free GPD3 */
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->tun_name);
	ifr.ifr_mtu = (int)ctx->cfg->max_payload;
	if (ioctl(ioctl_fd, SIOCSIFMTU, &ifr) < 0) {
		ret = -errno;
		gp_err("SIOCSIFMTU(%s, %u) failed: %s",
		       ctx->tun_name, ctx->cfg->max_payload, strerror(errno));
		goto err_close;
	}

	/* Assign IPv4 /32 address only if unset or changed (preserves existing
	 * routes and apps' IP_ADD_MEMBERSHIP across persistent TUN restarts). */
	ctx->tun_ip = pick_auto_tun_ip(ctx);
	{
		bool need_addr = true;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->tun_name);
		if (ioctl(ioctl_fd, SIOCGIFADDR, &ifr) == 0) {
			sin = (struct sockaddr_in *)&ifr.ifr_addr;
			if (sin->sin_family == AF_INET &&
			    sin->sin_addr.s_addr == ctx->tun_ip.s_addr) {
				memset(&ifr, 0, sizeof(ifr));
				snprintf(ifr.ifr_name, sizeof(ifr.ifr_name),
					 "%s", ctx->tun_name);
				if (ioctl(ioctl_fd, SIOCGIFNETMASK, &ifr) == 0) {
					sin = (struct sockaddr_in *)&ifr.ifr_netmask;
					if (sin->sin_addr.s_addr == htonl(0xffffffffU))
						need_addr = false;
				}
			}
		}

		if (need_addr) {
			memset(&ifr, 0, sizeof(ifr));
			snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s",
				 ctx->tun_name);
			sin = (struct sockaddr_in *)&ifr.ifr_addr;
			sin->sin_family = AF_INET;
			sin->sin_addr = ctx->tun_ip;
			if (ioctl(ioctl_fd, SIOCSIFADDR, &ifr) < 0) {
				ret = -errno;
				gp_err("SIOCSIFADDR(%s) failed: %s",
				       ctx->tun_name, strerror(errno));
				goto err_close;
			}

			memset(&ifr, 0, sizeof(ifr));
			snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s",
				 ctx->tun_name);
			sin = (struct sockaddr_in *)&ifr.ifr_netmask;
			sin->sin_family = AF_INET;
			sin->sin_addr.s_addr = htonl(0xffffffffU);
			if (ioctl(ioctl_fd, SIOCSIFNETMASK, &ifr) < 0) {
				ret = -errno;
				gp_err("SIOCSIFNETMASK(%s) failed: %s",
				       ctx->tun_name, strerror(errno));
				goto err_close;
			}
		}
	}

	/* Bring interface UP with IFF_MULTICAST (and NOT IFF_LOOPBACK) */
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->tun_name);
	if (ioctl(ioctl_fd, SIOCGIFFLAGS, &ifr) < 0) {
		ret = -errno;
		gp_err("SIOCGIFFLAGS(%s) failed: %s",
		       ctx->tun_name, strerror(errno));
		goto err_close;
	}
	ifr.ifr_flags |= (IFF_UP | IFF_RUNNING | IFF_MULTICAST);
	if (ioctl(ioctl_fd, SIOCSIFFLAGS, &ifr) < 0) {
		ret = -errno;
		gp_err("SIOCSIFFLAGS(%s, UP|MULTICAST) failed: %s",
		       ctx->tun_name, strerror(errno));
		goto err_close;
	}

	/* Route 224.0.1.0 - 239.255.255.255 to gp0 (preserving 224.0.0.0/24) */
	for (i = 0; i < sizeof(non_linklocal_mcast_cidrs) /
			sizeof(non_linklocal_mcast_cidrs[0]); i++) {
		struct rtentry rt;
		struct sockaddr_in *dst;
		struct sockaddr_in *mask;

		memset(&rt, 0, sizeof(rt));
		dst = (struct sockaddr_in *)&rt.rt_dst;
		dst->sin_family = AF_INET;
		dst->sin_addr.s_addr = htonl(non_linklocal_mcast_cidrs[i].net_host);
		mask = (struct sockaddr_in *)&rt.rt_genmask;
		mask->sin_family = AF_INET;
		mask->sin_addr.s_addr = htonl(non_linklocal_mcast_cidrs[i].mask_host);
		rt.rt_dev = ctx->tun_name;
		rt.rt_flags = RTF_UP;

		if (ioctl(ioctl_fd, SIOCADDRT, &rt) < 0 && errno != EEXIST) {
			gp_warn("SIOCADDRT(%08x/%08x dev %s) failed: %s",
				non_linklocal_mcast_cidrs[i].net_host,
				non_linklocal_mcast_cidrs[i].mask_host,
				ctx->tun_name, strerror(errno));
		}
	}

	close(ioctl_fd);
	check_and_relax_rp_filter(ctx->tun_name);

	/*
	 * Choose a non-local querier IP in the same /24 as tun_ip so
	 * synthetic IGMPv2 General Queries pass both rp_filter=0 and
	 * loose rp_filter=2 without triggering RTN_LOCAL martian drops.
	 */
	{
		uint32_t th = ntohl(ctx->tun_ip.s_addr);
		uint32_t last = ((th & 0xffU) == 254U) ? 253U : 254U;

		ctx->querier_ip_host = (th & 0xffffff00U) | last;
	}

	ctx->tun_fd = fd;
	return 0;

err_close:
	if (ioctl_fd >= 0)
		close(ioctl_fd);
	close(fd);
	return ret;
}

static bool resolve_reflector_slot(struct tun_ctx *ctx, int slot)
{
	const struct gp_reflector_ep *ep = &ctx->cfg->reflectors[slot];
	struct in_addr ip;
	char ip_str[INET_ADDRSTRLEN];

	if (!ep->configured) {
		ctx->ref_resolved[slot] = false;
		ctx->ref_learned_data[slot] = false;
		return false;
	}

	if (gp_resolve_ipv4(ep->host, &ip) < 0)
		return ctx->ref_resolved[slot];

	ctx->ref_learned_data[slot] = false;
	memset(&ctx->ref_data_addr[slot], 0, sizeof(ctx->ref_data_addr[slot]));
	ctx->ref_data_addr[slot].sin_family = AF_INET;
	ctx->ref_data_addr[slot].sin_addr = ip;
	ctx->ref_data_addr[slot].sin_port = htons(ep->data_port);

	memset(&ctx->ref_ctrl_addr[slot], 0, sizeof(ctx->ref_ctrl_addr[slot]));
	ctx->ref_ctrl_addr[slot].sin_family = AF_INET;
	ctx->ref_ctrl_addr[slot].sin_addr = ip;
	ctx->ref_ctrl_addr[slot].sin_port = htons(ep->ctrl_port);

	ctx->ref_resolved[slot] = true;
	inet_ntop(AF_INET, &ip, ip_str, sizeof(ip_str));
	gp_debug("tun reflector[%d] '%s' resolved to %s (%u/%u)",
		 slot, ep->host, ip_str, ep->data_port, ep->ctrl_port);
	return true;
}

static bool is_configured_reflector_data(const struct tun_ctx *ctx,
					 const struct sockaddr_in *src)
{
	int slot;

	for (slot = 0; slot < 2; slot++) {
		if (ctx->ref_resolved[slot] &&
		    gp_sockaddr_eq(src, &ctx->ref_data_addr[slot]))
			return true;
		if (ctx->ref_learned_data[slot] &&
		    gp_sockaddr_eq(src, &ctx->ref_learned_data_addr[slot]))
			return true;
	}
	return false;
}

static bool is_group_subscribed(const struct tun_ctx *ctx, uint32_t mcast_ip_host)
{
	size_t i;

	if (gp_igmp_contains(&ctx->igmp, mcast_ip_host))
		return true;
	for (i = 0; i < ctx->cfg->group_count; i++) {
		if (ntohl(ctx->cfg->groups[i].lan_group.s_addr) == mcast_ip_host)
			return true;
	}
	return false;
}

static uint16_t collect_subscribed_groups(const struct tun_ctx *ctx,
					  struct gp_group_key *out,
					  size_t max_out)
{
	size_t n = gp_igmp_export(&ctx->igmp, out, max_out);
	size_t i;

	/* Merge optional static multicast IP entries */
	for (i = 0; i < ctx->cfg->group_count && n < max_out; i++) {
		uint32_t ip = ntohl(ctx->cfg->groups[i].lan_group.s_addr);
		size_t j;
		bool dup = false;

		if (!gp_igmp_is_non_linklocal_mcast(ip))
			continue;
		for (j = 0; j < n; j++) {
			if (out[j].ip == ip) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			out[n].ip = ip;
			out[n].port = 0;
			n++;
		}
	}
	return (uint16_t)n;
}

static void send_heartbeat(struct tun_ctx *ctx)
{
	struct gp_group_key all[GP_MAX_GROUPS];
	uint16_t total;
	uint8_t chunk_total;
	uint8_t c;
	uint32_t seq;

	if (!ctx->ref_resolved[ctx->active_ref] &&
	    !resolve_reflector_slot(ctx, ctx->active_ref)) {
		ctx->hb_inflight = true;
		return;
	}

	total = collect_subscribed_groups(ctx, all, GP_MAX_GROUPS);
	seq = ++ctx->hb_seq;
	chunk_total = (total == 0) ? 1U :
		(uint8_t)((total + GP_CTRL_CHUNK_GROUPS - 1U) /
			  GP_CTRL_CHUNK_GROUPS);

	for (c = 0; c < chunk_total; c++) {
		struct gp_ctrl_msg msg;
		uint8_t buf[GP_CTRL_HDR_LEN +
			    GP_CTRL_CHUNK_GROUPS * GP_CTRL_GROUP_ENTRY_LEN];
		uint16_t off = (uint16_t)(c * GP_CTRL_CHUNK_GROUPS);
		uint16_t rem = (total > off) ? (uint16_t)(total - off) : 0U;
		uint16_t cnt = (rem > GP_CTRL_CHUNK_GROUPS) ?
			(uint16_t)GP_CTRL_CHUNK_GROUPS : rem;
		size_t len;

		memset(&msg, 0, sizeof(msg));
		msg.cluster_id = ctx->cfg->cluster_id;
		msg.gw_id = ctx->gateway_id;
		msg.seq = seq;
		msg.data_port = ctx->igw_data_port;
		msg.type = GP_CTRL_HB;
		msg.chunk_idx = c;
		msg.chunk_total = chunk_total;
		msg.group_count = cnt;
		if (cnt > 0)
			memcpy(msg.groups, &all[off],
			       cnt * sizeof(struct gp_group_key));

		len = gp_encode_ctrl(buf, sizeof(buf), &msg);
		if (len == 0)
			continue;

		if (sendto(ctx->igw_ctrl_fd, buf, len, 0,
			   (struct sockaddr *)&ctx->ref_ctrl_addr[ctx->active_ref],
			   sizeof(ctx->ref_ctrl_addr[ctx->active_ref])) < 0) {
			ctx->stats.tx_errors++;
			gp_debug("tun heartbeat sendto failed: %s",
				 strerror(errno));
		}
	}

	gp_debug("tun hb sent: ref=%d seq=%u groups=%u chunks=%u",
		 ctx->active_ref, seq, total, chunk_total);
	ctx->hb_inflight = true;
}

static void send_igmp_query(struct tun_ctx *ctx)
{
	uint8_t qpkt[GP_IGMP_QUERY_PKT_LEN];
	size_t qlen;
	ssize_t n;

	qlen = gp_igmp_build_query(qpkt, sizeof(qpkt),
				   ctx->querier_ip_host, 10U);
	if (qlen == 0)
		return;

	n = write(ctx->tun_fd, qpkt, qlen);
	if (n < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			ctx->stats.tx_errors++;
			gp_debug("tun igmp query write failed: %s",
				 strerror(errno));
		}
	} else {
		ctx->stats.igmp_queries_tx++;
	}
}

static void handle_tun_rx(struct tun_ctx *ctx)
{
	unsigned int budget;
	bool igmp_changed = false;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		ssize_t n = read(ctx->tun_fd, ctx->rx_buf, sizeof(ctx->rx_buf));
		uint8_t ver;
		size_t ihl;
		size_t tot_len;
		uint8_t proto;
		uint32_t dst_ip;

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("tun read failed: %s", strerror(errno));
			break;
		}
		if (n < 20)
			continue;

		ver = (uint8_t)(ctx->rx_buf[0] >> 4);
		if (ver != 4U) {
			ctx->stats.non_ipv4_drops++;
			continue;
		}
		ihl = (size_t)(ctx->rx_buf[0] & 0x0fU) * 4U;
		tot_len = (size_t)rd_be16(ctx->rx_buf + 2);
		if (ihl < 20U || tot_len < ihl || tot_len > (size_t)n)
			continue;

		proto = ctx->rx_buf[9];
		dst_ip = rd_be32(ctx->rx_buf + 16);

		/* IGMP control traffic: consume locally, never forward */
		if (proto == 2U) {
			ctx->stats.igmp_rx_pkts++;
			if (gp_igmp_ingest(&ctx->igmp, ctx->rx_buf, tot_len,
					   gp_now_ms()))
				igmp_changed = true;
			continue;
		}

		/* Ignore non-multicast and 224.0.0.0/24 link-local multicast */
		if (!gp_igmp_is_non_linklocal_mcast(dst_ip))
			continue;

		if (tot_len > ctx->cfg->max_payload) {
			ctx->stats.oversize_drops++;
			gp_debug("tun drop oversize raw ipv4 len=%zu max=%u",
				 tot_len, ctx->cfg->max_payload);
			continue;
		}

		ctx->stats.tun_rx_pkts++;

		if (!ctx->ref_resolved[ctx->active_ref])
			continue;

		{
			struct gp_data_hdr hdr;
			size_t frame_len;

			memset(&hdr, 0, sizeof(hdr));
			hdr.cluster_id = ctx->cfg->cluster_id;
			hdr.sender_id = ctx->gateway_id;
			hdr.group_ip = dst_ip;
			hdr.group_port = 0;
			hdr.payload_len = (uint16_t)tot_len;
			hdr.is_l3 = true;

			frame_len = gp_encode_data(ctx->frame_buf,
						   sizeof(ctx->frame_buf),
						   &hdr, ctx->rx_buf);
			if (frame_len == 0)
				continue;

			if (sendto(ctx->igw_data_fd, ctx->frame_buf, frame_len,
				   0,
				   (struct sockaddr *)&ctx->ref_data_addr[ctx->active_ref],
				   sizeof(ctx->ref_data_addr[ctx->active_ref])) < 0)
				ctx->stats.tx_errors++;
			else
				ctx->stats.igw_tx_pkts++;
		}
	}

	if (igmp_changed) {
		gp_info("tun IGMP membership changed: active_groups=%zu",
			ctx->igmp.count);
		send_heartbeat(ctx);
	}
}

static void handle_igw_data(struct tun_ctx *ctx)
{
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		struct gp_data_hdr hdr;
		const uint8_t *raw_ip = NULL;
		uint8_t ver;
		size_t ihl;
		size_t tot_len;
		uint32_t dst_ip;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_data_fd, ctx->rx_buf,
			     sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("tun igw data recvfrom failed: %s",
				strerror(errno));
			break;
		}

		if (!is_configured_reflector_data(ctx, &src)) {
			ctx->stats.bad_src_drops++;
			continue;
		}

		if (gp_decode_data(ctx->rx_buf, (size_t)n, &hdr, &raw_ip) < 0 ||
		    !hdr.is_l3)
			continue;

		if (hdr.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}
		if (hdr.sender_id == ctx->gateway_id) {
			ctx->stats.loop_drops++;
			continue;
		}
		if (hdr.payload_len > ctx->cfg->max_payload ||
		    hdr.payload_len < 20U) {
			ctx->stats.oversize_drops++;
			continue;
		}

		ver = (uint8_t)(raw_ip[0] >> 4);
		ihl = (size_t)(raw_ip[0] & 0x0fU) * 4U;
		tot_len = (size_t)rd_be16(raw_ip + 2);
		if (ver != 4U || ihl < 20U || tot_len < ihl ||
		    tot_len > hdr.payload_len)
			continue;

		/* Never inject IGMP or link-local multicast from remote peers */
		if (raw_ip[9] == 2U)
			continue;

		dst_ip = rd_be32(raw_ip + 16);
		if (dst_ip != hdr.group_ip ||
		    !gp_igmp_is_non_linklocal_mcast(dst_ip))
			continue;
		if (!is_group_subscribed(ctx, dst_ip))
			continue;

		ctx->stats.igw_rx_pkts++;
		if (write(ctx->tun_fd, raw_ip, tot_len) < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				ctx->stats.tx_errors++;
		} else {
			ctx->stats.tun_tx_pkts++;
		}
	}
}

static void handle_igw_ctrl(struct tun_ctx *ctx)
{
	uint8_t buf[GP_CTRL_BUF_MAX];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		struct gp_ctrl_msg msg;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("tun igw ctrl recvfrom failed: %s",
				strerror(errno));
			break;
		}

		if (!ctx->ref_resolved[ctx->active_ref] ||
		    !gp_sockaddr_eq(&src,
				    &ctx->ref_ctrl_addr[ctx->active_ref])) {
			ctx->stats.bad_src_drops++;
			continue;
		}
		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0 ||
		    msg.type != GP_CTRL_HB_ACK)
			continue;
		if (msg.cluster_id != ctx->cfg->cluster_id ||
		    msg.gw_id != ctx->gateway_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}

		if ((msg.flags & GP_CTRL_FLAG_DATA_EP) != 0 &&
		    msg.group_count >= 1 &&
		    msg.groups[0].ip != 0 && msg.groups[0].port != 0) {
			struct sockaddr_in *la =
				&ctx->ref_learned_data_addr[ctx->active_ref];

			memset(la, 0, sizeof(*la));
			la->sin_family = AF_INET;
			la->sin_addr.s_addr = htonl(msg.groups[0].ip);
			la->sin_port = htons(msg.groups[0].port);
			ctx->ref_learned_data[ctx->active_ref] = true;
		}

		ctx->missed_acks = 0;
		ctx->hb_inflight = false;
		gp_debug("tun hb ack: ref=%d seq=%u", ctx->active_ref, msg.seq);
	}
}

static void handle_hb_timer(struct tun_ctx *ctx)
{
	if (ctx->hb_inflight) {
		ctx->missed_acks++;
		gp_debug("tun missed heartbeat ack #%u from reflector[%d]",
			 ctx->missed_acks, ctx->active_ref);
		if (ctx->missed_acks >= ctx->cfg->hb_miss_limit) {
			if (ctx->cfg->reflectors[1].configured) {
				int next = ctx->active_ref ^ 1;
				char ip_str[INET_ADDRSTRLEN];

				(void)resolve_reflector_slot(ctx, next);
				inet_ntop(AF_INET,
					  &ctx->ref_data_addr[next].sin_addr,
					  ip_str, sizeof(ip_str));
				gp_warn("tun reflector[%d] missed %u heartbeats; "
					"failing over to reflector[%d] (%s:%u)",
					ctx->active_ref, ctx->missed_acks, next,
					ip_str,
					ntohs(ctx->ref_data_addr[next].sin_port));
				ctx->active_ref = next;
				ctx->missed_acks = 0;
				ctx->stats.failovers++;
			} else {
				(void)resolve_reflector_slot(ctx,
							     ctx->active_ref);
				ctx->missed_acks = 0;
			}
		}
	}

	send_heartbeat(ctx);
}

static void handle_igmp_timer(struct tun_ctx *ctx)
{
	uint64_t timeout_ms = (uint64_t)ctx->cfg->igmp_query_ms * 2ULL + 2000ULL;

	if (gp_igmp_expire(&ctx->igmp, gp_now_ms(), timeout_ms)) {
		gp_info("tun IGMP groups expired: active_groups=%zu",
			ctx->igmp.count);
		send_heartbeat(ctx);
	}
	send_igmp_query(ctx);
}

static void log_stats(const struct tun_ctx *ctx)
{
	gp_info("tun stats: iface=%s cluster=%u gw=%u active_ref=%d "
		"igmp_groups=%zu tun_rx=%llu tun_tx=%llu igmp_rx=%llu "
		"igmp_qtx=%llu igw_rx=%llu igw_tx=%llu loop_drop=%llu "
		"bad_src=%llu bad_cluster=%llu oversize=%llu non_ipv4=%llu "
		"tx_err=%llu failovers=%llu",
		ctx->tun_name, ctx->cfg->cluster_id, ctx->gateway_id,
		ctx->active_ref, ctx->igmp.count,
		(unsigned long long)ctx->stats.tun_rx_pkts,
		(unsigned long long)ctx->stats.tun_tx_pkts,
		(unsigned long long)ctx->stats.igmp_rx_pkts,
		(unsigned long long)ctx->stats.igmp_queries_tx,
		(unsigned long long)ctx->stats.igw_rx_pkts,
		(unsigned long long)ctx->stats.igw_tx_pkts,
		(unsigned long long)ctx->stats.loop_drops,
		(unsigned long long)ctx->stats.bad_src_drops,
		(unsigned long long)ctx->stats.bad_cluster_drops,
		(unsigned long long)ctx->stats.oversize_drops,
		(unsigned long long)ctx->stats.non_ipv4_drops,
		(unsigned long long)ctx->stats.tx_errors,
		(unsigned long long)ctx->stats.failovers);
}

static void reload_config(struct tun_ctx *ctx)
{
	struct gp_config *new_cfg;

	if (ctx->cfg->config_path[0] == '\0') {
		gp_warn("SIGHUP ignored: no config_path recorded");
		return;
	}

	new_cfg = calloc(1, sizeof(*new_cfg));
	if (!new_cfg) {
		gp_err("SIGHUP reload OOM");
		return;
	}

	if (gp_config_load(ctx->cfg->config_path, new_cfg) < 0 ||
	    new_cfg->role != GP_ROLE_TUN) {
		gp_err("SIGHUP reload failed for '%s'; keeping active config",
		       ctx->cfg->config_path);
		free(new_cfg);
		return;
	}

	ctx->cfg->cluster_id = new_cfg->cluster_id;
	ctx->cfg->max_payload = new_cfg->max_payload;
	ctx->cfg->hb_miss_limit = new_cfg->hb_miss_limit;
	ctx->cfg->log_level = new_cfg->log_level;
	gp_log_set_level(new_cfg->log_level);

	if (new_cfg->hb_interval_ms != ctx->cfg->hb_interval_ms) {
		ctx->cfg->hb_interval_ms = new_cfg->hb_interval_ms;
		(void)gp_timerfd_set_ms(ctx->hb_timer_fd,
					ctx->cfg->hb_interval_ms);
	}
	if (new_cfg->igmp_query_ms != ctx->cfg->igmp_query_ms) {
		ctx->cfg->igmp_query_ms = new_cfg->igmp_query_ms;
		(void)gp_timerfd_set_ms(ctx->igmp_timer_fd,
					ctx->cfg->igmp_query_ms);
	}

	ctx->cfg->reflectors[0] = new_cfg->reflectors[0];
	ctx->cfg->reflectors[1] = new_cfg->reflectors[1];
	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);
	if (ctx->active_ref == 1 && !ctx->cfg->reflectors[1].configured)
		ctx->active_ref = 0;

	ctx->cfg->group_count = new_cfg->group_count;
	if (new_cfg->group_count > 0)
		memcpy(ctx->cfg->groups, new_cfg->groups,
		       new_cfg->group_count * sizeof(struct gp_group_cfg));

	send_heartbeat(ctx);
	gp_info("SIGHUP reloaded tun config: iface=%s cluster=%u gw=%u "
		"max_payload=%u igmp_query=%ums log_level=%s",
		ctx->tun_name, ctx->cfg->cluster_id, ctx->gateway_id,
		ctx->cfg->max_payload, ctx->cfg->igmp_query_ms,
		gp_log_level_name(gp_log_get_level()));

	free(new_cfg);
}

int gp_run_tun(struct gp_config *cfg)
{
	struct tun_ctx *ctx;
	struct epoll_event events[TUN_MAX_EVENTS];
	char ip_str[INET_ADDRSTRLEN];
	int ret = 0;
	bool running = true;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		gp_err("OOM allocating tun context");
		return -ENOMEM;
	}

	ctx->cfg = cfg;
	ctx->epfd = -1;
	ctx->tun_fd = -1;
	ctx->igw_data_fd = -1;
	ctx->igw_ctrl_fd = -1;
	ctx->hb_timer_fd = -1;
	ctx->igmp_timer_fd = -1;
	ctx->sig_fd = -1;
	gp_igmp_init(&ctx->igmp);

	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);

	if (cfg->auto_gateway_id) {
		ctx->gateway_id = gp_auto_gateway_id(cfg->gateway_id_file);
		cfg->gateway_id = ctx->gateway_id;
	} else {
		ctx->gateway_id = cfg->gateway_id;
	}

	ret = setup_tun_device(ctx);
	if (ret < 0)
		goto out;

	ctx->igw_data_fd = gp_udp_open_bind(cfg->bind_addr, cfg->data_port,
					    true, &ctx->igw_data_port);
	if (ctx->igw_data_fd < 0) {
		ret = ctx->igw_data_fd;
		goto out;
	}

	ctx->igw_ctrl_fd = gp_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
					    true, NULL);
	if (ctx->igw_ctrl_fd < 0) {
		ret = ctx->igw_ctrl_fd;
		goto out;
	}

	ctx->hb_timer_fd = gp_timerfd_create_ms(cfg->hb_interval_ms);
	if (ctx->hb_timer_fd < 0) {
		ret = ctx->hb_timer_fd;
		goto out;
	}

	ctx->igmp_timer_fd = gp_timerfd_create_ms(cfg->igmp_query_ms);
	if (ctx->igmp_timer_fd < 0) {
		ret = ctx->igmp_timer_fd;
		goto out;
	}

	ctx->sig_fd = gp_signalfd_create();
	if (ctx->sig_fd < 0) {
		ret = ctx->sig_fd;
		goto out;
	}

	ctx->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx->epfd < 0) {
		ret = -errno;
		gp_err("epoll_create1 failed: %s", strerror(errno));
		goto out;
	}

	if (add_epoll(ctx->epfd, ctx->tun_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->igw_data_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->igw_ctrl_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->hb_timer_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->igmp_timer_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->sig_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl failed: %s", strerror(errno));
		goto out;
	}

	inet_ntop(AF_INET, &ctx->tun_ip, ip_str, sizeof(ip_str));
	gp_info("tun gateway started: iface=%s ip=%s/32 mtu=%u cluster=%u "
		"gw=%u igw_data_port=%u hb=%ums igmp_query=%ums log_level=%s",
		ctx->tun_name, ip_str, cfg->max_payload, cfg->cluster_id,
		ctx->gateway_id, ctx->igw_data_port, cfg->hb_interval_ms,
		cfg->igmp_query_ms, gp_log_level_name(gp_log_get_level()));

	/* Prime IGMP snooper and reflector registration immediately */
	send_igmp_query(ctx);
	send_heartbeat(ctx);
	gp_sd_notify_ready();

	while (running) {
		int nfds = epoll_wait(ctx->epfd, events, TUN_MAX_EVENTS, -1);
		int i;

		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			gp_err("epoll_wait failed: %s", strerror(errno));
			ret = -errno;
			break;
		}

		for (i = 0; i < nfds; i++) {
			int fd = events[i].data.fd;

			if (fd == ctx->tun_fd) {
				handle_tun_rx(ctx);
			} else if (fd == ctx->igw_data_fd) {
				handle_igw_data(ctx);
			} else if (fd == ctx->igw_ctrl_fd) {
				handle_igw_ctrl(ctx);
			} else if (fd == ctx->hb_timer_fd) {
				uint64_t ticks;

				if (read(ctx->hb_timer_fd, &ticks,
					 sizeof(ticks)) > 0)
					handle_hb_timer(ctx);
			} else if (fd == ctx->igmp_timer_fd) {
				uint64_t ticks;

				if (read(ctx->igmp_timer_fd, &ticks,
					 sizeof(ticks)) > 0)
					handle_igmp_timer(ctx);
			} else if (fd == ctx->sig_fd) {
				struct signalfd_siginfo si;

				while (read(ctx->sig_fd, &si, sizeof(si)) ==
				       (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGUSR1) {
						log_stats(ctx);
					} else if (si.ssi_signo == SIGUSR2) {
						enum gp_log_level nl =
							gp_log_cycle_level();
						gp_info("runtime log level cycled to %s",
							gp_log_level_name(nl));
					} else if (si.ssi_signo == SIGHUP) {
						reload_config(ctx);
					} else {
						running = false;
					}
				}
			}
		}
	}

	log_stats(ctx);

out:
	if (ctx->epfd >= 0)
		close(ctx->epfd);
	if (ctx->sig_fd >= 0)
		close(ctx->sig_fd);
	if (ctx->igmp_timer_fd >= 0)
		close(ctx->igmp_timer_fd);
	if (ctx->hb_timer_fd >= 0)
		close(ctx->hb_timer_fd);
	if (ctx->igw_ctrl_fd >= 0)
		close(ctx->igw_ctrl_fd);
	if (ctx->igw_data_fd >= 0)
		close(ctx->igw_data_fd);
	if (ctx->tun_fd >= 0)
		close(ctx->tun_fd);
	free(ctx);
	return ret;
}

#endif /* !_WIN32 */
