/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_discover.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define GW_MAX_EVENTS		64
#define GW_MAX_DRAIN		256	/* per-wakeup cap (FM-19) */
#define GW_GROUP_HASH_SIZE	1024U	/* power of 2, >= 2 * GP_MAX_GROUPS */
#define GW_GROUP_HASH_MASK	(GW_GROUP_HASH_SIZE - 1U)
#define GW_EP_GROUP_TAG		(1ULL << 63)
#define GW_PKT_BUF_SIZE		(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)

struct gw_member {
	bool			active;
	bool			is_static;
	struct sockaddr_in	addr;
	uint64_t		last_seen_ms;
};

struct gw_group_state {
	bool			active;
	bool			is_dynamic;	/* opened by auto_discover */
	bool			advertise;	/* included in GPC2 heartbeat */
	struct gp_group_key	key;		/* (ip, port) host byte order */
	int			rx_fd;
	ino_t			rx_inode;
	struct sockaddr_in	mcast_dst;
	struct gw_member	*members;	/* heap-allocated in node mode only (FM-16) */
	size_t			member_count;
};

struct gw_group_hash_slot {
	bool			used;
	struct gp_group_key	key;
	uint16_t		idx;
};

struct gateway_stats {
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
	struct gp_config	*cfg;
	int			epfd;

	int			igw_data_fd;
	int			igw_ctrl_fd;
	int			mem_ctrl_fd;
	int			mcast_tx_fd;
	int			timer_fd;
	int			sig_fd;

	uint32_t		gateway_id;
	uint16_t		igw_data_port;
	struct in_addr		mcast_iface_ip;
	unsigned int		mcast_ifindex;
	uint16_t		mcast_tx_port;

	bool			ref_resolved[2];
	struct sockaddr_in	ref_data_addr[2];
	struct sockaddr_in	ref_ctrl_addr[2];
	bool			ref_learned_data[2];
	struct sockaddr_in	ref_learned_data_addr[2];
	int			active_ref;
	uint32_t		hb_seq;
	bool			hb_inflight;
	uint32_t		missed_acks;

	struct gw_group_state	groups[GP_MAX_GROUPS];
	struct gw_group_hash_slot group_hash[GW_GROUP_HASH_SIZE];
	size_t			active_group_count;

	struct gateway_stats	stats;

	uint8_t			rx_buf[GW_PKT_BUF_SIZE];
	uint8_t			frame_buf[GW_PKT_BUF_SIZE];
};

static uint32_t hash_group_key(struct gp_group_key k)
{
	uint64_t x = ((uint64_t)k.ip << 16) | (uint64_t)k.port;

	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	x ^= x >> 33;
	return (uint32_t)x;
}

static void group_hash_insert(struct gateway_ctx *ctx, struct gp_group_key key,
			      uint16_t idx)
{
	uint32_t pos = hash_group_key(key) & GW_GROUP_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < GW_GROUP_HASH_SIZE; steps++) {
		struct gw_group_hash_slot *s = &ctx->group_hash[pos];

		if (!s->used) {
			s->used = true;
			s->key = key;
			s->idx = idx;
			return;
		}
		if (gp_group_key_eq(&s->key, &key)) {
			s->idx = idx;
			return;
		}
		pos = (pos + 1U) & GW_GROUP_HASH_MASK;
	}
}

static void group_hash_delete(struct gateway_ctx *ctx, struct gp_group_key key)
{
	uint32_t pos = hash_group_key(key) & GW_GROUP_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < GW_GROUP_HASH_SIZE; steps++) {
		struct gw_group_hash_slot *s = &ctx->group_hash[pos];

		if (!s->used)
			return;
		if (gp_group_key_eq(&s->key, &key)) {
			uint32_t hole = pos;
			uint32_t cur = (hole + 1U) & GW_GROUP_HASH_MASK;

			while (ctx->group_hash[cur].used) {
				uint32_t ideal =
					hash_group_key(ctx->group_hash[cur].key) &
					GW_GROUP_HASH_MASK;

				if (((cur - ideal) & GW_GROUP_HASH_MASK) >=
				    ((cur - hole) & GW_GROUP_HASH_MASK)) {
					ctx->group_hash[hole] =
						ctx->group_hash[cur];
					hole = cur;
				}
				cur = (cur + 1U) & GW_GROUP_HASH_MASK;
			}
			ctx->group_hash[hole].used = false;
			return;
		}
		pos = (pos + 1U) & GW_GROUP_HASH_MASK;
	}
}

static ino_t fd_inode(int fd)
{
	struct stat st;

	if (fd < 0 || fstat(fd, &st) < 0)
		return 0;
	return st.st_ino;
}

static struct gw_group_state *find_group_by_key(struct gateway_ctx *ctx,
						struct gp_group_key key)
{
	uint32_t pos = hash_group_key(key) & GW_GROUP_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < GW_GROUP_HASH_SIZE; steps++) {
		const struct gw_group_hash_slot *s = &ctx->group_hash[pos];

		if (!s->used)
			return NULL;
		if (gp_group_key_eq(&s->key, &key)) {
			struct gw_group_state *g = &ctx->groups[s->idx];

			return g->active ? g : NULL;
		}
		pos = (pos + 1U) & GW_GROUP_HASH_MASK;
	}
	return NULL;
}

static struct gw_group_state *find_group_by_port(struct gateway_ctx *ctx,
						 uint16_t port)
{
	struct gp_group_key key = { .ip = 0, .port = port };
	struct gw_group_state *g = find_group_by_key(ctx, key);
	size_t i;

	if (g)
		return g;
	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active && ctx->groups[i].key.port == port)
			return &ctx->groups[i];
	}
	return NULL;
}

static int add_epoll_tag(int epfd, int fd, uint64_t tag)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.u64 = tag;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static int add_epoll(int epfd, int fd)
{
	return add_epoll_tag(epfd, fd, (uint64_t)(unsigned int)fd);
}

static bool resolve_reflector_slot(struct gateway_ctx *ctx, int slot)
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
	gp_debug("reflector[%d] '%s' resolved to %s (%u/%u)",
		 slot, ep->host, ip_str, ep->data_port, ep->ctrl_port);
	return true;
}

static int open_group_slot(struct gateway_ctx *ctx, struct gp_group_key key,
			   bool is_dynamic)
{
	size_t i;
	size_t slot_idx = 0;
	struct gw_group_state *g = NULL;
	struct in_addr grp_addr;

	if (find_group_by_key(ctx, key))
		return 0;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (!ctx->groups[i].active) {
			g = &ctx->groups[i];
			slot_idx = i;
			break;
		}
	}
	if (!g) {
		gp_warn("group table full (%u)", GP_MAX_GROUPS);
		return -ENOSPC;
	}

	memset(g, 0, sizeof(*g));
	g->rx_fd = -1;
	g->key = key;
	g->is_dynamic = is_dynamic;
	g->advertise = true;

	if (ctx->cfg->role == GP_ROLE_NODE) {
		g->members = calloc(GP_MAX_LOCAL_MEMBERS, sizeof(*g->members));
		if (!g->members) {
			gp_err("OOM allocating node member table");
			return -ENOMEM;
		}
		g->rx_fd = gp_udp_open_bind(ctx->cfg->bind_addr, key.port,
					    true, NULL);
	} else {
		grp_addr.s_addr = htonl(key.ip);
		g->rx_fd = gp_mcast_open_rx(grp_addr, key.port,
					    ctx->mcast_iface_ip,
					    ctx->mcast_ifindex);
		g->mcast_dst.sin_family = AF_INET;
		g->mcast_dst.sin_addr = grp_addr;
		g->mcast_dst.sin_port = htons(key.port);
	}

	if (g->rx_fd < 0) {
		free(g->members);
		g->members = NULL;
		return g->rx_fd;
	}

	if (ctx->epfd >= 0 &&
	    add_epoll_tag(ctx->epfd, g->rx_fd,
			  GW_EP_GROUP_TAG | (uint64_t)slot_idx) < 0) {
		int saved = errno;

		close(g->rx_fd);
		g->rx_fd = -1;
		free(g->members);
		g->members = NULL;
		return -saved;
	}

	g->rx_inode = fd_inode(g->rx_fd);
	g->active = true;
	group_hash_insert(ctx, key, (uint16_t)slot_idx);
	ctx->active_group_count++;

	if (is_dynamic) {
		char ip_str[INET_ADDRSTRLEN];

		grp_addr.s_addr = htonl(key.ip);
		inet_ntop(AF_INET, &grp_addr, ip_str, sizeof(ip_str));
		gp_info("auto-discovered local multicast group %s:%u",
			ip_str, key.port);
	}
	return 0;
}

static void close_group_slot(struct gateway_ctx *ctx, struct gw_group_state *g)
{
	if (!g->active)
		return;

	if (g->is_dynamic) {
		struct in_addr grp_addr;
		char ip_str[INET_ADDRSTRLEN];

		grp_addr.s_addr = htonl(g->key.ip);
		inet_ntop(AF_INET, &grp_addr, ip_str, sizeof(ip_str));
		gp_info("pruned inactive auto-discovered group %s:%u",
			ip_str, g->key.port);
	}

	if (g->rx_fd >= 0) {
		if (ctx->epfd >= 0)
			epoll_ctl(ctx->epfd, EPOLL_CTL_DEL, g->rx_fd, NULL);
		close(g->rx_fd);
		g->rx_fd = -1;
	}
	group_hash_delete(ctx, g->key);
	free(g->members);
	g->members = NULL;
	g->rx_inode = 0;
	g->active = false;
	g->is_dynamic = false;
	g->advertise = false;
	g->member_count = 0;
	if (ctx->active_group_count > 0)
		ctx->active_group_count--;
}

static void log_stats(const struct gateway_ctx *ctx)
{
	gp_info("gateway stats: role=%s cluster=%u gw=%u active_ref=%d "
		"groups=%zu local_rx=%llu local_tx=%llu igw_rx=%llu "
		"igw_tx=%llu loop_drop=%llu bad_src=%llu bad_cluster=%llu "
		"oversize=%llu tx_err=%llu failovers=%llu",
		gp_role_name(ctx->cfg->role), ctx->cfg->cluster_id,
		ctx->gateway_id, ctx->active_ref, ctx->active_group_count,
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
	struct gp_group_key all[GP_MAX_GROUPS];
	uint16_t total = 0;
	uint8_t chunk_total;
	uint8_t c;
	uint32_t seq;
	size_t i;

	if (!ctx->ref_resolved[ctx->active_ref] &&
	    !resolve_reflector_slot(ctx, ctx->active_ref)) {
		ctx->hb_inflight = true;
		return;
	}

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		const struct gw_group_state *g = &ctx->groups[i];

		if (!g->active)
			continue;
		if (ctx->cfg->role == GP_ROLE_NODE && g->member_count == 0)
			continue;
		if (!g->advertise)
			continue;
		all[total++] = g->key;
	}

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
			gp_debug("heartbeat sendto failed: %s", strerror(errno));
		}
	}

	gp_debug("hb sent: ref=%d seq=%u groups=%u chunks=%u",
		 ctx->active_ref, seq, total, chunk_total);
	ctx->hb_inflight = true;
}

static uint32_t count_own_joins_for_ip(const struct gateway_ctx *ctx,
				       uint32_t ip_host)
{
	uint32_t cnt = 0;
	size_t i;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active && ctx->groups[i].key.ip == ip_host)
			cnt++;
	}
	return cnt;
}

static bool run_discovery_pass(struct gateway_ctx *ctx)
{
	ino_t own_inodes[GP_MAX_GROUPS + 6];
	size_t own_cnt = 0;
	struct gp_discover_snapshot snap;
	size_t i;
	bool changed = false;

	if (ctx->cfg->role == GP_ROLE_NODE)
		return false;
	if (!ctx->cfg->auto_discover && !ctx->cfg->advertise_active_only)
		return false;

	if (ctx->igw_data_fd >= 0)
		own_inodes[own_cnt++] = fd_inode(ctx->igw_data_fd);
	if (ctx->igw_ctrl_fd >= 0)
		own_inodes[own_cnt++] = fd_inode(ctx->igw_ctrl_fd);
	if (ctx->mcast_tx_fd >= 0)
		own_inodes[own_cnt++] = fd_inode(ctx->mcast_tx_fd);
	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active && ctx->groups[i].rx_inode != 0)
			own_inodes[own_cnt++] = ctx->groups[i].rx_inode;
	}

	if (gp_discover_scan(ctx->mcast_ifindex, own_inodes, own_cnt,
			     &snap) < 0)
		return false;

	/* 1. Update advertise flag on static groups when advertise_active_only */
	if (ctx->cfg->advertise_active_only) {
		for (i = 0; i < GP_MAX_GROUPS; i++) {
			struct gw_group_state *g = &ctx->groups[i];
			uint32_t own_joins;
			bool has_app;

			if (!g->active || g->is_dynamic)
				continue;
			own_joins = count_own_joins_for_ip(ctx, g->key.ip);
			has_app = gp_discover_has_listener(&snap, g->key.ip,
							   g->key.port,
							   own_joins);
			if (g->advertise != has_app) {
				struct in_addr a = { .s_addr = htonl(g->key.ip) };
				char ip_str[INET_ADDRSTRLEN];

				inet_ntop(AF_INET, &a, ip_str, sizeof(ip_str));
				gp_info("local listener %s for %s:%u",
					has_app ? "active" : "idle",
					ip_str, g->key.port);
				g->advertise = has_app;
				changed = true;
			}
		}
	}

	/* 2. Prune dynamic groups whose local app exited */
	if (ctx->cfg->auto_discover) {
		for (i = 0; i < GP_MAX_GROUPS; i++) {
			struct gw_group_state *g = &ctx->groups[i];
			uint32_t own_joins;

			if (!g->active || !g->is_dynamic)
				continue;
			own_joins = count_own_joins_for_ip(ctx, g->key.ip);
			if (!gp_discover_is_explicit_active(&snap, g->key.ip,
							    g->key.port,
							    own_joins)) {
				close_group_slot(ctx, g);
				changed = true;
			}
		}

		/* 3. Open newly discovered explicit local multicast groups */
		for (i = 0; i < snap.explicit_count; i++) {
			struct gp_group_key k = snap.explicit_groups[i];
			uint32_t own_joins;

			if (find_group_by_key(ctx, k))
				continue;
			own_joins = count_own_joins_for_ip(ctx, k.ip);
			if (!gp_discover_is_explicit_active(&snap, k.ip,
							    k.port, own_joins))
				continue;
			if (open_group_slot(ctx, k, true) == 0)
				changed = true;
		}
	}

	return changed;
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
		for (i = 0; i < GP_MAX_GROUPS; i++) {
			struct gw_group_state *g = &ctx->groups[i];

			if (!g->active)
				continue;
			for (j = 0; j < GP_MAX_LOCAL_MEMBERS; j++) {
				struct gw_member *m = &g->members[j];

				if (!m->active || m->is_static)
					continue;
				if (now - m->last_seen_ms > pod_timeout) {
					char ip_str[INET_ADDRSTRLEN];

					inet_ntop(AF_INET, &m->addr.sin_addr,
						  ip_str, sizeof(ip_str));
					gp_info("pod expired: group=%u pod=%s:%u",
						g->key.port, ip_str,
						ntohs(m->addr.sin_port));
					m->active = false;
					if (g->member_count > 0)
						g->member_count--;
				}
			}
		}
	} else {
		(void)run_discovery_pass(ctx);
	}

	/* Track reflector heartbeat ACKs, re-resolve DNS, and fail over */
	if (ctx->hb_inflight) {
		ctx->missed_acks++;
		gp_debug("missed heartbeat ack #%u from reflector[%d]",
			 ctx->missed_acks, ctx->active_ref);
		if (ctx->missed_acks >= ctx->cfg->hb_miss_limit) {
			if (ctx->cfg->reflectors[1].configured) {
				int next = ctx->active_ref ^ 1;
				char ip_str[INET_ADDRSTRLEN];

				(void)resolve_reflector_slot(ctx, next);
				inet_ntop(AF_INET,
					  &ctx->ref_data_addr[next].sin_addr,
					  ip_str, sizeof(ip_str));
				gp_warn("reflector[%d] missed %u heartbeats; "
					"failing over to reflector[%d] (%s:%u)",
					ctx->active_ref, ctx->missed_acks, next,
					ip_str,
					ntohs(ctx->ref_data_addr[next].sin_port));
				ctx->active_ref = next;
				ctx->missed_acks = 0;
				ctx->stats.failovers++;
			} else {
				/* Re-resolve active reflector DNS on outage */
				(void)resolve_reflector_slot(ctx,
							     ctx->active_ref);
				ctx->missed_acks = 0;
			}
		}
	}

	/* Send heartbeat immediately (populates standby in 1 RTT on failover) */
	send_heartbeat(ctx);
}

static void handle_igw_ctrl(struct gateway_ctx *ctx)
{
	uint8_t buf[GP_CTRL_BUF_MAX];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < GW_MAX_DRAIN; budget++) {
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
		gp_debug("hb ack: ref=%d seq=%u", ctx->active_ref, msg.seq);
	}
}

static bool is_configured_reflector_data(const struct gateway_ctx *ctx,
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
	unsigned int budget;

	for (budget = 0; budget < GW_MAX_DRAIN; budget++) {
		struct gp_vxlan_pkt vx;
		struct gp_group_key key;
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

		if (!is_configured_reflector_data(ctx, &src)) {
			ctx->stats.bad_src_drops++;
			gp_debug("drop igw data from unconfigured source port=%u",
				 ntohs(src.sin_port));
			continue;
		}

		if (gp_vxlan_decode(ctx->rx_buf, (size_t)n, &vx) < 0)
			continue;

		if (vx.vni != ctx->cfg->cluster_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}
		if (vx.group_port == 0 ||
		    (vx.ip_pkt[6] & 0x20U) != 0 ||
		    !gp_l4_payload_ok(ctx->cfg->max_payload,
				      vx.udp_payload_len)) {
			ctx->stats.oversize_drops++;
			continue;
		}

		key.ip = vx.group_ip;
		key.port = vx.group_port;
		g = find_group_by_key(ctx, key);
		if (!g)
			continue;

		ctx->stats.igw_rx_pkts++;
		gp_trace("igw rx -> local: group=%08x:%u len=%u",
			 vx.group_ip, vx.group_port, vx.udp_payload_len);

		if (ctx->cfg->role == GP_ROLE_NODE)
			deliver_local_node(ctx, g, vx.udp_payload,
					   vx.udp_payload_len, NULL);
		else
			deliver_local_mcast(ctx, g, vx.udp_payload,
					    vx.udp_payload_len);
	}
}

static void forward_to_reflector(struct gateway_ctx *ctx,
				 struct gp_group_key key,
				 const struct sockaddr_in *src,
				 const uint8_t *payload, size_t len)
{
	size_t frame_len;
	uint32_t src_ip;
	uint16_t src_port;

	if (!ctx->ref_resolved[ctx->active_ref])
		return;

	src_ip = src ? ntohl(src->sin_addr.s_addr) :
		 ntohl(ctx->mcast_iface_ip.s_addr);
	src_ip = gp_visible_src_ipv4(src_ip,
				     ctx->ref_data_addr[ctx->active_ref].sin_addr);
	src_port = src ? ntohs(src->sin_port) : 1U;
	if (src_port == 0)
		src_port = 1U;

	frame_len = gp_vxlan_encode_udp(ctx->frame_buf, sizeof(ctx->frame_buf),
					ctx->cfg->cluster_id, src_ip, src_port,
					key.ip, key.port, payload, len);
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
	unsigned int budget;

	for (budget = 0; budget < GW_MAX_DRAIN; budget++) {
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
			gp_trace("drop self-loop on group=%08x:%u tx_port=%u",
				 g->key.ip, g->key.port, ctx->mcast_tx_port);
			continue;
		}

		if (!gp_l4_payload_ok(ctx->cfg->max_payload, (size_t)n)) {
			ctx->stats.oversize_drops++;
			gp_debug("drop oversize local payload=%zd max=%u",
				 n, ctx->cfg->max_payload);
			continue;
		}

		ctx->stats.local_rx_pkts++;
		gp_trace("local rx -> ref[%d]: group=%08x:%u len=%zd",
			 ctx->active_ref, g->key.ip, g->key.port, n);

		if (ctx->cfg->role == GP_ROLE_NODE)
			deliver_local_node(ctx, g, ctx->rx_buf, (size_t)n,
					   &src);

		forward_to_reflector(ctx, g->key, &src, ctx->rx_buf, (size_t)n);
	}
}

static void handle_mem_ctrl(struct gateway_ctx *ctx)
{
	uint8_t buf[GP_MEM_MSG_LEN];
	uint8_t ack_buf[GP_MEM_MSG_LEN];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < GW_MAX_DRAIN; budget++) {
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

static struct gp_group_key cfg_group_key(const struct gp_group_cfg *gc)
{
	struct gp_group_key k;

	k.ip = ntohl(gc->lan_group.s_addr);
	k.port = gc->port;
	return k;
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

static bool key_in_cfg(const struct gp_config *cfg, struct gp_group_key k)
{
	size_t i;

	for (i = 0; i < cfg->group_count; i++) {
		struct gp_group_key ck = cfg_group_key(&cfg->groups[i]);

		if (gp_group_key_eq(&ck, &k))
			return true;
	}
	return false;
}

static void reload_config(struct gateway_ctx *ctx)
{
	struct gp_config *new_cfg;
	size_t i;

	if (ctx->cfg->config_path[0] == '\0') {
		gp_warn("SIGHUP ignored: no config_path recorded");
		return;
	}

	new_cfg = calloc(1, sizeof(*new_cfg));
	if (!new_cfg) {
		gp_err("SIGHUP reload OOM");
		return;
	}

	if (gp_config_load(ctx->cfg->config_path, new_cfg) < 0) {
		gp_err("SIGHUP reload failed for '%s'; keeping existing config",
		       ctx->cfg->config_path);
		free(new_cfg);
		return;
	}

	if (new_cfg->role != ctx->cfg->role) {
		gp_err("SIGHUP reload rejected: role changed (%s -> %s)",
		       gp_role_name(ctx->cfg->role),
		       gp_role_name(new_cfg->role));
		free(new_cfg);
		return;
	}

	/* Apply scalar settings */
	ctx->cfg->cluster_id = new_cfg->cluster_id;
	ctx->cfg->max_payload = new_cfg->max_payload;
	ctx->cfg->hb_miss_limit = new_cfg->hb_miss_limit;
	ctx->cfg->auto_discover = new_cfg->auto_discover;
	ctx->cfg->advertise_active_only = new_cfg->advertise_active_only;
	ctx->cfg->log_level = new_cfg->log_level;
	gp_log_set_level(new_cfg->log_level);

	if (new_cfg->hb_interval_ms != ctx->cfg->hb_interval_ms) {
		ctx->cfg->hb_interval_ms = new_cfg->hb_interval_ms;
		(void)gp_timerfd_set_ms(ctx->timer_fd,
					ctx->cfg->hb_interval_ms);
	}

	/* Update reflector endpoints and re-resolve DNS */
	ctx->cfg->reflectors[0] = new_cfg->reflectors[0];
	ctx->cfg->reflectors[1] = new_cfg->reflectors[1];
	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);
	if (ctx->active_ref == 1 && !ctx->cfg->reflectors[1].configured)
		ctx->active_ref = 0;

	/* Close removed static groups (and dynamic groups if disabled) */
	for (i = 0; i < GP_MAX_GROUPS; i++) {
		struct gw_group_state *g = &ctx->groups[i];

		if (!g->active)
			continue;
		if (g->is_dynamic) {
			if (!ctx->cfg->auto_discover)
				close_group_slot(ctx, g);
			else if (key_in_cfg(new_cfg, g->key))
				g->is_dynamic = false;
			continue;
		}
		if (!key_in_cfg(new_cfg, g->key))
			close_group_slot(ctx, g);
		else if (!ctx->cfg->advertise_active_only)
			g->advertise = true;
	}

	/* Copy static group config & open any newly added groups */
	ctx->cfg->group_count = new_cfg->group_count;
	if (new_cfg->group_count > 0)
		memcpy(ctx->cfg->groups, new_cfg->groups,
		       new_cfg->group_count * sizeof(struct gp_group_cfg));

	for (i = 0; i < ctx->cfg->group_count; i++) {
		struct gp_group_key k = cfg_group_key(&ctx->cfg->groups[i]);

		if (open_group_slot(ctx, k, false) < 0)
			gp_warn("SIGHUP: failed opening group %08x:%u",
				k.ip, k.port);
	}

	/* Refresh static members in node mode */
	if (ctx->cfg->role == GP_ROLE_NODE) {
		ctx->cfg->static_member_count = new_cfg->static_member_count;
		if (new_cfg->static_member_count > 0)
			memcpy(ctx->cfg->static_members,
			       new_cfg->static_members,
			       new_cfg->static_member_count *
			       sizeof(struct gp_static_member_cfg));
		for (i = 0; i < GP_MAX_GROUPS; i++) {
			struct gw_group_state *g = &ctx->groups[i];
			size_t j;

			if (!g->active)
				continue;
			for (j = 0; j < GP_MAX_LOCAL_MEMBERS; j++) {
				if (g->members[j].active &&
				    g->members[j].is_static) {
					g->members[j].active = false;
					if (g->member_count > 0)
						g->member_count--;
				}
			}
		}
		load_static_members(ctx);
	} else {
		(void)run_discovery_pass(ctx);
	}

	send_heartbeat(ctx);

	gp_info("SIGHUP reloaded gateway config: cluster=%u gw=%u groups=%zu "
		"auto_discover=%d advertise_active_only=%d log_level=%s",
		ctx->cfg->cluster_id, ctx->gateway_id, ctx->active_group_count,
		ctx->cfg->auto_discover ? 1 : 0,
		ctx->cfg->advertise_active_only ? 1 : 0,
		gp_log_level_name(gp_log_get_level()));

	free(new_cfg);
}

int gp_run_gateway(struct gp_config *cfg)
{
	struct gateway_ctx *ctx;
	struct epoll_event events[GW_MAX_EVENTS];
	int ret = 0;
	bool running = true;
	size_t i;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		gp_err("OOM allocating gateway context");
		return -ENOMEM;
	}

	ctx->cfg = cfg;
	ctx->epfd = -1;
	ctx->igw_data_fd = -1;
	ctx->igw_ctrl_fd = -1;
	ctx->mem_ctrl_fd = -1;
	ctx->mcast_tx_fd = -1;
	ctx->timer_fd = -1;
	ctx->sig_fd = -1;
	for (i = 0; i < GP_MAX_GROUPS; i++)
		ctx->groups[i].rx_fd = -1;

	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);

	if (cfg->auto_gateway_id) {
		ctx->gateway_id = gp_auto_gateway_id(cfg->gateway_id_file);
		cfg->gateway_id = ctx->gateway_id;
	} else {
		ctx->gateway_id = cfg->gateway_id;
	}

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

	if (cfg->role == GP_ROLE_NODE) {
		ctx->mem_ctrl_fd = gp_udp_open_bind(cfg->bind_addr,
						    cfg->member_ctrl_port,
						    true, NULL);
		if (ctx->mem_ctrl_fd < 0) {
			ret = ctx->mem_ctrl_fd;
			goto out;
		}
	} else {
		const char *ifname = (cfg->role == GP_ROLE_CLOUD) ?
			"lo" : cfg->lan_iface;
		uint8_t ttl = (cfg->role == GP_ROLE_CLOUD) ? 1 : cfg->lan_ttl;
		bool mcast_loop = (cfg->role == GP_ROLE_CLOUD);

		ret = gp_iface_info(ifname, &ctx->mcast_iface_ip,
				    &ctx->mcast_ifindex);
		if (ret < 0)
			goto out;

		ctx->mcast_tx_fd = gp_mcast_open_tx(ctx->mcast_iface_ip,
						    ttl, mcast_loop,
						    &ctx->mcast_tx_port);
		if (ctx->mcast_tx_fd < 0) {
			ret = ctx->mcast_tx_fd;
			goto out;
		}
	}

	ctx->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx->epfd < 0) {
		ret = -errno;
		gp_err("epoll_create1 failed: %s", strerror(errno));
		goto out;
	}

	for (i = 0; i < cfg->group_count; i++) {
		struct gp_group_key k = cfg_group_key(&cfg->groups[i]);

		ret = open_group_slot(ctx, k, false);
		if (ret < 0)
			goto out;
	}

	load_static_members(ctx);

	ctx->timer_fd = gp_timerfd_create_ms(cfg->hb_interval_ms);
	if (ctx->timer_fd < 0) {
		ret = ctx->timer_fd;
		goto out;
	}

	ctx->sig_fd = gp_signalfd_create();
	if (ctx->sig_fd < 0) {
		ret = ctx->sig_fd;
		goto out;
	}

	if (add_epoll(ctx->epfd, ctx->igw_data_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->igw_ctrl_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->timer_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->sig_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl failed: %s", strerror(errno));
		goto out;
	}

	if (ctx->mem_ctrl_fd >= 0 &&
	    add_epoll(ctx->epfd, ctx->mem_ctrl_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl(mem_ctrl) failed: %s", strerror(errno));
		goto out;
	}

	if (cfg->role != GP_ROLE_NODE)
		(void)run_discovery_pass(ctx);

	gp_info("gateway started: role=%s cluster=%u gw=%u igw_data_port=%u "
		"groups=%zu auto_discover=%d advertise_active_only=%d "
		"max_payload=%u hb=%ums log_level=%s",
		gp_role_name(cfg->role), cfg->cluster_id, ctx->gateway_id,
		ctx->igw_data_port, ctx->active_group_count,
		cfg->auto_discover ? 1 : 0,
		cfg->advertise_active_only ? 1 : 0,
		cfg->max_payload, cfg->hb_interval_ms,
		gp_log_level_name(gp_log_get_level()));

	send_heartbeat(ctx);
	gp_sd_notify_ready();

	while (running) {
		int nfds = epoll_wait(ctx->epfd, events, GW_MAX_EVENTS, -1);
		int j;

		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			gp_err("epoll_wait failed: %s", strerror(errno));
			ret = -errno;
			break;
		}

		for (j = 0; j < nfds; j++) {
			uint64_t tag = events[j].data.u64;

			if (tag & GW_EP_GROUP_TAG) {
				size_t idx = (size_t)(tag & ~GW_EP_GROUP_TAG);

				if (idx < GP_MAX_GROUPS &&
				    ctx->groups[idx].active)
					handle_local_rx(ctx, &ctx->groups[idx]);
				continue;
			}

			{
				int fd = (int)tag;

				if (fd == ctx->igw_data_fd) {
					handle_igw_data(ctx);
				} else if (fd == ctx->igw_ctrl_fd) {
					handle_igw_ctrl(ctx);
				} else if (ctx->mem_ctrl_fd >= 0 &&
					   fd == ctx->mem_ctrl_fd) {
					handle_mem_ctrl(ctx);
				} else if (fd == ctx->timer_fd) {
					uint64_t ticks;

					if (read(ctx->timer_fd, &ticks,
						 sizeof(ticks)) > 0)
						handle_hb_timer(ctx);
				} else if (fd == ctx->sig_fd) {
					struct signalfd_siginfo si;

					while (read(ctx->sig_fd, &si,
						    sizeof(si)) ==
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
	}

	log_stats(ctx);

out:
	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active)
			close_group_slot(ctx, &ctx->groups[i]);
	}
	if (ctx->epfd >= 0)
		close(ctx->epfd);
	if (ctx->sig_fd >= 0)
		close(ctx->sig_fd);
	if (ctx->timer_fd >= 0)
		close(ctx->timer_fd);
	if (ctx->mcast_tx_fd >= 0)
		close(ctx->mcast_tx_fd);
	if (ctx->mem_ctrl_fd >= 0)
		close(ctx->mem_ctrl_fd);
	if (ctx->igw_ctrl_fd >= 0)
		close(ctx->igw_ctrl_fd);
	if (ctx->igw_data_fd >= 0)
		close(ctx->igw_data_fd);
	free(ctx);
	return ret;
}
