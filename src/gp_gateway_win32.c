/* SPDX-License-Identifier: MIT */
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define GW_PKT_BUF_SIZE		(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)
#define GW_MAX_POLLFDS		(3 + GP_MAX_GROUPS)

static volatile LONG win_stop_flag;

void gp_win_request_stop(void)
{
	InterlockedExchange(&win_stop_flag, 1);
}

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type)
{
	switch (ctrl_type) {
	case CTRL_C_EVENT:
	case CTRL_BREAK_EVENT:
	case CTRL_CLOSE_EVENT:
	case CTRL_SHUTDOWN_EVENT:
		gp_win_request_stop();
		return TRUE;
	default:
		return FALSE;
	}
}

struct win_member {
	bool			active;
	bool			is_static;
	struct sockaddr_in	addr;
	uint64_t		last_seen_ms;
};

struct win_group_state {
	const struct gp_group_cfg *cfg;
	SOCKET			rx_sock;
	struct sockaddr_in	mcast_dst;
	struct win_member	members[GP_MAX_LOCAL_MEMBERS];
	size_t			member_count;
};

struct win_stats {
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

struct win_gw_ctx {
	const struct gp_config	*cfg;

	SOCKET			igw_data_sock;
	SOCKET			igw_ctrl_sock;
	SOCKET			mem_ctrl_sock;
	SOCKET			mcast_tx_sock;

	uint16_t		igw_data_port;
	struct in_addr		mcast_iface_ip;
	uint16_t		mcast_tx_port;

	struct sockaddr_in	ref_data_addr[2];
	struct sockaddr_in	ref_ctrl_addr[2];
	int			active_ref;
	uint32_t		hb_seq;
	bool			hb_inflight;
	uint32_t		missed_acks;

	struct win_group_state	groups[GP_MAX_GROUPS];
	size_t			group_count;

	struct win_stats	stats;

	uint8_t			rx_buf[GW_PKT_BUF_SIZE];
	uint8_t			frame_buf[GW_PKT_BUF_SIZE];
};

static struct win_group_state *find_group_by_port(struct win_gw_ctx *ctx,
						  uint16_t port)
{
	size_t i;

	for (i = 0; i < ctx->group_count; i++) {
		if (ctx->groups[i].cfg->port == port)
			return &ctx->groups[i];
	}
	return NULL;
}

static void log_stats(const struct win_gw_ctx *ctx)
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

static void send_heartbeat(struct win_gw_ctx *ctx)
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

	if (sendto(ctx->igw_ctrl_sock, (const char *)buf, (int)len, 0,
		   (const struct sockaddr *)&ctx->ref_ctrl_addr[ctx->active_ref],
		   sizeof(ctx->ref_ctrl_addr[ctx->active_ref])) == SOCKET_ERROR)
		ctx->stats.tx_errors++;
	else
		gp_debug("hb sent: ref=%d seq=%u groups=%u",
			 ctx->active_ref, msg.seq, msg.group_count);

	ctx->hb_inflight = true;
}

static void handle_hb_timer(struct win_gw_ctx *ctx)
{
	uint64_t now = gp_now_ms();
	uint64_t pod_timeout = (uint64_t)ctx->cfg->hb_interval_ms *
			       (uint64_t)ctx->cfg->hb_miss_limit;
	size_t i;
	size_t j;

	if (ctx->cfg->role == GP_ROLE_NODE) {
		for (i = 0; i < ctx->group_count; i++) {
			struct win_group_state *g = &ctx->groups[i];

			for (j = 0; j < GP_MAX_LOCAL_MEMBERS; j++) {
				struct win_member *m = &g->members[j];

				if (!m->active || m->is_static)
					continue;
				if (now - m->last_seen_ms > pod_timeout) {
					m->active = false;
					if (g->member_count > 0)
						g->member_count--;
				}
			}
		}
	}

	if (ctx->hb_inflight) {
		ctx->missed_acks++;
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

	send_heartbeat(ctx);
}

static void handle_igw_ctrl(struct win_gw_ctx *ctx)
{
	uint8_t buf[GP_CTRL_HDR_LEN + GP_MAX_GROUPS * 2U];
	struct sockaddr_in src;
	int slen;
	int n;

	for (;;) {
		struct gp_ctrl_msg msg;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_ctrl_sock, (char *)buf, (int)sizeof(buf),
			     0, (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
			gp_warn("igw ctrl recvfrom failed: wsa=%d", err);
			break;
		}

		if (!gp_sockaddr_eq(&src,
				    &ctx->ref_ctrl_addr[ctx->active_ref])) {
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

static bool is_configured_reflector_data(const struct win_gw_ctx *ctx,
					 const struct sockaddr_in *src)
{
	if (gp_sockaddr_eq(src, &ctx->ref_data_addr[0]))
		return true;
	if (ctx->cfg->reflectors[1].configured &&
	    gp_sockaddr_eq(src, &ctx->ref_data_addr[1]))
		return true;
	return false;
}

static void deliver_local_node(struct win_gw_ctx *ctx,
			       struct win_group_state *g,
			       const uint8_t *payload, size_t len,
			       const struct sockaddr_in *exclude_src)
{
	size_t i;

	for (i = 0; i < GP_MAX_LOCAL_MEMBERS; i++) {
		struct win_member *m = &g->members[i];

		if (!m->active)
			continue;
		if (exclude_src && gp_sockaddr_eq(&m->addr, exclude_src))
			continue;

		if (sendto(g->rx_sock, (const char *)payload, (int)len, 0,
			   (const struct sockaddr *)&m->addr,
			   sizeof(m->addr)) == SOCKET_ERROR)
			ctx->stats.tx_errors++;
		else
			ctx->stats.local_tx_pkts++;
	}
}

static void deliver_local_mcast(struct win_gw_ctx *ctx,
				struct win_group_state *g,
				const uint8_t *payload, size_t len)
{
	if (sendto(ctx->mcast_tx_sock, (const char *)payload, (int)len, 0,
		   (const struct sockaddr *)&g->mcast_dst,
		   sizeof(g->mcast_dst)) == SOCKET_ERROR)
		ctx->stats.tx_errors++;
	else
		ctx->stats.local_tx_pkts++;
}

static void handle_igw_data(struct win_gw_ctx *ctx)
{
	struct sockaddr_in src;
	int slen;
	int n;

	for (;;) {
		struct gp_data_hdr hdr;
		const uint8_t *payload = NULL;
		struct win_group_state *g;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_data_sock, (char *)ctx->rx_buf,
			     (int)sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
			gp_warn("igw data recvfrom failed: wsa=%d", err);
			break;
		}

		if (!is_configured_reflector_data(ctx, &src)) {
			ctx->stats.bad_src_drops++;
			continue;
		}

		if (gp_decode_data(ctx->rx_buf, (size_t)n, &hdr, &payload) < 0)
			continue;

		if (hdr.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}
		if (hdr.sender_id == ctx->cfg->gateway_id) {
			ctx->stats.loop_drops++;
			continue;
		}
		if (hdr.payload_len > ctx->cfg->max_payload) {
			ctx->stats.oversize_drops++;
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

static void forward_to_reflector(struct win_gw_ctx *ctx, uint16_t group_port,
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

	if (sendto(ctx->igw_data_sock, (const char *)ctx->frame_buf,
		   (int)frame_len, 0,
		   (const struct sockaddr *)&ctx->ref_data_addr[ctx->active_ref],
		   sizeof(ctx->ref_data_addr[ctx->active_ref])) == SOCKET_ERROR)
		ctx->stats.tx_errors++;
	else
		ctx->stats.igw_tx_pkts++;
}

static void handle_local_rx(struct win_gw_ctx *ctx, struct win_group_state *g)
{
	struct sockaddr_in src;
	int slen;
	int n;

	for (;;) {
		slen = sizeof(src);
		n = recvfrom(g->rx_sock, (char *)ctx->rx_buf,
			     (int)sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
			gp_warn("local rx recvfrom failed: wsa=%d", err);
			break;
		}

		/*
		 * Self-loop suppression: Winsock IP_MULTICAST_LOOP is a
		 * receive-side option, so we filter our own dedicated TX port.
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
			gp_debug("drop oversize local payload=%d max=%u",
				 n, ctx->cfg->max_payload);
			continue;
		}

		ctx->stats.local_rx_pkts++;
		gp_trace("local rx -> ref[%d]: group=%u len=%d",
			 ctx->active_ref, g->cfg->port, n);

		if (ctx->cfg->role == GP_ROLE_NODE)
			deliver_local_node(ctx, g, ctx->rx_buf, (size_t)n,
					   &src);

		forward_to_reflector(ctx, g->cfg->port, ctx->rx_buf, (size_t)n);
	}
}

static void handle_mem_ctrl(struct win_gw_ctx *ctx)
{
	uint8_t buf[GP_MEM_MSG_LEN];
	uint8_t ack_buf[GP_MEM_MSG_LEN];
	struct sockaddr_in src;
	int slen;
	int n;

	for (;;) {
		struct gp_mem_msg msg;
		struct gp_mem_msg ack;
		struct win_group_state *g;
		struct sockaddr_in member_addr;
		size_t prev_count;
		size_t i;
		bool changed = false;

		slen = sizeof(src);
		n = recvfrom(ctx->mem_ctrl_sock, (char *)buf, (int)sizeof(buf),
			     0, (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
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

		if (msg.type == GP_MEM_JOIN) {
			struct win_member *slot = NULL;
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
			(void)sendto(ctx->mem_ctrl_sock, (const char *)ack_buf,
				     (int)sizeof(ack_buf), 0,
				     (const struct sockaddr *)&src,
				     sizeof(src));
		}

		if (changed)
			send_heartbeat(ctx);
	}
}

static void setup_reflector_addrs(struct win_gw_ctx *ctx)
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
}

static void load_static_members(struct win_gw_ctx *ctx)
{
	size_t i;

	if (ctx->cfg->role != GP_ROLE_NODE)
		return;

	for (i = 0; i < ctx->cfg->static_member_count; i++) {
		const struct gp_static_member_cfg *sm =
			&ctx->cfg->static_members[i];
		struct win_group_state *g = find_group_by_port(ctx,
							       sm->group_port);
		size_t j;

		if (!g)
			continue;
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
	static struct win_gw_ctx ctx;
	WSAPOLLFD pfds[GW_MAX_POLLFDS];
	ULONG nfds = 0;
	ULONG idx_data = 0;
	ULONG idx_ctrl = 0;
	ULONG idx_mem = (ULONG)-1;
	ULONG idx_groups_start = 0;
	uint64_t next_hb_ms;
	size_t i;
	int ret = 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.cfg = cfg;
	ctx.igw_data_sock = INVALID_SOCKET;
	ctx.igw_ctrl_sock = INVALID_SOCKET;
	ctx.mem_ctrl_sock = INVALID_SOCKET;
	ctx.mcast_tx_sock = INVALID_SOCKET;
	for (i = 0; i < GP_MAX_GROUPS; i++)
		ctx.groups[i].rx_sock = INVALID_SOCKET;

	InterlockedExchange(&win_stop_flag, 0);
	SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

	setup_reflector_addrs(&ctx);

	ctx.igw_data_sock = gp_win_udp_open_bind(cfg->bind_addr, cfg->data_port,
						 true, &ctx.igw_data_port);
	if (ctx.igw_data_sock == INVALID_SOCKET)
		return -1;

	ctx.igw_ctrl_sock = gp_win_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
						 true, NULL);
	if (ctx.igw_ctrl_sock == INVALID_SOCKET) {
		ret = -1;
		goto out;
	}

	if (cfg->role == GP_ROLE_NODE) {
		ctx.mem_ctrl_sock = gp_win_udp_open_bind(cfg->bind_addr,
							 cfg->member_ctrl_port,
							 true, NULL);
		if (ctx.mem_ctrl_sock == INVALID_SOCKET) {
			ret = -1;
			goto out;
		}
	} else {
		uint8_t ttl = (cfg->role == GP_ROLE_CLOUD) ? 1 : cfg->lan_ttl;
		char if_str[INET_ADDRSTRLEN];

		if (cfg->has_mcast_addr) {
			ctx.mcast_iface_ip = cfg->mcast_addr;
		} else if (cfg->role == GP_ROLE_CLOUD) {
			ctx.mcast_iface_ip.s_addr = htonl(INADDR_LOOPBACK);
			gp_warn("mcast_addr not set; defaulting to 127.0.0.1 "
				"(recommended: KM-TEST Loopback Adapter IP "
				"e.g. mcast_addr = 198.18.0.1)");
		} else {
			gp_err("Windows lan mode requires 'mcast_addr = <lan_ip>'");
			ret = -1;
			goto out;
		}

		ctx.mcast_tx_sock = gp_win_mcast_open_tx(ctx.mcast_iface_ip,
							 ttl,
							 &ctx.mcast_tx_port);
		if (ctx.mcast_tx_sock == INVALID_SOCKET) {
			ret = -1;
			goto out;
		}

		inet_ntop(AF_INET, &ctx.mcast_iface_ip, if_str, sizeof(if_str));
		gp_info("Windows multicast adapter=%s tx_port=%u",
			if_str, ctx.mcast_tx_port);
	}

	ctx.group_count = cfg->group_count;
	for (i = 0; i < cfg->group_count; i++) {
		struct win_group_state *g = &ctx.groups[i];

		g->cfg = &cfg->groups[i];
		if (cfg->role == GP_ROLE_NODE) {
			g->rx_sock = gp_win_udp_open_bind(cfg->bind_addr,
							  g->cfg->port, true,
							  NULL);
		} else {
			g->rx_sock = gp_win_mcast_open_rx(g->cfg->lan_group,
							  g->cfg->port,
							  ctx.mcast_iface_ip);
			memset(&g->mcast_dst, 0, sizeof(g->mcast_dst));
			g->mcast_dst.sin_family = AF_INET;
			g->mcast_dst.sin_addr = g->cfg->lan_group;
			g->mcast_dst.sin_port = htons(g->cfg->port);
		}
		if (g->rx_sock == INVALID_SOCKET) {
			ret = -1;
			goto out;
		}
	}

	load_static_members(&ctx);

	/* Build WSAPoll descriptor array */
	idx_data = nfds;
	pfds[nfds].fd = ctx.igw_data_sock;
	pfds[nfds].events = POLLRDNORM;
	nfds++;

	idx_ctrl = nfds;
	pfds[nfds].fd = ctx.igw_ctrl_sock;
	pfds[nfds].events = POLLRDNORM;
	nfds++;

	if (ctx.mem_ctrl_sock != INVALID_SOCKET) {
		idx_mem = nfds;
		pfds[nfds].fd = ctx.mem_ctrl_sock;
		pfds[nfds].events = POLLRDNORM;
		nfds++;
	}

	idx_groups_start = nfds;
	for (i = 0; i < ctx.group_count; i++) {
		pfds[nfds].fd = ctx.groups[i].rx_sock;
		pfds[nfds].events = POLLRDNORM;
		nfds++;
	}

	gp_info("gateway started (win32): role=%s cluster=%u gw=%u "
		"igw_data_port=%u groups=%zu max_payload=%u hb=%ums "
		"log_level=%s",
		gp_role_name(cfg->role), cfg->cluster_id, cfg->gateway_id,
		ctx.igw_data_port, ctx.group_count, cfg->max_payload,
		cfg->hb_interval_ms, gp_log_level_name(gp_log_get_level()));

	send_heartbeat(&ctx);
	next_hb_ms = gp_now_ms() + cfg->hb_interval_ms;

	while (InterlockedCompareExchange(&win_stop_flag, 0, 0) == 0) {
		uint64_t now = gp_now_ms();
		int timeout_ms;
		int pr;

		if (now >= next_hb_ms) {
			handle_hb_timer(&ctx);
			next_hb_ms = now + cfg->hb_interval_ms;
			continue;
		}

		timeout_ms = (int)(next_hb_ms - now);
		if (timeout_ms > 250)
			timeout_ms = 250;

		pr = WSAPoll(pfds, nfds, timeout_ms);
		if (pr == SOCKET_ERROR) {
			gp_err("WSAPoll failed: wsa=%d", WSAGetLastError());
			ret = -1;
			break;
		}
		if (pr == 0)
			continue;

		if (pfds[idx_data].revents & POLLRDNORM)
			handle_igw_data(&ctx);
		if (pfds[idx_ctrl].revents & POLLRDNORM)
			handle_igw_ctrl(&ctx);
		if (idx_mem != (ULONG)-1 &&
		    (pfds[idx_mem].revents & POLLRDNORM))
			handle_mem_ctrl(&ctx);

		for (i = 0; i < ctx.group_count; i++) {
			if (pfds[idx_groups_start + i].revents & POLLRDNORM)
				handle_local_rx(&ctx, &ctx.groups[i]);
		}
	}

	log_stats(&ctx);

out:
	for (i = 0; i < ctx.group_count; i++) {
		if (ctx.groups[i].rx_sock != INVALID_SOCKET)
			closesocket(ctx.groups[i].rx_sock);
	}
	if (ctx.mcast_tx_sock != INVALID_SOCKET)
		closesocket(ctx.mcast_tx_sock);
	if (ctx.mem_ctrl_sock != INVALID_SOCKET)
		closesocket(ctx.mem_ctrl_sock);
	if (ctx.igw_ctrl_sock != INVALID_SOCKET)
		closesocket(ctx.igw_ctrl_sock);
	if (ctx.igw_data_sock != INVALID_SOCKET)
		closesocket(ctx.igw_data_sock);
	return ret;
}

#endif /* _WIN32 */
