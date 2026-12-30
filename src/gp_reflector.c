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
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define REF_BATCH		64
#define REF_MAX_DRAIN_BATCHES	4	/* 256 pkts/wakeup cap (FM-19) */
#define REF_CTRL_MAX_DRAIN	256
#define REF_MAX_EVENTS		16
#define REF_PKT_BUF_SIZE	(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)
#define REF_GW_HASH_SIZE	8192U	/* power of 2, >= 2 * GP_MAX_GATEWAYS */
#define REF_GW_HASH_MASK	(REF_GW_HASH_SIZE - 1U)
#define REF_SUB_HASH_SIZE	16384U	/* power of 2, multi-cluster groups */
#define REF_SUB_HASH_MASK	(REF_SUB_HASH_SIZE - 1U)

struct ref_chunk_asm {
	uint32_t		seq;
	uint8_t			total;
	uint8_t			mask;
	uint16_t		counts[GP_CTRL_MAX_CHUNKS];
	struct gp_group_key	chunks[GP_CTRL_MAX_CHUNKS][GP_CTRL_CHUNK_GROUPS];
};

struct ref_gateway {
	bool			active;
	uint32_t		cluster_id;
	uint32_t		gw_id;
	struct sockaddr_in	data_dst;
	struct sockaddr_in	ctrl_dst;
	uint64_t		last_seen_ms;
	struct gp_group_key	groups[GP_MAX_GROUPS];
	uint16_t		group_count;
	bool			is_bridge;
	bool			is_bridge_standby;
	struct ref_chunk_asm	*chunk_asm;	/* allocated only when chunk_total > 1 */
};

struct gw_hash_slot {
	bool		used;
	uint32_t	cluster_id;
	uint32_t	gw_id;
	uint16_t	gw_idx;
};

struct sub_group_slot {
	bool			used;
	uint32_t		cluster_id;
	struct gp_group_key	group;
	uint16_t		*gw_idxs;
	uint32_t		count;
	uint32_t		cap;
	uint32_t		rr_cursor;	/* fair fan-out offset (FM-17) */
};

struct reflector_stats {
	uint64_t rx_data_pkts;
	uint64_t tx_data_pkts;
	uint64_t rx_hb_pkts;
	uint64_t drop_bad_cluster;
	uint64_t drop_bad_frame;
	uint64_t drop_oversize;
	uint64_t drop_send_err;
};

struct reflector_ctx {
	struct gp_config	*cfg;
	int			data_fd;
	int			ctrl_fd;
	int			timer_fd;
	int			sig_fd;

	struct ref_gateway	gws[GP_MAX_GATEWAYS];
	struct gw_hash_slot	gw_hash[REF_GW_HASH_SIZE];
	struct sub_group_slot	sub_hash[REF_SUB_HASH_SIZE];
	size_t			active_gws;
	size_t			active_sub_groups;

	struct reflector_stats	stats;

	/* Pre-allocated batch buffers for recvmmsg / sendmmsg */
	struct mmsghdr		rx_msgs[REF_BATCH];
	struct iovec		rx_iov[REF_BATCH];
	struct sockaddr_in	rx_addrs[REF_BATCH];
	uint8_t			rx_bufs[REF_BATCH][REF_PKT_BUF_SIZE];

	struct mmsghdr		tx_msgs[GP_MAX_GATEWAYS];
	struct iovec		tx_iov[GP_MAX_GATEWAYS];
};

static uint32_t hash_u32_pair(uint32_t a, uint32_t b)
{
	uint64_t x = ((uint64_t)a << 32) | (uint64_t)b;

	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	x ^= x >> 33;
	return (uint32_t)x;
}

static uint32_t hash_sub_key(uint32_t cluster_id, struct gp_group_key g)
{
	uint32_t h1 = hash_u32_pair(cluster_id, g.ip);

	return hash_u32_pair(h1, (uint32_t)g.port);
}

static int gw_hash_find(const struct reflector_ctx *ctx,
			uint32_t cluster_id, uint32_t gw_id)
{
	uint32_t pos = hash_u32_pair(cluster_id, gw_id) & REF_GW_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_GW_HASH_SIZE; steps++) {
		const struct gw_hash_slot *s = &ctx->gw_hash[pos];

		if (!s->used)
			return -1;
		if (s->cluster_id == cluster_id && s->gw_id == gw_id)
			return (int)s->gw_idx;
		pos = (pos + 1U) & REF_GW_HASH_MASK;
	}
	return -1;
}

static bool gw_hash_insert(struct reflector_ctx *ctx,
			   uint32_t cluster_id, uint32_t gw_id,
			   uint16_t gw_idx)
{
	uint32_t pos = hash_u32_pair(cluster_id, gw_id) & REF_GW_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_GW_HASH_SIZE; steps++) {
		struct gw_hash_slot *s = &ctx->gw_hash[pos];

		if (!s->used) {
			s->used = true;
			s->cluster_id = cluster_id;
			s->gw_id = gw_id;
			s->gw_idx = gw_idx;
			return true;
		}
		if (s->cluster_id == cluster_id && s->gw_id == gw_id) {
			s->gw_idx = gw_idx;
			return true;
		}
		pos = (pos + 1U) & REF_GW_HASH_MASK;
	}
	return false;
}

static void gw_hash_delete(struct reflector_ctx *ctx,
			   uint32_t cluster_id, uint32_t gw_id)
{
	uint32_t pos = hash_u32_pair(cluster_id, gw_id) & REF_GW_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_GW_HASH_SIZE; steps++) {
		struct gw_hash_slot *s = &ctx->gw_hash[pos];

		if (!s->used)
			return;
		if (s->cluster_id == cluster_id && s->gw_id == gw_id) {
			uint32_t hole = pos;
			uint32_t cur = (hole + 1U) & REF_GW_HASH_MASK;

			while (ctx->gw_hash[cur].used) {
				uint32_t ideal =
					hash_u32_pair(ctx->gw_hash[cur].cluster_id,
						      ctx->gw_hash[cur].gw_id) &
					REF_GW_HASH_MASK;

				if (((cur - ideal) & REF_GW_HASH_MASK) >=
				    ((cur - hole) & REF_GW_HASH_MASK)) {
					ctx->gw_hash[hole] = ctx->gw_hash[cur];
					hole = cur;
				}
				cur = (cur + 1U) & REF_GW_HASH_MASK;
			}
			ctx->gw_hash[hole].used = false;
			return;
		}
		pos = (pos + 1U) & REF_GW_HASH_MASK;
	}
}

static struct sub_group_slot *sub_find(struct reflector_ctx *ctx,
				       uint32_t cluster_id,
				       struct gp_group_key g)
{
	uint32_t pos = hash_sub_key(cluster_id, g) & REF_SUB_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_SUB_HASH_SIZE; steps++) {
		struct sub_group_slot *s = &ctx->sub_hash[pos];

		if (!s->used)
			return NULL;
		if (s->cluster_id == cluster_id &&
		    gp_group_key_eq(&s->group, &g))
			return s;
		pos = (pos + 1U) & REF_SUB_HASH_MASK;
	}
	return NULL;
}

static struct sub_group_slot *sub_find_or_create(struct reflector_ctx *ctx,
						 uint32_t cluster_id,
						 struct gp_group_key g)
{
	uint32_t pos = hash_sub_key(cluster_id, g) & REF_SUB_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_SUB_HASH_SIZE; steps++) {
		struct sub_group_slot *s = &ctx->sub_hash[pos];

		if (!s->used) {
			s->used = true;
			s->cluster_id = cluster_id;
			s->group = g;
			s->gw_idxs = NULL;
			s->count = 0;
			s->cap = 0;
			s->rr_cursor = 0;
			ctx->active_sub_groups++;
			return s;
		}
		if (s->cluster_id == cluster_id &&
		    gp_group_key_eq(&s->group, &g))
			return s;
		pos = (pos + 1U) & REF_SUB_HASH_MASK;
	}
	return NULL;
}

static void sub_delete_slot(struct reflector_ctx *ctx, uint32_t pos)
{
	uint32_t hole = pos;
	uint32_t cur = (hole + 1U) & REF_SUB_HASH_MASK;

	free(ctx->sub_hash[hole].gw_idxs);
	ctx->sub_hash[hole].gw_idxs = NULL;
	ctx->sub_hash[hole].count = 0;
	ctx->sub_hash[hole].cap = 0;
	if (ctx->active_sub_groups > 0)
		ctx->active_sub_groups--;

	while (ctx->sub_hash[cur].used) {
		uint32_t ideal = hash_sub_key(ctx->sub_hash[cur].cluster_id,
					      ctx->sub_hash[cur].group) &
				 REF_SUB_HASH_MASK;

		if (((cur - ideal) & REF_SUB_HASH_MASK) >=
		    ((cur - hole) & REF_SUB_HASH_MASK)) {
			ctx->sub_hash[hole] = ctx->sub_hash[cur];
			hole = cur;
		}
		cur = (cur + 1U) & REF_SUB_HASH_MASK;
	}
	ctx->sub_hash[hole].used = false;
	ctx->sub_hash[hole].gw_idxs = NULL;
	ctx->sub_hash[hole].count = 0;
	ctx->sub_hash[hole].cap = 0;
}

static void sub_add_member(struct reflector_ctx *ctx, uint32_t cluster_id,
			   struct gp_group_key g, uint16_t gw_idx)
{
	struct sub_group_slot *s = sub_find_or_create(ctx, cluster_id, g);
	uint32_t i;

	if (!s) {
		gp_warn("subscriber group table full (%u)", REF_SUB_HASH_SIZE);
		return;
	}
	for (i = 0; i < s->count; i++) {
		if (s->gw_idxs[i] == gw_idx)
			return;
	}
	if (s->count == s->cap) {
		uint32_t new_cap = (s->cap == 0) ? 8U : s->cap * 2U;
		uint16_t *p = realloc(s->gw_idxs, new_cap * sizeof(uint16_t));

		if (!p) {
			gp_err("OOM growing subscriber list");
			return;
		}
		s->gw_idxs = p;
		s->cap = new_cap;
	}
	s->gw_idxs[s->count++] = gw_idx;
}

static void sub_remove_member(struct reflector_ctx *ctx, uint32_t cluster_id,
			      struct gp_group_key g, uint16_t gw_idx)
{
	uint32_t pos = hash_sub_key(cluster_id, g) & REF_SUB_HASH_MASK;
	uint32_t steps;

	for (steps = 0; steps < REF_SUB_HASH_SIZE; steps++) {
		struct sub_group_slot *s = &ctx->sub_hash[pos];
		uint32_t i;

		if (!s->used)
			return;
		if (s->cluster_id == cluster_id &&
		    gp_group_key_eq(&s->group, &g)) {
			for (i = 0; i < s->count; i++) {
				if (s->gw_idxs[i] == gw_idx) {
					s->gw_idxs[i] = s->gw_idxs[s->count - 1];
					s->count--;
					break;
				}
			}
			if (s->count == 0)
				sub_delete_slot(ctx, pos);
			return;
		}
		pos = (pos + 1U) & REF_SUB_HASH_MASK;
	}
}

static void detach_gw_groups(struct reflector_ctx *ctx, uint16_t gw_idx)
{
	struct ref_gateway *gw = &ctx->gws[gw_idx];
	uint16_t i;

	for (i = 0; i < gw->group_count; i++)
		sub_remove_member(ctx, gw->cluster_id, gw->groups[i], gw_idx);
	gw->group_count = 0;
}

static void deactivate_gw(struct reflector_ctx *ctx, uint16_t gw_idx)
{
	struct ref_gateway *gw = &ctx->gws[gw_idx];

	if (!gw->active)
		return;
	detach_gw_groups(ctx, gw_idx);
	gw_hash_delete(ctx, gw->cluster_id, gw->gw_id);
	free(gw->chunk_asm);
	gw->chunk_asm = NULL;
	gw->active = false;
	gw->is_bridge = false;
	gw->is_bridge_standby = false;
	if (ctx->active_gws > 0)
		ctx->active_gws--;
}

static bool group_in_list(const struct gp_group_key *groups, uint16_t count,
			  struct gp_group_key key)
{
	uint16_t i;

	for (i = 0; i < count; i++) {
		if (gp_group_key_eq(&groups[i], &key))
			return true;
	}
	return false;
}

static uint16_t collect_outside_interest(const struct reflector_ctx *ctx,
					 uint32_t cluster_id,
					 uint32_t exclude_gw_id,
					 struct gp_group_key *out,
					 uint16_t max_out)
{
	uint16_t n = 0;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS && n < max_out; i++) {
		const struct ref_gateway *gw = &ctx->gws[i];
		uint16_t g;

		if (!gw->active || gw->cluster_id != cluster_id)
			continue;
		if (gw->gw_id == exclude_gw_id || gw->is_bridge ||
		    gw->is_bridge_standby)
			continue;
		for (g = 0; g < gw->group_count && n < max_out; g++) {
			if (!group_in_list(out, n, gw->groups[g]))
				out[n++] = gw->groups[g];
		}
	}
	return n;
}

static void send_interest(struct reflector_ctx *ctx,
			  const struct ref_gateway *bridge)
{
	struct gp_group_key groups[GP_MAX_GROUPS];
	uint16_t total;
	uint8_t chunk_total;
	uint8_t c;
	uint32_t seq;

	total = collect_outside_interest(ctx, bridge->cluster_id, bridge->gw_id,
					 groups, GP_MAX_GROUPS);
	chunk_total = (total == 0) ? 1U :
		(uint8_t)((total + GP_CTRL_CHUNK_GROUPS - 1U) /
			  GP_CTRL_CHUNK_GROUPS);
	seq = (uint32_t)gp_now_ms();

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
		msg.cluster_id = bridge->cluster_id;
		msg.gw_id = bridge->gw_id;
		msg.seq = seq;
		msg.data_port = ctx->cfg->data_port;
		msg.type = GP_CTRL_INTEREST;
		msg.chunk_idx = c;
		msg.chunk_total = chunk_total;
		msg.group_count = cnt;
		if (cnt > 0)
			memcpy(msg.groups, &groups[off],
			       cnt * sizeof(struct gp_group_key));

		len = gp_encode_ctrl(buf, sizeof(buf), &msg);
		if (len == 0)
			continue;
		if (sendto(ctx->ctrl_fd, buf, len, 0,
			   (const struct sockaddr *)&bridge->ctrl_dst,
			   sizeof(bridge->ctrl_dst)) < 0)
			ctx->stats.drop_send_err++;
	}
}

static void notify_bridges(struct reflector_ctx *ctx, uint32_t cluster_id)
{
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		if (ctx->gws[i].active &&
		    (ctx->gws[i].is_bridge || ctx->gws[i].is_bridge_standby) &&
		    ctx->gws[i].cluster_id == cluster_id)
			send_interest(ctx, &ctx->gws[i]);
	}
}

static int find_or_alloc_gw(struct reflector_ctx *ctx,
			    uint32_t cluster_id, uint32_t gw_id)
{
	int idx = gw_hash_find(ctx, cluster_id, gw_id);
	size_t i;

	if (idx >= 0)
		return idx;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		if (!ctx->gws[i].active) {
			if (!gw_hash_insert(ctx, cluster_id, gw_id,
					    (uint16_t)i))
				return -1;
			return (int)i;
		}
	}
	return -1;
}

static void log_stats(const struct reflector_ctx *ctx)
{
	if (ctx->cfg->any_cluster) {
		gp_info("reflector stats: cluster=any active_gws=%zu "
			"sub_groups=%zu rx_data=%llu tx_data=%llu rx_hb=%llu "
			"drop_cluster=%llu drop_frame=%llu drop_oversize=%llu "
			"drop_tx=%llu",
			ctx->active_gws, ctx->active_sub_groups,
			(unsigned long long)ctx->stats.rx_data_pkts,
			(unsigned long long)ctx->stats.tx_data_pkts,
			(unsigned long long)ctx->stats.rx_hb_pkts,
			(unsigned long long)ctx->stats.drop_bad_cluster,
			(unsigned long long)ctx->stats.drop_bad_frame,
			(unsigned long long)ctx->stats.drop_oversize,
			(unsigned long long)ctx->stats.drop_send_err);
	} else {
		gp_info("reflector stats: cluster=%u active_gws=%zu "
			"sub_groups=%zu rx_data=%llu tx_data=%llu rx_hb=%llu "
			"drop_cluster=%llu drop_frame=%llu drop_oversize=%llu "
			"drop_tx=%llu",
			ctx->cfg->cluster_id, ctx->active_gws,
			ctx->active_sub_groups,
			(unsigned long long)ctx->stats.rx_data_pkts,
			(unsigned long long)ctx->stats.tx_data_pkts,
			(unsigned long long)ctx->stats.rx_hb_pkts,
			(unsigned long long)ctx->stats.drop_bad_cluster,
			(unsigned long long)ctx->stats.drop_bad_frame,
			(unsigned long long)ctx->stats.drop_oversize,
			(unsigned long long)ctx->stats.drop_send_err);
	}
}

static void apply_gw_groups(struct reflector_ctx *ctx, uint16_t gw_idx,
			    const struct gp_group_key *groups, uint16_t count)
{
	struct ref_gateway *gw = &ctx->gws[gw_idx];

	if (gw->group_count != count ||
	    (count > 0 &&
	     memcmp(gw->groups, groups,
		    count * sizeof(struct gp_group_key)) != 0)) {
		uint16_t k;

		detach_gw_groups(ctx, gw_idx);
		gw->group_count = count;
		if (count > 0) {
			memcpy(gw->groups, groups,
			       count * sizeof(struct gp_group_key));
			for (k = 0; k < count; k++)
				sub_add_member(ctx, gw->cluster_id,
					       gw->groups[k], gw_idx);
		}
	}
}

static void send_hb_ack(struct reflector_ctx *ctx,
			const struct gp_ctrl_msg *hb,
			const struct sockaddr_in *src)
{
	struct gp_ctrl_msg ack;
	uint8_t ack_buf[GP_CTRL_HDR_LEN + GP_CTRL_GROUP_ENTRY_LEN];
	struct in_addr ref_ip;
	size_t ack_len;

	memset(&ack, 0, sizeof(ack));
	ack.cluster_id = hb->cluster_id;
	ack.gw_id = hb->gw_id;
	ack.seq = hb->seq;
	ack.data_port = ctx->cfg->data_port;
	ack.type = GP_CTRL_HB_ACK;
	ack.chunk_idx = 0;
	ack.chunk_total = 1;

	/*
	 * Advertise reflector's actual data-plane IP:port inside HB_ACK (FM-07)
	 * so gateways behind K8s ClusterIP / L4 VIPs can authenticate
	 * reflector-initiated fan-out packets.
	 */
	ref_ip = ctx->cfg->bind_addr;
	if (ref_ip.s_addr == htonl(INADDR_ANY)) {
		if (gp_route_src_ipv4(src->sin_addr, &ref_ip) < 0)
			ref_ip.s_addr = 0;
	}
	if (ref_ip.s_addr != 0) {
		ack.flags = GP_CTRL_FLAG_DATA_EP;
		ack.group_count = 1;
		ack.groups[0].ip = ntohl(ref_ip.s_addr);
		ack.groups[0].port = ctx->cfg->data_port;
	}

	ack_len = gp_encode_ctrl(ack_buf, sizeof(ack_buf), &ack);
	if (ack_len > 0) {
		if (sendto(ctx->ctrl_fd, ack_buf, ack_len, 0,
			   (const struct sockaddr *)src, sizeof(*src)) < 0)
			ctx->stats.drop_send_err++;
	}
}

static void handle_ctrl(struct reflector_ctx *ctx)
{
	uint8_t buf[GP_CTRL_BUF_MAX];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < REF_CTRL_MAX_DRAIN; budget++) {
		struct gp_ctrl_msg msg;
		struct ref_gateway *gw;
		int gw_idx;
		char ip_str[INET_ADDRSTRLEN];

		slen = sizeof(src);
		n = recvfrom(ctx->ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("ctrl recvfrom failed: %s", strerror(errno));
			break;
		}

		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0 ||
		    msg.type != GP_CTRL_HB || msg.gw_id == 0 ||
		    msg.data_port == 0) {
			ctx->stats.drop_bad_frame++;
			continue;
		}

		if (!ctx->cfg->any_cluster &&
		    msg.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.drop_bad_cluster++;
			inet_ntop(AF_INET, &src.sin_addr, ip_str,
				  sizeof(ip_str));
			gp_warn("rejecting heartbeat from %s gw=%u: "
				"cluster_id=%u != %u",
				ip_str, msg.gw_id, msg.cluster_id,
				ctx->cfg->cluster_id);
			continue;
		}

		ctx->stats.rx_hb_pkts++;

		gw_idx = find_or_alloc_gw(ctx, msg.cluster_id, msg.gw_id);
		if (gw_idx < 0) {
			gp_warn("gateway table full (%u); dropping cluster=%u gw=%u",
				GP_MAX_GATEWAYS, msg.cluster_id, msg.gw_id);
			continue;
		}
		gw = &ctx->gws[gw_idx];

		if (!gw->active) {
			inet_ntop(AF_INET, &src.sin_addr, ip_str,
				  sizeof(ip_str));
			gp_info("gateway joined: cluster=%u gw=%u endpoint=%s:%u groups=%u",
				msg.cluster_id, msg.gw_id, ip_str,
				msg.data_port, msg.group_count);
			gw->active = true;
			gw->cluster_id = msg.cluster_id;
			gw->gw_id = msg.gw_id;
			gw->group_count = 0;
			gw->chunk_asm = NULL;
			ctx->active_gws++;
		} else {
			gp_debug("hb refresh: cluster=%u gw=%u seq=%u chunk=%u/%u groups=%u",
				 msg.cluster_id, msg.gw_id, msg.seq,
				 msg.chunk_idx, msg.chunk_total,
				 msg.group_count);
		}

		memset(&gw->data_dst, 0, sizeof(gw->data_dst));
		gw->data_dst.sin_family = AF_INET;
		gw->data_dst.sin_addr = src.sin_addr;
		gw->data_dst.sin_port = htons(msg.data_port);
		gw->ctrl_dst = src;
		gw->is_bridge = (msg.flags & GP_CTRL_FLAG_BRIDGE) != 0;
		gw->is_bridge_standby =
			(msg.flags & GP_CTRL_FLAG_BRIDGE_STANDBY) != 0;
		gw->last_seen_ms = gp_now_ms();

		if (msg.chunk_total <= 1U) {
			apply_gw_groups(ctx, (uint16_t)gw_idx,
					msg.groups, msg.group_count);
			send_hb_ack(ctx, &msg, &src);
			notify_bridges(ctx, msg.cluster_id);
		} else {
			/* Multi-chunk GPC2 heartbeat reassembly (FM-09) */
			struct ref_chunk_asm *ca;
			uint8_t full_mask;

			if (msg.group_count > GP_CTRL_CHUNK_GROUPS) {
				ctx->stats.drop_bad_frame++;
				continue;
			}
			if (!gw->chunk_asm) {
				gw->chunk_asm = calloc(1, sizeof(*gw->chunk_asm));
				if (!gw->chunk_asm) {
					gp_err("OOM allocating chunk assembler");
					continue;
				}
			}
			ca = gw->chunk_asm;
			if (ca->seq != msg.seq || ca->total != msg.chunk_total) {
				ca->seq = msg.seq;
				ca->total = msg.chunk_total;
				ca->mask = 0;
			}
			ca->counts[msg.chunk_idx] = msg.group_count;
			if (msg.group_count > 0) {
				memcpy(ca->chunks[msg.chunk_idx], msg.groups,
				       msg.group_count *
				       sizeof(struct gp_group_key));
			}
			ca->mask |= (uint8_t)(1U << msg.chunk_idx);

			full_mask = (uint8_t)((1U << ca->total) - 1U);
			if (ca->mask == full_mask) {
				struct gp_group_key assembled[GP_MAX_GROUPS];
				uint16_t total_groups = 0;
				uint8_t c;

				for (c = 0; c < ca->total; c++) {
					uint16_t cnt = ca->counts[c];

					if ((uint32_t)total_groups + cnt >
					    GP_MAX_GROUPS)
						cnt = (uint16_t)(GP_MAX_GROUPS -
								 total_groups);
					if (cnt > 0) {
						memcpy(&assembled[total_groups],
						       ca->chunks[c],
						       cnt * sizeof(struct gp_group_key));
						total_groups = (uint16_t)(total_groups + cnt);
					}
				}
				ca->mask = 0;
				apply_gw_groups(ctx, (uint16_t)gw_idx,
						assembled, total_groups);
				send_hb_ack(ctx, &msg, &src);
				notify_bridges(ctx, msg.cluster_id);
			}
		}
	}
}

static bool gw_matches_src(const struct ref_gateway *gw,
			   const struct sockaddr_in *src)
{
	return gw->active &&
	       gw->data_dst.sin_addr.s_addr == src->sin_addr.s_addr &&
	       gw->data_dst.sin_port == src->sin_port;
}

static bool gw_already_queued(struct reflector_ctx *ctx, unsigned int tx_cnt,
			      const struct sockaddr_in *dst)
{
	unsigned int i;

	for (i = 0; i < tx_cnt; i++) {
		const struct sockaddr_in *queued =
			ctx->tx_msgs[i].msg_hdr.msg_name;

		if (queued &&
		    queued->sin_addr.s_addr == dst->sin_addr.s_addr &&
		    queued->sin_port == dst->sin_port)
			return true;
	}
	return false;
}

static void fanout_slot(struct reflector_ctx *ctx, uint8_t *pkt, size_t pkt_len,
			struct sub_group_slot *sub,
			const struct sockaddr_in *src, unsigned int *tx_cnt)
{
	uint32_t i;
	uint32_t start;

	if (!sub || sub->count == 0)
		return;

	start = sub->rr_cursor % sub->count;
	sub->rr_cursor = (start + 1U) % sub->count;
	for (i = 0; i < sub->count; i++) {
		uint32_t pos = (start + i) % sub->count;
		struct ref_gateway *gw = &ctx->gws[sub->gw_idxs[pos]];

		if (!gw->active)
			continue;
		if (gw_matches_src(gw, src))
			continue;
		if (gw_already_queued(ctx, *tx_cnt, &gw->data_dst))
			continue;

		ctx->tx_iov[*tx_cnt].iov_base = pkt;
		ctx->tx_iov[*tx_cnt].iov_len = pkt_len;
		memset(&ctx->tx_msgs[*tx_cnt], 0, sizeof(ctx->tx_msgs[*tx_cnt]));
		ctx->tx_msgs[*tx_cnt].msg_hdr.msg_name = &gw->data_dst;
		ctx->tx_msgs[*tx_cnt].msg_hdr.msg_namelen = sizeof(gw->data_dst);
		ctx->tx_msgs[*tx_cnt].msg_hdr.msg_iov = &ctx->tx_iov[*tx_cnt];
		ctx->tx_msgs[*tx_cnt].msg_hdr.msg_iovlen = 1;
		(*tx_cnt)++;
	}
}

static void fanout_packet(struct reflector_ctx *ctx,
			  uint8_t *pkt, size_t pkt_len,
			  const struct gp_vxlan_pkt *vx,
			  const struct sockaddr_in *src)
{
	struct gp_group_key key = {
		.ip = vx->group_ip,
		.port = vx->group_port,
	};
	struct gp_group_key any = {
		.ip = vx->group_ip,
		.port = 0,
	};
	unsigned int tx_cnt = 0;

	if (key.port == 0) {
		size_t i;

		/* Later fragments have no UDP port: deliver to every
		 * subscriber of this group IP.
		 */
		for (i = 0; i < GP_MAX_GATEWAYS; i++) {
			struct ref_gateway *gw = &ctx->gws[i];
			uint16_t g;
			bool want = false;

			if (!gw->active || gw->cluster_id != vx->vni)
				continue;
			if (gw_matches_src(gw, src))
				continue;
			for (g = 0; g < gw->group_count; g++) {
				if (gw->groups[g].ip == vx->group_ip) {
					want = true;
					break;
				}
			}
			if (!want || gw_already_queued(ctx, tx_cnt, &gw->data_dst))
				continue;
			ctx->tx_iov[tx_cnt].iov_base = pkt;
			ctx->tx_iov[tx_cnt].iov_len = pkt_len;
			memset(&ctx->tx_msgs[tx_cnt], 0,
			       sizeof(ctx->tx_msgs[tx_cnt]));
			ctx->tx_msgs[tx_cnt].msg_hdr.msg_name = &gw->data_dst;
			ctx->tx_msgs[tx_cnt].msg_hdr.msg_namelen =
				sizeof(gw->data_dst);
			ctx->tx_msgs[tx_cnt].msg_hdr.msg_iov =
				&ctx->tx_iov[tx_cnt];
			ctx->tx_msgs[tx_cnt].msg_hdr.msg_iovlen = 1;
			tx_cnt++;
		}
	} else {
		fanout_slot(ctx, pkt, pkt_len, sub_find(ctx, vx->vni, key), src,
			    &tx_cnt);
		fanout_slot(ctx, pkt, pkt_len, sub_find(ctx, vx->vni, any), src,
			    &tx_cnt);
	}

	if (tx_cnt == 0) {
		gp_trace("fanout: cluster=%u group=%08x:%u len=%u targets=0",
			 vx->vni, vx->group_ip, vx->group_port, vx->ip_len);
		return;
	}

	gp_trace("fanout: cluster=%u group=%08x:%u len=%u targets=%u",
		 vx->vni, vx->group_ip, vx->group_port, vx->ip_len, tx_cnt);

	{
		unsigned int sent_total = 0;

		while (sent_total < tx_cnt) {
			int sent = sendmmsg(ctx->data_fd,
					    &ctx->tx_msgs[sent_total],
					    tx_cnt - sent_total, 0);
			if (sent < 0) {
				if (errno == EINTR)
					continue;
				ctx->stats.drop_send_err +=
					(tx_cnt - sent_total);
				break;
			}
			ctx->stats.tx_data_pkts += (uint64_t)sent;
			sent_total += (unsigned int)sent;
		}
	}
}

static void handle_data(struct reflector_ctx *ctx)
{
	unsigned int batch;

	for (batch = 0; batch < REF_MAX_DRAIN_BATCHES; batch++) {
		int n;
		int i;

		for (i = 0; i < REF_BATCH; i++) {
			ctx->rx_iov[i].iov_base = ctx->rx_bufs[i];
			ctx->rx_iov[i].iov_len = sizeof(ctx->rx_bufs[i]);
			memset(&ctx->rx_msgs[i], 0, sizeof(ctx->rx_msgs[i]));
			ctx->rx_msgs[i].msg_hdr.msg_name = &ctx->rx_addrs[i];
			ctx->rx_msgs[i].msg_hdr.msg_namelen =
				sizeof(ctx->rx_addrs[i]);
			ctx->rx_msgs[i].msg_hdr.msg_iov = &ctx->rx_iov[i];
			ctx->rx_msgs[i].msg_hdr.msg_iovlen = 1;
		}

		n = recvmmsg(ctx->data_fd, ctx->rx_msgs, REF_BATCH,
			     MSG_DONTWAIT, NULL);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("data recvmmsg failed: %s", strerror(errno));
			break;
		}
		if (n == 0)
			break;

		for (i = 0; i < n; i++) {
			struct gp_vxlan_pkt vx;
			size_t len = ctx->rx_msgs[i].msg_len;

			if (gp_vxlan_decode(ctx->rx_bufs[i], len, &vx) < 0) {
				ctx->stats.drop_bad_frame++;
				continue;
			}
			if (!ctx->cfg->any_cluster &&
			    vx.vni != ctx->cfg->cluster_id) {
				ctx->stats.drop_bad_cluster++;
				continue;
			}
			if (vx.ip_len > ctx->cfg->max_payload) {
				ctx->stats.drop_oversize++;
				continue;
			}

			ctx->stats.rx_data_pkts++;
			fanout_packet(ctx, ctx->rx_bufs[i], len, &vx,
				      &ctx->rx_addrs[i]);
		}
	}
}

static void expire_gateways(struct reflector_ctx *ctx)
{
	uint64_t now = gp_now_ms();
	uint64_t timeout_ms = (uint64_t)ctx->cfg->hb_interval_ms *
			      (uint64_t)ctx->cfg->hb_miss_limit;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		struct ref_gateway *gw = &ctx->gws[i];

		if (!gw->active)
			continue;
		if (now - gw->last_seen_ms > timeout_ms) {
			char ip_str[INET_ADDRSTRLEN];

			inet_ntop(AF_INET, &gw->data_dst.sin_addr,
				  ip_str, sizeof(ip_str));
			gp_info("gateway expired: cluster=%u gw=%u endpoint=%s:%u",
				gw->cluster_id, gw->gw_id, ip_str,
				ntohs(gw->data_dst.sin_port));
			deactivate_gw(ctx, (uint16_t)i);
		}
	}
}

static void reload_config(struct reflector_ctx *ctx)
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

	if (new_cfg->role != GP_ROLE_REFLECTOR) {
		gp_err("SIGHUP reload rejected: role changed from reflector to %s",
		       gp_role_name(new_cfg->role));
		free(new_cfg);
		return;
	}

	if (new_cfg->bind_addr.s_addr != ctx->cfg->bind_addr.s_addr ||
	    new_cfg->data_port != ctx->cfg->data_port ||
	    new_cfg->ctrl_port != ctx->cfg->ctrl_port) {
		gp_warn("SIGHUP: bind_addr/data_port/ctrl_port changes require restart");
	}

	ctx->cfg->any_cluster = new_cfg->any_cluster;
	ctx->cfg->cluster_id = new_cfg->cluster_id;
	ctx->cfg->max_payload = new_cfg->max_payload;
	ctx->cfg->hb_miss_limit = new_cfg->hb_miss_limit;
	ctx->cfg->log_level = new_cfg->log_level;
	gp_log_set_level(new_cfg->log_level);

	if (new_cfg->hb_interval_ms != ctx->cfg->hb_interval_ms) {
		uint32_t tick_ms;

		ctx->cfg->hb_interval_ms = new_cfg->hb_interval_ms;
		tick_ms = (ctx->cfg->hb_interval_ms / 2U > 0) ?
			  (ctx->cfg->hb_interval_ms / 2U) : 50U;
		(void)gp_timerfd_set_ms(ctx->timer_fd, tick_ms);
	}

	/* If switched to single-cluster mode, prune gateways from other clusters */
	if (!ctx->cfg->any_cluster) {
		for (i = 0; i < GP_MAX_GATEWAYS; i++) {
			if (ctx->gws[i].active &&
			    ctx->gws[i].cluster_id != ctx->cfg->cluster_id)
				deactivate_gw(ctx, (uint16_t)i);
		}
	}

	gp_info("SIGHUP reloaded reflector config: cluster=%s max_payload=%u "
		"timeout=%ums log_level=%s",
		ctx->cfg->any_cluster ? "any" : "fixed",
		ctx->cfg->max_payload,
		ctx->cfg->hb_interval_ms * ctx->cfg->hb_miss_limit,
		gp_log_level_name(gp_log_get_level()));

	free(new_cfg);
}

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static void free_sub_table(struct reflector_ctx *ctx)
{
	size_t i;

	for (i = 0; i < REF_SUB_HASH_SIZE; i++) {
		if (ctx->sub_hash[i].used) {
			free(ctx->sub_hash[i].gw_idxs);
			ctx->sub_hash[i].gw_idxs = NULL;
			ctx->sub_hash[i].used = false;
		}
	}
}

int gp_run_reflector(struct gp_config *cfg)
{
	struct reflector_ctx *ctx;
	struct epoll_event events[REF_MAX_EVENTS];
	char ip_str[INET_ADDRSTRLEN];
	int epfd = -1;
	int ret = 0;
	bool running = true;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		gp_err("OOM allocating reflector context");
		return -ENOMEM;
	}

	ctx->cfg = cfg;
	ctx->data_fd = -1;
	ctx->ctrl_fd = -1;
	ctx->timer_fd = -1;
	ctx->sig_fd = -1;

	ctx->data_fd = gp_udp_open_bind(cfg->bind_addr, cfg->data_port,
					true, NULL);
	if (ctx->data_fd < 0) {
		ret = ctx->data_fd;
		goto out;
	}

	ctx->ctrl_fd = gp_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
					true, NULL);
	if (ctx->ctrl_fd < 0) {
		ret = ctx->ctrl_fd;
		goto out;
	}

	ctx->timer_fd = gp_timerfd_create_ms(cfg->hb_interval_ms / 2U > 0 ?
					     cfg->hb_interval_ms / 2U : 50U);
	if (ctx->timer_fd < 0) {
		ret = ctx->timer_fd;
		goto out;
	}

	ctx->sig_fd = gp_signalfd_create();
	if (ctx->sig_fd < 0) {
		ret = ctx->sig_fd;
		goto out;
	}

	epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0) {
		ret = -errno;
		gp_err("epoll_create1 failed: %s", strerror(errno));
		goto out;
	}

	if (add_epoll(epfd, ctx->data_fd) < 0 ||
	    add_epoll(epfd, ctx->ctrl_fd) < 0 ||
	    add_epoll(epfd, ctx->timer_fd) < 0 ||
	    add_epoll(epfd, ctx->sig_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl failed: %s", strerror(errno));
		goto out;
	}

	inet_ntop(AF_INET, &cfg->bind_addr, ip_str, sizeof(ip_str));
	if (cfg->any_cluster) {
		gp_info("reflector started: cluster=any bind=%s data_port=%u "
			"ctrl_port=%u max_payload=%u timeout=%ums "
			"max_gws=%u log_level=%s",
			ip_str, cfg->data_port, cfg->ctrl_port,
			cfg->max_payload,
			cfg->hb_interval_ms * cfg->hb_miss_limit,
			GP_MAX_GATEWAYS,
			gp_log_level_name(gp_log_get_level()));
	} else {
		gp_info("reflector started: cluster=%u bind=%s data_port=%u "
			"ctrl_port=%u max_payload=%u timeout=%ums "
			"max_gws=%u log_level=%s",
			cfg->cluster_id, ip_str, cfg->data_port, cfg->ctrl_port,
			cfg->max_payload,
			cfg->hb_interval_ms * cfg->hb_miss_limit,
			GP_MAX_GATEWAYS,
			gp_log_level_name(gp_log_get_level()));
	}

	gp_sd_notify_ready();

	while (running) {
		int nfds = epoll_wait(epfd, events, REF_MAX_EVENTS, -1);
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

			if (fd == ctx->data_fd) {
				handle_data(ctx);
			} else if (fd == ctx->ctrl_fd) {
				handle_ctrl(ctx);
			} else if (fd == ctx->timer_fd) {
				uint64_t ticks;

				if (read(ctx->timer_fd, &ticks,
					 sizeof(ticks)) > 0)
					expire_gateways(ctx);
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
	{
		size_t g;

		for (g = 0; g < GP_MAX_GATEWAYS; g++) {
			free(ctx->gws[g].chunk_asm);
			ctx->gws[g].chunk_asm = NULL;
		}
	}
	free_sub_table(ctx);
	if (epfd >= 0)
		close(epfd);
	if (ctx->sig_fd >= 0)
		close(ctx->sig_fd);
	if (ctx->timer_fd >= 0)
		close(ctx->timer_fd);
	if (ctx->ctrl_fd >= 0)
		close(ctx->ctrl_fd);
	if (ctx->data_fd >= 0)
		close(ctx->data_fd);
	free(ctx);
	return ret;
}
