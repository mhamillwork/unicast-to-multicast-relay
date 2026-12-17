/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define GW_MAX_EVENTS		64
#define GW_PKT_BUF_SIZE		(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)

struct gw_member {
	bool			active;
	bool			is_static;
	struct sockaddr_in	addr;
	uint64_t		last_seen_ms;
};

struct gw_group_state {
	const struct gp_group_cfg *cfg;
	int			rx_fd;
	struct sockaddr_in	mcast_dst;	/* cloud/lan TX target */
	struct gw_member	members[GP_MAX_LOCAL_MEMBERS];
	size_t			member_count;
};

struct gw_stats {
	uint64_t local_rx_pkts;
	uint64_t local_tx_pkts;
	uint64_t igw_rx_pkts;
	uint64_t igw_tx_pkts;
	uint64_t loop_drops;
	uint64_t bad_src_drops;
	uint64_t bad_cluster_drops;
	uint64_t oversize_drops;
	uint64_t tx_errors;
	uint64_t failovers;
};

struct gateway_ctx {
	const struct gp_config	*cfg;

	int			igw_data_fd;
	int			igw_ctrl_fd;
	int			mem_ctrl_fd;	/* node mode only */
	int			mcast_tx_fd;	/* cloud/lan mode only */
	int			timer_fd;
	int			sig_fd;

	uint16_t		igw_data_port;
	struct in_addr		mcast_iface_ip;
	uint16_t		mcast_tx_port;

	struct sockaddr_in	ref_data_addr[2];
	struct sockaddr_in	ref_ctrl_addr[2];
	int			active_ref;	/* 0 or 1 */
	uint32_t		hb_seq;
	bool			hb_inflight;
	uint32_t		missed_acks;

	struct gw_group_state	groups[GP_MAX_GROUPS];
	size_t			group_count;

	struct gw_stats		stats;

	uint8_t			rx_buf[GW_PKT_BUF_SIZE];
	uint8_t			frame_buf[GW_PKT_BUF_SIZE];
};

static struct gw_group_state *find_group_by_port(struct gateway_ctx *ctx,
						 uint16_t port)
{
	size_t i;

	for (i = 0; i < ctx->group_count; i++) {
		if (ctx->groups[i].cfg->port == port)
			return &ctx->groups[i];
	}
	return NULL;
}

static struct gw_group_state *find_group_by_fd(struct gateway_ctx *ctx, int fd)
{
	size_t i;

	for (i = 0; i < ctx->group_count; i++) {
		if (ctx->groups[i].rx_fd == fd)
			return &ctx->groups[i];
	}
	return NULL;
}

static void log_stats(const struct gateway_ctx *ctx)
{
	gp_info("gateway stats: role=%s cluster=%u gw=%u active_ref=%d "
		"local_rx=%llu local_tx=%llu igw_rx=%llu igw_tx=%llu "
		"loop_drop=%llu bad_src=%llu bad_cluster=%llu oversize=%llu "
		"tx_err=%llu failovers=%llu",
		gp_role_name(ctx->cfg->role), ctx->cfg->cluster_id,
		ctx->cfg->gateway_id, ctx->active_ref,
		(unsigned long long)ctx->stats.local_rx_pkts,
		(unsigned long long)ctx->stats.local_tx_pkts,
		(unsigned long long)ctx->stats.igw_rx_pkts,
		(unsigned long long)ctx->stats.igw_tx_pkts,
		(unsigned long long)ctx->stats.loop_drops,
		(unsigned long long)ctx->stats.bad_src_drops,
		(unsigned long long)ctx->stats.bad_cluster_drops,
		(unsigned long long)ctx->stats.oversize_drops,
		(unsigned long long)ctx->stats.tx_errors,
		(unsigned long long)ctx->stats.failovers);
}

static void send_heartbeat(struct gateway_ctx *ctx)
{
	struct gp_ctrl_msg msg;
	uint8_t buf[GP_CTRL_HDR_LEN + GP_MAX_GROUPS * 2U];
	size_t len;
	size_t i;

	memset(&msg, 0, sizeof(msg));
	msg.cluster_id = ctx->cfg->cluster_id;
	msg.gw_id = ctx->cfg->gateway_id;
	msg.seq = ++ctx->hb_seq;
	msg.data_port = ctx->igw_data_port;
	msg.type = GP_CTRL_HB;

	for (i = 0; i < ctx->group_count; i++) {
		if (ctx->cfg->role == GP_ROLE_NODE &&
		    ctx->groups[i].member_count == 0)
			continue;
		msg.groups[msg.group_count++] = ctx->groups[i].cfg->port;
	}

	len = gp_encode_ctrl(buf, sizeof(buf), &msg);
	if (len == 0)
		return;

	if (sendto(ctx->igw_ctrl_fd, buf, len, 0,
		   (struct sockaddr *)&ctx->ref_ctrl_addr[ctx->active_ref],
		   sizeof(ctx->ref_ctrl_addr[ctx->active_ref])) < 0) {
		ctx->stats.tx_errors++;
		gp_debug("heartbeat sendto failed: %s", strerror(errno));
	} else {
		gp_debug("hb sent: ref=%d seq=%u groups=%u",
			 ctx->active_ref, msg.seq, msg.group_count);
	}
	ctx->hb_inflight = true;
}

static void handle_hb_timer(struct gateway_ctx *ctx)
{
	uint64_t now = gp_now_ms();
	uint64_t pod_timeout = (uint64_t)ctx->cfg->hb_interval_ms *
			       (uint64_t)ctx->cfg->hb_miss_limit;
	size_t i;
	size_t j;

	/* Expire dynamic pod members in node mode */
	if (ctx->cfg->role == GP_ROLE_NODE) {
		for (i = 0; i < ctx->group_count; i++) {
			struct gw_group_state *g = &ctx->groups[i];

			for (j = 0; j < GP_MAX_LOCAL_MEMBERS; j++) {
				struct gw_member *m = &g->members[j];

				if (!m->active || m->is_static)
					continue;
				if (now - m->last_seen_ms > pod_timeout) {
					char ip_str[INET_ADDRSTRLEN];

					inet_ntop(AF_INET, &m->addr.sin_addr,
						  ip_str, sizeof(ip_str));
					gp_info("pod expired: group=%u pod=%s:%u",
						g->cfg->port, ip_str,
						ntohs(m->addr.sin_port));
					m->active = false;
					if (g->member_count > 0)
						g->member_count--;
				}
			}
		}
	}

	/* Track reflector heartbeat ACKs and fail over after hb_miss_limit */
	if (ctx->hb_inflight) {
		ctx->missed_acks++;
		gp_debug("missed heartbeat ack #%u from reflector[%d]",
			 ctx->missed_acks, ctx->active_ref);
		if (ctx->missed_acks >= ctx->cfg->hb_miss_limit &&
		    ctx->cfg->reflectors[1].configured) {
			int next = ctx->active_ref ^ 1;
			char ip_str[INET_ADDRSTRLEN];

			inet_ntop(AF_INET, &ctx->ref_data_addr[next].sin_addr,
				  ip_str, sizeof(ip_str));
			gp_warn("reflector[%d] missed %u heartbeats; "
				"failing over to reflector[%d] (%s:%u)",
				ctx->active_ref, ctx->missed_acks, next,
				ip_str,
				ntohs(ctx->ref_data_addr[next].sin_port));
			ctx->active_ref = next;
			ctx->missed_acks = 0;
			ctx->stats.failovers++;
		}
	}

	/* Send heartbeat immediately (populates standby in 1 RTT on failover) */
	send_heartbeat(ctx);
}

static void handle_igw_ctrl(struct gateway_ctx *ctx)
{
	uint8_t buf[GP_CTRL_HDR_LEN + GP_MAX_GROUPS * 2U];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		struct gp_ctrl_msg msg;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("igw ctrl recvfrom failed: %s",
				strerror(errno));
			break;
		}

		if (!gp_sockaddr_eq(&src, &ctx->ref_ctrl_addr[ctx->active_ref])) {
			ctx->stats.bad_src_drops++;
			continue;
		}
		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0 ||
		    msg.type != GP_CTRL_HB_ACK)
			continue;
		if (msg.cluster_id != ctx->cfg->cluster_id ||
		    msg.gw_id != ctx->cfg->gateway_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}

		ctx->missed_acks = 0;
		ctx->hb_inflight = false;
		gp_debug("hb ack: ref=%d seq=%u", ctx->active_ref, msg.seq);
	}
}

static bool is_configured_reflector_data(const struct gateway_ctx *ctx,
					 const struct sockaddr_in *src)
{
	if (gp_sockaddr_eq(src, &ctx->ref_data_addr[0]))
		return true;
	if (ctx->cfg->reflectors[1].configured &&
	    gp_sockaddr_eq(src, &ctx->ref_data_addr[1]))
		return true;
	return false;
}

static void deliver_local_node(struct gateway_ctx *ctx,
			       struct gw_group_state *g,
			       const uint8_t *payload, size_t len,
			       const struct sockaddr_in *exclude_src)
{
	size_t i;

	for (i = 0; i < GP_MAX_LOCAL_MEMBERS; i++) {
		struct gw_member *m = &g->members[i];

		if (!m->active)
			continue;
		if (exclude_src && gp_sockaddr_eq(&m->addr, exclude_src))
			continue;

		if (sendto(g->rx_fd, payload, len, 0,
			   (struct sockaddr *)&m->addr, sizeof(m->addr)) < 0)
			ctx->stats.tx_errors++;
		else
			ctx->stats.local_tx_pkts++;
	}
}

static void deliver_local_mcast(struct gateway_ctx *ctx,
				struct gw_group_state *g,
				const uint8_t *payload, size_t len)
{
	if (sendto(ctx->mcast_tx_fd, payload, len, 0,
		   (struct sockaddr *)&g->mcast_dst,
		   sizeof(g->mcast_dst)) < 0)
		ctx->stats.tx_errors++;
	else
		ctx->stats.local_tx_pkts++;
}

static void handle_igw_data(struct gateway_ctx *ctx)
{
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		struct gp_data_hdr hdr;
		const uint8_t *payload = NULL;
		struct gw_group_state *g;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_data_fd, ctx->rx_buf,
			     sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("igw data recvfrom failed: %s",
				strerror(errno));
			break;
		}

		/* Isolation: reject packets from any other reflector address */
		if (!is_configured_reflector_data(ctx, &src)) {
			ctx->stats.bad_src_drops++;
			gp_debug("drop igw data from unconfigured source port=%u",
				 ntohs(src.sin_port));
			continue;
		}

		if (gp_decode_data(ctx->rx_buf, (size_t)n, &hdr, &payload) < 0)
			continue;

		if (hdr.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.bad_cluster_drops++;
			gp_debug("drop igw data bad cluster=%u",
				 hdr.cluster_id);
			continue;
		}
		if (hdr.sender_id == ctx->cfg->gateway_id) {
			ctx->stats.loop_drops++;
			gp_trace("drop igw self-echo sender=%u group=%u",
				 hdr.sender_id, hdr.group_port);
			continue;
		}
		if (hdr.payload_len > ctx->cfg->max_payload) {
			ctx->stats.oversize_drops++;
			gp_debug("drop oversize igw payload=%u max=%u",
				 hdr.payload_len, ctx->cfg->max_payload);
			continue;
		}

		g = find_group_by_port(ctx, hdr.group_port);
		if (!g)
			continue;

		ctx->stats.igw_rx_pkts++;
		gp_trace("igw rx -> local: sender=%u group=%u len=%u",
			 hdr.sender_id, hdr.group_port, hdr.payload_len);

		if (ctx->cfg->role == GP_ROLE_NODE)
			deliver_local_node(ctx, g, payload, hdr.payload_len,
					   NULL);
		else
			deliver_local_mcast(ctx, g, payload, hdr.payload_len);
	}
}

static void forward_to_reflector(struct gateway_ctx *ctx, uint16_t group_port,
				 const uint8_t *payload, size_t len)
{
	struct gp_data_hdr hdr;
	size_t frame_len;

	hdr.cluster_id = ctx->cfg->cluster_id;
	hdr.sender_id = ctx->cfg->gateway_id;
	hdr.group_port = group_port;
	hdr.payload_len = (uint16_t)len;

	frame_len = gp_encode_data(ctx->frame_buf, sizeof(ctx->frame_buf),
				   &hdr, payload);
	if (frame_len == 0)
		return;

	if (sendto(ctx->igw_data_fd, ctx->frame_buf, frame_len, 0,
		   (struct sockaddr *)&ctx->ref_data_addr[ctx->active_ref],
		   sizeof(ctx->ref_data_addr[ctx->active_ref])) < 0)
		ctx->stats.tx_errors++;
	else
		ctx->stats.igw_tx_pkts++;
}

static void handle_local_rx(struct gateway_ctx *ctx, struct gw_group_state *g)
{
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		slen = sizeof(src);
		n = recvfrom(g->rx_fd, ctx->rx_buf, sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("local rx recvfrom failed: %s",
				strerror(errno));
			break;
		}

		/*
		 * Loop suppression for cloud (lo) and lan modes:
		 * drop datagrams originating from our own multicast TX socket.
		 */
		if (ctx->cfg->role != GP_ROLE_NODE &&
		    src.sin_addr.s_addr == ctx->mcast_iface_ip.s_addr &&
		    ntohs(src.sin_port) == ctx->mcast_tx_port) {
			ctx->stats.loop_drops++;
			gp_trace("drop self-loop on group=%u tx_port=%u",
				 g->cfg->port, ctx->mcast_tx_port);
			continue;
		}

		if ((size_t)n > ctx->cfg->max_payload) {
			ctx->stats.oversize_drops++;
			gp_debug("drop oversize local payload=%zd max=%u",
				 n, ctx->cfg->max_payload);
			continue;
		}

		ctx->stats.local_rx_pkts++;
		gp_trace("local rx -> ref[%d]: group=%u len=%zd",
			 ctx->active_ref, g->cfg->port, n);

		if (ctx->cfg->role == GP_ROLE_NODE)
			deliver_local_node(ctx, g, ctx->rx_buf, (size_t)n,
					   &src);

		forward_to_reflector(ctx, g->cfg->port, ctx->rx_buf, (size_t)n);
	}
}

static void handle_mem_ctrl(struct gateway_ctx *ctx)
{
	uint8_t buf[GP_MEM_MSG_LEN];
	uint8_t ack_buf[GP_MEM_MSG_LEN];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		struct gp_mem_msg msg;
		struct gp_mem_msg ack;
		struct gw_group_state *g;
		struct sockaddr_in member_addr;
		size_t prev_count;
		size_t i;
		bool changed = false;
		char ip_str[INET_ADDRSTRLEN];

		slen = sizeof(src);
		n = recvfrom(ctx->mem_ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("member ctrl recvfrom failed: %s",
				strerror(errno));
			break;
		}

		if (gp_decode_mem(buf, (size_t)n, &msg) < 0)
			continue;

		g = find_group_by_port(ctx, msg.group_port);
		if (!g)
			continue;

		memset(&member_addr, 0, sizeof(member_addr));
		member_addr.sin_family = AF_INET;
		member_addr.sin_addr = src.sin_addr;
		member_addr.sin_port = htons(msg.member_port);

		prev_count = g->member_count;
		inet_ntop(AF_INET, &member_addr.sin_addr, ip_str,
			  sizeof(ip_str));

		if (msg.type == GP_MEM_JOIN) {
			struct gw_member *slot = NULL;
			bool exists = false;

			for (i = 0; i < GP_MAX_LOCAL_MEMBERS; i++) {
				if (g->members[i].active) {
					if (gp_sockaddr_eq(&g->members[i].addr,
							   &member_addr)) {
						slot = &g->members[i];
						exists = true;
						break;
					}
				} else if (!slot) {
					slot = &g->members[i];
				}
			}

			if (slot) {
				slot->active = true;
				slot->addr = member_addr;
				slot->last_seen_ms = gp_now_ms();
				if (!exists) {
					slot->is_static = false;
					g->member_count++;
					gp_info("pod joined: group=%u pod=%s:%u",
						msg.group_port, ip_str,
						msg.member_port);
				}
			}
		} else if (msg.type == GP_MEM_LEAVE) {
			for (i = 0; i < GP_MAX_LOCAL_MEMBERS; i++) {
				if (g->members[i].active &&
				    !g->members[i].is_static &&
				    gp_sockaddr_eq(&g->members[i].addr,
						   &member_addr)) {
					g->members[i].active = false;
					if (g->member_count > 0)
						g->member_count--;
					gp_info("pod left: group=%u pod=%s:%u",
						msg.group_port, ip_str,
						msg.member_port);
					break;
				}
			}
		}

		if ((prev_count == 0 && g->member_count > 0) ||
		    (prev_count > 0 && g->member_count == 0))
			changed = true;

		ack.type = GP_MEM_ACK;
		ack.group_port = msg.group_port;
		ack.member_port = msg.member_port;
		if (gp_encode_mem(ack_buf, sizeof(ack_buf), &ack) > 0) {
			(void)sendto(ctx->mem_ctrl_fd, ack_buf, sizeof(ack_buf),
				     0, (struct sockaddr *)&src, sizeof(src));
		}

		if (changed)
			send_heartbeat(ctx);
	}
}

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static int setup_reflector_addrs(struct gateway_ctx *ctx)
{
	int i;

	for (i = 0; i < 2; i++) {
		const struct gp_reflector_ep *ep = &ctx->cfg->reflectors[i];

		if (!ep->configured)
			continue;

		memset(&ctx->ref_data_addr[i], 0,
		       sizeof(ctx->ref_data_addr[i]));
		ctx->ref_data_addr[i].sin_family = AF_INET;
		ctx->ref_data_addr[i].sin_addr = ep->ip;
		ctx->ref_data_addr[i].sin_port = htons(ep->data_port);

		memset(&ctx->ref_ctrl_addr[i], 0,
		       sizeof(ctx->ref_ctrl_addr[i]));
		ctx->ref_ctrl_addr[i].sin_family = AF_INET;
		ctx->ref_ctrl_addr[i].sin_addr = ep->ip;
		ctx->ref_ctrl_addr[i].sin_port = htons(ep->ctrl_port);
	}
	return 0;
}

static void load_static_members(struct gateway_ctx *ctx)
{
	size_t i;

	if (ctx->cfg->role != GP_ROLE_NODE)
		return;

	for (i = 0; i < ctx->cfg->static_member_count; i++) {
		const struct gp_static_member_cfg *sm =
			&ctx->cfg->static_members[i];
		struct gw_group_state *g = find_group_by_port(ctx,
							      sm->group_port);
		size_t j;

		if (!g) {
			gp_warn("static_member references unknown group port %u",
				sm->group_port);
			continue;
		}
		for (j = 0; j < GP_MAX_LOCAL_MEMBERS; j++) {
			if (!g->members[j].active) {
				g->members[j].active = true;
				g->members[j].is_static = true;
				memset(&g->members[j].addr, 0,
				       sizeof(g->members[j].addr));
				g->members[j].addr.sin_family = AF_INET;
				g->members[j].addr.sin_addr = sm->ip;
				g->members[j].addr.sin_port = htons(sm->port);
				g->member_count++;
				break;
			}
		}
	}
}

int gp_run_gateway(const struct gp_config *cfg)
{
	static struct gateway_ctx ctx;
	struct epoll_event events[GW_MAX_EVENTS];
	unsigned int mcast_ifindex = 0;
	int epfd = -1;
	int ret = 0;
	size_t i;
	bool running = true;

	memset(&ctx, 0, sizeof(ctx));
	ctx.cfg = cfg;
	ctx.igw_data_fd = -1;
	ctx.igw_ctrl_fd = -1;
	ctx.mem_ctrl_fd = -1;
	ctx.mcast_tx_fd = -1;
	ctx.timer_fd = -1;
	ctx.sig_fd = -1;

	for (i = 0; i < GP_MAX_GROUPS; i++)
		ctx.groups[i].rx_fd = -1;

	setup_reflector_addrs(&ctx);

	ctx.igw_data_fd = gp_udp_open_bind(cfg->bind_addr, cfg->data_port,
					   true, &ctx.igw_data_port);
	if (ctx.igw_data_fd < 0)
		return ctx.igw_data_fd;

	ctx.igw_ctrl_fd = gp_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
					   true, NULL);
	if (ctx.igw_ctrl_fd < 0) {
		ret = ctx.igw_ctrl_fd;
		goto out;
	}

	if (cfg->role == GP_ROLE_NODE) {
		ctx.mem_ctrl_fd = gp_udp_open_bind(cfg->bind_addr,
						   cfg->member_ctrl_port,
						   true, NULL);
		if (ctx.mem_ctrl_fd < 0) {
			ret = ctx.mem_ctrl_fd;
			goto out;
		}
	} else {
		const char *ifname = (cfg->role == GP_ROLE_CLOUD) ?
				     "lo" : cfg->lan_iface;
		uint8_t ttl = (cfg->role == GP_ROLE_CLOUD) ? 1 : cfg->lan_ttl;
		/*
		 * On lan NICs, IP_MULTICAST_LOOP=0 prevents kernel loopback to
		 * our own RX socket. On lo, kernel always loops transmits, so
		 * RX drops packets whose source matches mcast_iface_ip:tx_port.
		 */
		bool loop = (cfg->role == GP_ROLE_CLOUD);

		ret = gp_iface_info(ifname, &ctx.mcast_iface_ip,
				    &mcast_ifindex);
		if (ret < 0)
			goto out;

		ctx.mcast_tx_fd = gp_mcast_open_tx(ctx.mcast_iface_ip, ttl,
						   loop, &ctx.mcast_tx_port);
		if (ctx.mcast_tx_fd < 0) {
			ret = ctx.mcast_tx_fd;
			goto out;
		}
	}

	ctx.group_count = cfg->group_count;
	for (i = 0; i < cfg->group_count; i++) {
		struct gw_group_state *g = &ctx.groups[i];

		g->cfg = &cfg->groups[i];
		if (cfg->role == GP_ROLE_NODE) {
			g->rx_fd = gp_udp_open_bind(cfg->bind_addr,
						    g->cfg->port, true, NULL);
		} else {
			g->rx_fd = gp_mcast_open_rx(g->cfg->lan_group,
						    g->cfg->port,
						    ctx.mcast_iface_ip,
						    mcast_ifindex);
			memset(&g->mcast_dst, 0, sizeof(g->mcast_dst));
			g->mcast_dst.sin_family = AF_INET;
			g->mcast_dst.sin_addr = g->cfg->lan_group;
			g->mcast_dst.sin_port = htons(g->cfg->port);
		}
		if (g->rx_fd < 0) {
			ret = g->rx_fd;
			goto out;
		}
	}

	load_static_members(&ctx);

	ctx.timer_fd = gp_timerfd_create_ms(cfg->hb_interval_ms);
	if (ctx.timer_fd < 0) {
		ret = ctx.timer_fd;
		goto out;
	}

	ctx.sig_fd = gp_signalfd_create();
	if (ctx.sig_fd < 0) {
		ret = ctx.sig_fd;
		goto out;
	}

	epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0) {
		ret = -errno;
		gp_err("epoll_create1 failed: %s", strerror(errno));
		goto out;
	}

	if (add_epoll(epfd, ctx.igw_data_fd) < 0 ||
	    add_epoll(epfd, ctx.igw_ctrl_fd) < 0 ||
	    add_epoll(epfd, ctx.timer_fd) < 0 ||
	    add_epoll(epfd, ctx.sig_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl failed: %s", strerror(errno));
		goto out;
	}

	if (ctx.mem_ctrl_fd >= 0 && add_epoll(epfd, ctx.mem_ctrl_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl(mem_ctrl_fd) failed: %s", strerror(errno));
		goto out;
	}

	for (i = 0; i < ctx.group_count; i++) {
		if (add_epoll(epfd, ctx.groups[i].rx_fd) < 0) {
			ret = -errno;
			gp_err("epoll_ctl(group_rx) failed: %s",
			       strerror(errno));
			goto out;
		}
	}

	gp_info("gateway started: role=%s cluster=%u gw=%u igw_data_port=%u "
		"groups=%zu max_payload=%u hb=%ums log_level=%s",
		gp_role_name(cfg->role), cfg->cluster_id, cfg->gateway_id,
		ctx.igw_data_port, ctx.group_count, cfg->max_payload,
		cfg->hb_interval_ms, gp_log_level_name(gp_log_get_level()));

	/* Immediate initial registration */
	send_heartbeat(&ctx);

	while (running) {
		int nfds;
		int idx;

		nfds = epoll_wait(epfd, events, GW_MAX_EVENTS, -1);
		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			gp_err("epoll_wait failed: %s", strerror(errno));
			break;
		}

		for (idx = 0; idx < nfds; idx++) {
			int fd = events[idx].data.fd;

			if (fd == ctx.igw_data_fd) {
				handle_igw_data(&ctx);
			} else if (fd == ctx.igw_ctrl_fd) {
				handle_igw_ctrl(&ctx);
			} else if (fd == ctx.mem_ctrl_fd) {
				handle_mem_ctrl(&ctx);
			} else if (fd == ctx.timer_fd) {
				uint64_t exp;

				while (read(ctx.timer_fd, &exp, sizeof(exp)) > 0)
					;
				handle_hb_timer(&ctx);
			} else if (fd == ctx.sig_fd) {
				struct signalfd_siginfo si;

				while (read(ctx.sig_fd, &si, sizeof(si)) ==
				       (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGUSR1) {
						log_stats(&ctx);
					} else if (si.ssi_signo == SIGUSR2) {
						enum gp_log_level lvl;

						lvl = gp_log_cycle_level();
						gp_log_msg(lvl,
							   "log level changed to %s",
							   gp_log_level_name(lvl));
					} else {
						gp_info("signal %u received, stopping",
							si.ssi_signo);
						running = false;
					}
				}
			} else {
				struct gw_group_state *g;

				g = find_group_by_fd(&ctx, fd);
				if (g)
					handle_local_rx(&ctx, g);
			}
		}
	}

	log_stats(&ctx);

out:
	if (epfd >= 0)
		close(epfd);
	if (ctx.sig_fd >= 0)
		close(ctx.sig_fd);
	if (ctx.timer_fd >= 0)
		close(ctx.timer_fd);
	for (i = 0; i < ctx.group_count; i++) {
		if (ctx.groups[i].rx_fd >= 0)
			close(ctx.groups[i].rx_fd);
	}
	if (ctx.mcast_tx_fd >= 0)
		close(ctx.mcast_tx_fd);
	if (ctx.mem_ctrl_fd >= 0)
		close(ctx.mem_ctrl_fd);
	if (ctx.igw_ctrl_fd >= 0)
		close(ctx.igw_ctrl_fd);
	if (ctx.igw_data_fd >= 0)
		close(ctx.igw_data_fd);
	return ret;
}
