/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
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

#define BR_MAX_EVENTS		32
#define BR_MAX_DRAIN		256
#define BR_PKT_BUF_SIZE		(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)

struct br_group {
	bool			active;
	bool			outside;	/* join Cilium / capture for export */
	bool			cluster;	/* advertise to reflector */
	bool			raw;		/* port 0: capture every UDP port */
	struct gp_group_key	key;
	int			rx_fd;
	struct sockaddr_in	mcast_dst;
};

struct br_chunk_asm {
	uint32_t		seq;
	uint8_t			total;
	uint8_t			mask;
	uint16_t		counts[GP_CTRL_MAX_CHUNKS];
	struct gp_group_key	chunks[GP_CTRL_MAX_CHUNKS][GP_CTRL_CHUNK_GROUPS];
};

struct bridge_stats {
	uint64_t local_rx_pkts;
	uint64_t local_tx_pkts;
	uint64_t igw_rx_pkts;
	uint64_t igw_tx_pkts;
	uint64_t loop_drops;
	uint64_t oversize_drops;
	uint64_t tx_errors;
};

struct bridge_ctx {
	struct gp_config	*cfg;
	int			epfd;
	int			igw_data_fd;
	int			igw_ctrl_fd;
	int			pub_fd;
	int			health_fd;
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
	uint32_t		missed_acks;
	bool			hb_inflight;

	bool			forwarding;	/* false while idle standby */
	uint32_t		peer_misses;
	bool			peer_pong;
	bool			peer_seen;
	uint64_t		start_ms;

	struct br_group		groups[GP_MAX_GROUPS];
	size_t			active_group_count;
	struct gp_group_key	outside[GP_MAX_GROUPS];
	uint16_t		outside_count;
	struct gp_group_key	cluster[GP_MAX_GROUPS];
	uint64_t		cluster_seen_ms[GP_MAX_GROUPS];
	uint16_t		cluster_count;
	struct br_chunk_asm	interest_asm;

	struct bridge_stats	stats;
	uint8_t			rx_buf[BR_PKT_BUF_SIZE];
	uint8_t			frame_buf[BR_PKT_BUF_SIZE];
};

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static bool key_in_list(const struct gp_group_key *list, uint16_t count,
			struct gp_group_key key)
{
	uint16_t i;

	for (i = 0; i < count; i++) {
		if (gp_group_key_eq(&list[i], &key))
			return true;
	}
	return false;
}

static struct br_group *find_group(struct bridge_ctx *ctx,
				   struct gp_group_key key)
{
	size_t i;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active &&
		    gp_group_key_eq(&ctx->groups[i].key, &key))
			return &ctx->groups[i];
	}
	return NULL;
}

static void close_group(struct bridge_ctx *ctx, struct br_group *g)
{
	if (!g->active)
		return;
	if (g->rx_fd >= 0) {
		epoll_ctl(ctx->epfd, EPOLL_CTL_DEL, g->rx_fd, NULL);
		close(g->rx_fd);
		g->rx_fd = -1;
	}
	g->active = false;
	if (ctx->active_group_count > 0)
		ctx->active_group_count--;
}

static int open_outside_group(struct bridge_ctx *ctx, struct gp_group_key key)
{
	struct br_group *g = find_group(ctx, key);
	struct in_addr grp;
	size_t i;

	if (g) {
		g->outside = true;
		return 0;
	}

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (!ctx->groups[i].active) {
			g = &ctx->groups[i];
			break;
		}
	}
	if (!g) {
		gp_err("bridge group table full");
		return -ENOSPC;
	}

	grp.s_addr = htonl(key.ip);
	memset(g, 0, sizeof(*g));
	if (key.port == 0) {
		struct ip_mreqn mreq;
		int fd = socket(AF_INET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
				IPPROTO_UDP);

		if (fd < 0)
			return -errno;
		memset(&mreq, 0, sizeof(mreq));
		mreq.imr_multiaddr = grp;
		mreq.imr_address = ctx->mcast_iface_ip;
		mreq.imr_ifindex = (int)ctx->mcast_ifindex;
		if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
			       &mreq, sizeof(mreq)) < 0) {
			int saved = errno;

			close(fd);
			return -saved;
		}
		g->rx_fd = fd;
		g->raw = true;
	} else {
		g->rx_fd = gp_mcast_open_rx(grp, key.port, ctx->mcast_iface_ip,
					    ctx->mcast_ifindex);
		if (g->rx_fd < 0)
			return g->rx_fd;
	}
	if (add_epoll(ctx->epfd, g->rx_fd) < 0) {
		int saved = errno;

		close(g->rx_fd);
		return -saved;
	}

	g->active = true;
	g->outside = true;
	g->key = key;
	memset(&g->mcast_dst, 0, sizeof(g->mcast_dst));
	g->mcast_dst.sin_family = AF_INET;
	g->mcast_dst.sin_addr = grp;
	g->mcast_dst.sin_port = htons(key.port);
	ctx->active_group_count++;
	gp_info("bridge joined Cilium group %08x:%u", key.ip, key.port);
	return 0;
}

static void apply_membership(struct bridge_ctx *ctx)
{
	size_t i;
	uint16_t k;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		struct br_group *g = &ctx->groups[i];

		if (!g->active)
			continue;
		g->outside = key_in_list(ctx->outside, ctx->outside_count,
					 g->key);
		g->cluster = key_in_list(ctx->cluster, ctx->cluster_count,
					 g->key);
		if (!g->outside)
			close_group(ctx, g);
	}

	if (!ctx->forwarding)
		return;

	for (k = 0; k < ctx->outside_count; k++)
		(void)open_outside_group(ctx, ctx->outside[k]);

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (ctx->groups[i].active)
			ctx->groups[i].cluster =
				key_in_list(ctx->cluster, ctx->cluster_count,
					    ctx->groups[i].key);
	}
}

static bool resolve_reflector_slot(struct bridge_ctx *ctx, int slot)
{
	struct gp_reflector_ep *ep = &ctx->cfg->reflectors[slot];
	struct in_addr ip;

	if (!ep->configured)
		return false;
	if (gp_resolve_ipv4(ep->host, &ip) < 0)
		return false;

	memset(&ctx->ref_data_addr[slot], 0, sizeof(ctx->ref_data_addr[slot]));
	ctx->ref_data_addr[slot].sin_family = AF_INET;
	ctx->ref_data_addr[slot].sin_addr = ip;
	ctx->ref_data_addr[slot].sin_port = htons(ep->data_port);

	memset(&ctx->ref_ctrl_addr[slot], 0, sizeof(ctx->ref_ctrl_addr[slot]));
	ctx->ref_ctrl_addr[slot].sin_family = AF_INET;
	ctx->ref_ctrl_addr[slot].sin_addr = ip;
	ctx->ref_ctrl_addr[slot].sin_port = htons(ep->ctrl_port);
	ctx->ref_resolved[slot] = true;
	return true;
}

static void send_heartbeat(struct bridge_ctx *ctx)
{
	struct gp_group_key all[GP_MAX_GROUPS];
	uint16_t total = 0;
	uint8_t chunk_total;
	uint8_t c;
	uint32_t seq;
	uint16_t i;

	if (!ctx->ref_resolved[ctx->active_ref] &&
	    !resolve_reflector_slot(ctx, ctx->active_ref))
		return;

	if (ctx->forwarding) {
		for (i = 0; i < ctx->cluster_count; i++)
			all[total++] = ctx->cluster[i];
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
		if (ctx->forwarding)
			msg.flags = GP_CTRL_FLAG_BRIDGE;
		else
			msg.flags = GP_CTRL_FLAG_BRIDGE_STANDBY;
		if (cnt > 0)
			memcpy(msg.groups, &all[off],
			       cnt * sizeof(struct gp_group_key));

		len = gp_encode_ctrl(buf, sizeof(buf), &msg);
		if (len == 0)
			continue;
		if (sendto(ctx->igw_ctrl_fd, buf, len, 0,
			   (struct sockaddr *)&ctx->ref_ctrl_addr[ctx->active_ref],
			   sizeof(ctx->ref_ctrl_addr[ctx->active_ref])) < 0)
			ctx->stats.tx_errors++;
	}
	ctx->hb_inflight = true;
}

static void apply_interest_groups(struct bridge_ctx *ctx,
				  const struct gp_group_key *groups,
				  uint16_t count)
{
	ctx->outside_count = count;
	if (count > 0)
		memcpy(ctx->outside, groups,
		       count * sizeof(struct gp_group_key));
	apply_membership(ctx);
}

static void handle_interest(struct bridge_ctx *ctx,
			    const struct gp_ctrl_msg *msg)
{
	if (msg->chunk_total <= 1U) {
		apply_interest_groups(ctx, msg->groups, msg->group_count);
		return;
	}

	if (msg->group_count > GP_CTRL_CHUNK_GROUPS)
		return;
	if (ctx->interest_asm.seq != msg->seq ||
	    ctx->interest_asm.total != msg->chunk_total) {
		ctx->interest_asm.seq = msg->seq;
		ctx->interest_asm.total = msg->chunk_total;
		ctx->interest_asm.mask = 0;
	}
	ctx->interest_asm.counts[msg->chunk_idx] = msg->group_count;
	if (msg->group_count > 0) {
		memcpy(ctx->interest_asm.chunks[msg->chunk_idx], msg->groups,
		       msg->group_count * sizeof(struct gp_group_key));
	}
	ctx->interest_asm.mask |= (uint8_t)(1U << msg->chunk_idx);

	if (ctx->interest_asm.mask ==
	    (uint8_t)((1U << ctx->interest_asm.total) - 1U)) {
		struct gp_group_key assembled[GP_MAX_GROUPS];
		uint16_t total = 0;
		uint8_t c;

		for (c = 0; c < ctx->interest_asm.total; c++) {
			uint16_t cnt = ctx->interest_asm.counts[c];

			if ((uint32_t)total + cnt > GP_MAX_GROUPS)
				cnt = (uint16_t)(GP_MAX_GROUPS - total);
			if (cnt > 0) {
				memcpy(&assembled[total],
				       ctx->interest_asm.chunks[c],
				       cnt * sizeof(struct gp_group_key));
				total = (uint16_t)(total + cnt);
			}
		}
		ctx->interest_asm.mask = 0;
		apply_interest_groups(ctx, assembled, total);
	}
}

static void handle_ctrl(struct bridge_ctx *ctx)
{
	uint8_t buf[GP_CTRL_BUF_MAX];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < BR_MAX_DRAIN; budget++) {
		struct gp_ctrl_msg msg;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}

		if (!ctx->ref_resolved[ctx->active_ref] ||
		    !gp_sockaddr_eq(&src,
				    &ctx->ref_ctrl_addr[ctx->active_ref]))
			continue;
		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0)
			continue;
		if (msg.cluster_id != ctx->cfg->cluster_id ||
		    msg.gw_id != ctx->gateway_id)
			continue;

		if (msg.type == GP_CTRL_HB_ACK) {
			if ((msg.flags & GP_CTRL_FLAG_DATA_EP) != 0 &&
			    msg.group_count >= 1 &&
			    msg.groups[0].ip != 0 &&
			    msg.groups[0].port != 0) {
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
		} else if (msg.type == GP_CTRL_INTEREST) {
			handle_interest(ctx, &msg);
		}
	}
}

static bool is_reflector_data(const struct bridge_ctx *ctx,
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

static void handle_igw_data(struct bridge_ctx *ctx)
{
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < BR_MAX_DRAIN; budget++) {
		struct gp_vxlan_pkt vx;
		struct gp_group_key key;
		struct gp_group_key any;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_data_fd, ctx->rx_buf, sizeof(ctx->rx_buf),
			     0, (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}

		if (!ctx->forwarding)
			continue;
		if (!is_reflector_data(ctx, &src))
			continue;
		if (gp_vxlan_decode(ctx->rx_buf, (size_t)n, &vx) < 0)
			continue;
		if (vx.vni != ctx->cfg->cluster_id)
			continue;
		if (vx.group_port == 0 ||
		    (vx.ip_pkt[6] & 0x20U) != 0 ||
		    !gp_l4_payload_ok(ctx->cfg->max_payload,
				      vx.udp_payload_len)) {
			ctx->stats.oversize_drops++;
			continue;
		}

		key.ip = vx.group_ip;
		key.port = vx.group_port;
		any.ip = vx.group_ip;
		any.port = 0;
		if (!key_in_list(ctx->cluster, ctx->cluster_count, key) &&
		    !key_in_list(ctx->cluster, ctx->cluster_count, any))
			continue;

		/* Inject without joining. A join would make the bridge a
		 * Cilium subscriber for a group that may have only pod
		 * members. The TX socket is enough to put 239 on the pod
		 * network.
		 */
		{
			struct sockaddr_in dst;

			memset(&dst, 0, sizeof(dst));
			dst.sin_family = AF_INET;
			dst.sin_addr.s_addr = htonl(key.ip);
			dst.sin_port = htons(key.port);
			if (sendto(ctx->mcast_tx_fd, vx.udp_payload,
				   vx.udp_payload_len,
				   0, (struct sockaddr *)&dst,
				   sizeof(dst)) < 0)
				ctx->stats.tx_errors++;
			else
				ctx->stats.local_tx_pkts++;
		}
		ctx->stats.igw_rx_pkts++;
	}
}

static void forward_to_reflector(struct bridge_ctx *ctx,
				 struct gp_group_key key,
				 const struct sockaddr_in *src,
				 const uint8_t *payload, size_t len)
{
	size_t frame_len;
	uint32_t src_ip;
	uint16_t src_port;

	if (!ctx->forwarding || !ctx->ref_resolved[ctx->active_ref])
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

static void handle_local_rx(struct bridge_ctx *ctx, struct br_group *g)
{
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;
	unsigned int budget;

	for (budget = 0; budget < BR_MAX_DRAIN; budget++) {
		slen = sizeof(src);
		n = recvfrom(g->rx_fd, ctx->rx_buf, sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}

		if (g->raw) {
			size_t ihl;
			size_t tot_len;
			uint16_t udp_len;
			uint32_t dst_ip;
			struct gp_group_key key;
			const uint8_t *ip = ctx->rx_buf;

			if (n < 28)
				continue;
			ihl = (size_t)(ip[0] & 0x0fU) * 4U;
			tot_len = ((size_t)ip[2] << 8) | (size_t)ip[3];
			if ((ip[0] >> 4) != 4U || ip[9] != 17U || ihl < 20U ||
			    tot_len < ihl + 8U || tot_len > (size_t)n)
				continue;
			dst_ip = ((uint32_t)ip[16] << 24) |
				 ((uint32_t)ip[17] << 16) |
				 ((uint32_t)ip[18] << 8) | (uint32_t)ip[19];
			if (dst_ip != g->key.ip)
				continue;
			udp_len = (uint16_t)(((uint16_t)ip[ihl + 4] << 8) |
					     ip[ihl + 5]);
			if (udp_len < 8U || ihl + udp_len > tot_len)
				continue;
			memset(&src, 0, sizeof(src));
			src.sin_family = AF_INET;
			src.sin_addr.s_addr = htonl(((uint32_t)ip[12] << 24) |
						    ((uint32_t)ip[13] << 16) |
						    ((uint32_t)ip[14] << 8) |
						    (uint32_t)ip[15]);
			src.sin_port = htons((uint16_t)(((uint16_t)ip[ihl] << 8) |
							ip[ihl + 1]));
			if (src.sin_addr.s_addr == ctx->mcast_iface_ip.s_addr &&
			    ntohs(src.sin_port) == ctx->mcast_tx_port) {
				ctx->stats.loop_drops++;
				continue;
			}
			if (!gp_l4_payload_ok(ctx->cfg->max_payload,
					      (size_t)(udp_len - 8U))) {
				ctx->stats.oversize_drops++;
				continue;
			}
			if (!g->outside)
				continue;
			key.ip = g->key.ip;
			key.port = (uint16_t)(((uint16_t)ip[ihl + 2] << 8) |
					      ip[ihl + 3]);
			ctx->stats.local_rx_pkts++;
			forward_to_reflector(ctx, key, &src, ip + ihl + 8U,
					     (size_t)(udp_len - 8U));
			continue;
		}

		if (src.sin_addr.s_addr == ctx->mcast_iface_ip.s_addr &&
		    ntohs(src.sin_port) == ctx->mcast_tx_port) {
			ctx->stats.loop_drops++;
			continue;
		}
		if (!gp_l4_payload_ok(ctx->cfg->max_payload, (size_t)n)) {
			ctx->stats.oversize_drops++;
			continue;
		}
		if (!g->outside)
			continue;

		ctx->stats.local_rx_pkts++;
		forward_to_reflector(ctx, g->key, &src, ctx->rx_buf, (size_t)n);
	}
}

static void add_cluster_group(struct bridge_ctx *ctx, struct gp_group_key key,
			      uint64_t now_ms)
{
	uint16_t i;

	for (i = 0; i < ctx->cluster_count; i++) {
		if (gp_group_key_eq(&ctx->cluster[i], &key)) {
			ctx->cluster_seen_ms[i] = now_ms;
			return;
		}
	}
	if (ctx->cluster_count >= GP_MAX_GROUPS)
		return;
	ctx->cluster[ctx->cluster_count] = key;
	ctx->cluster_seen_ms[ctx->cluster_count] = now_ms;
	ctx->cluster_count++;
}

static void expire_cluster_groups(struct bridge_ctx *ctx, uint64_t now_ms)
{
	uint16_t i = 0;
	uint64_t timeout = (uint64_t)ctx->cfg->hb_interval_ms *
			   (uint64_t)ctx->cfg->hb_miss_limit * 4ULL;

	if (timeout < 5000ULL)
		timeout = 5000ULL;

	while (i < ctx->cluster_count) {
		if (now_ms > ctx->cluster_seen_ms[i] &&
		    (now_ms - ctx->cluster_seen_ms[i]) > timeout) {
			ctx->cluster[i] = ctx->cluster[ctx->cluster_count - 1];
			ctx->cluster_seen_ms[i] =
				ctx->cluster_seen_ms[ctx->cluster_count - 1];
			ctx->cluster_count--;
		} else {
			i++;
		}
	}
}

static void handle_publish(struct bridge_ctx *ctx)
{
	uint8_t buf[GP_PUB_HDR_LEN +
		    GP_PUB_MAX_GROUPS * GP_PUB_GROUP_ENTRY_LEN];
	ssize_t n;
	unsigned int budget;
	bool changed = false;

	/* Rebuild cluster membership from the latest publishes this tick.
	 * Each datagram is a full snapshot from one node; union them by
	 * keeping groups seen since the last rebuild window.
	 */
	for (budget = 0; budget < BR_MAX_DRAIN; budget++) {
		struct gp_pub_msg msg;
		uint16_t i;

		n = recvfrom(ctx->pub_fd, buf, sizeof(buf), 0, NULL, NULL);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		if (gp_decode_pub(buf, (size_t)n, &msg) < 0)
			continue;
		for (i = 0; i < msg.group_count; i++) {
			struct gp_group_key key;

			if ((msg.groups[i].flags & GP_PUB_FLAG_POD_MEMBER) == 0)
				continue;
			if (msg.groups[i].port == 0)
				continue;
			key.ip = msg.groups[i].ip;
			key.port = msg.groups[i].port;
			if (!key_in_list(ctx->cluster, ctx->cluster_count,
					 key))
				changed = true;
			add_cluster_group(ctx, key, gp_now_ms());
		}
	}

	if (changed)
		apply_membership(ctx);
}

static void rebuild_cluster_from_static(struct bridge_ctx *ctx)
{
	size_t i;

	for (i = 0; i < ctx->cfg->group_count; i++) {
		struct gp_group_key key;

		key.ip = ntohl(ctx->cfg->groups[i].lan_group.s_addr);
		key.port = ctx->cfg->groups[i].port;
		add_cluster_group(ctx, key, gp_now_ms());
	}
}

static void handle_health(struct bridge_ctx *ctx)
{
	char buf[16];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		slen = sizeof(src);
		n = recvfrom(ctx->health_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		if (n >= 4 && memcmp(buf, "PING", 4) == 0 && ctx->forwarding) {
			(void)sendto(ctx->health_fd, "PONG", 4, 0,
				     (struct sockaddr *)&src, slen);
		} else if (n >= 4 && memcmp(buf, "PONG", 4) == 0) {
			ctx->peer_pong = true;
		}
	}
}

static void probe_peer(struct bridge_ctx *ctx)
{
	struct sockaddr_in dst;
	struct in_addr ip;
	char buf[16];
	ssize_t n;

	if (!ctx->cfg->bridge_standby)
		return;
	if (gp_resolve_ipv4(ctx->cfg->bridge_peer, &ip) < 0) {
		ctx->peer_misses++;
		goto maybe_promote;
	}

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr = ip;
	dst.sin_port = htons(ctx->cfg->health_port);
	(void)sendto(ctx->health_fd, "PING", 4, 0,
		     (struct sockaddr *)&dst, sizeof(dst));

	for (;;) {
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);

		n = recvfrom(ctx->health_fd, buf, sizeof(buf), MSG_DONTWAIT,
			     (struct sockaddr *)&src, &slen);
		if (n < 0)
			break;
		if (n >= 4 && memcmp(buf, "PONG", 4) == 0)
			ctx->peer_pong = true;
		else if (n >= 4 && memcmp(buf, "PING", 4) == 0 &&
			 ctx->forwarding)
			(void)sendto(ctx->health_fd, "PONG", 4, 0,
				     (struct sockaddr *)&src, slen);
	}
	if (ctx->peer_pong) {
		ctx->peer_pong = false;
		ctx->peer_seen = true;
		ctx->peer_misses = 0;
		if (ctx->forwarding) {
			gp_info("active bridge is healthy again; standby going idle");
			ctx->forwarding = false;
			apply_membership(ctx);
		}
		return;
	}
	ctx->peer_misses++;

maybe_promote:
	/* Give the active bridge time to bind health before the first
	 * failover. After the first PONG, normal miss limits apply.
	 */
	if (!ctx->peer_seen &&
	    gp_now_ms() - ctx->start_ms < 5000ULL)
		return;
	if (!ctx->forwarding &&
	    ctx->peer_misses >= ctx->cfg->hb_miss_limit) {
		gp_warn("active bridge missed %u health probes; standby taking over",
			ctx->peer_misses);
		ctx->forwarding = true;
		apply_membership(ctx);
	}
}

static void on_timer(struct bridge_ctx *ctx)
{
	if (ctx->hb_inflight) {
		ctx->missed_acks++;
		if (ctx->missed_acks >= ctx->cfg->hb_miss_limit &&
		    ctx->cfg->reflectors[1].configured) {
			ctx->active_ref = 1 - ctx->active_ref;
			ctx->missed_acks = 0;
			(void)resolve_reflector_slot(ctx, ctx->active_ref);
		}
	}
	probe_peer(ctx);
	expire_cluster_groups(ctx, gp_now_ms());
	rebuild_cluster_from_static(ctx);
	apply_membership(ctx);
	send_heartbeat(ctx);
}

int gp_run_bridge(struct gp_config *cfg)
{
	struct bridge_ctx *ctx;
	struct epoll_event events[BR_MAX_EVENTS];
	int ret = 0;
	bool running = true;
	size_t i;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return -ENOMEM;

	ctx->cfg = cfg;
	ctx->start_ms = gp_now_ms();
	ctx->epfd = -1;
	ctx->igw_data_fd = -1;
	ctx->igw_ctrl_fd = -1;
	ctx->pub_fd = -1;
	ctx->health_fd = -1;
	ctx->mcast_tx_fd = -1;
	ctx->timer_fd = -1;
	ctx->sig_fd = -1;
	for (i = 0; i < GP_MAX_GROUPS; i++)
		ctx->groups[i].rx_fd = -1;

	ctx->forwarding = !cfg->bridge_standby;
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
	ctx->pub_fd = gp_udp_open_bind(cfg->bind_addr, cfg->membership_port,
				       true, NULL);
	if (ctx->pub_fd < 0) {
		ret = ctx->pub_fd;
		goto out;
	}
	ctx->health_fd = gp_udp_open_bind(cfg->bind_addr, cfg->health_port,
					  true, NULL);
	if (ctx->health_fd < 0) {
		ret = ctx->health_fd;
		goto out;
	}

	ret = gp_iface_info(cfg->mcast_iface, &ctx->mcast_iface_ip,
			    &ctx->mcast_ifindex);
	if (ret < 0)
		goto out;

	ctx->mcast_tx_fd = gp_mcast_open_tx(ctx->mcast_iface_ip, 1, false,
					    &ctx->mcast_tx_port);
	if (ctx->mcast_tx_fd < 0) {
		ret = ctx->mcast_tx_fd;
		goto out;
	}

	ctx->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx->epfd < 0) {
		ret = -errno;
		goto out;
	}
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
	    add_epoll(ctx->epfd, ctx->pub_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->health_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->timer_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->sig_fd) < 0) {
		ret = -errno;
		goto out;
	}

	rebuild_cluster_from_static(ctx);
	apply_membership(ctx);

	gp_info("bridge started: cluster=%u gw=%u iface=%s forwarding=%d "
		"standby=%d membership_port=%u",
		cfg->cluster_id, ctx->gateway_id, cfg->mcast_iface,
		ctx->forwarding ? 1 : 0, cfg->bridge_standby ? 1 : 0,
		cfg->membership_port);
	gp_sd_notify_ready();
	send_heartbeat(ctx);

	while (running) {
		int nfds = epoll_wait(ctx->epfd, events, BR_MAX_EVENTS, -1);
		int e;

		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			break;
		}

		for (e = 0; e < nfds; e++) {
			int fd = events[e].data.fd;
			struct br_group *g = NULL;

			if (fd == ctx->igw_data_fd) {
				handle_igw_data(ctx);
			} else if (fd == ctx->igw_ctrl_fd) {
				handle_ctrl(ctx);
			} else if (fd == ctx->pub_fd) {
				handle_publish(ctx);
			} else if (fd == ctx->health_fd) {
				handle_health(ctx);
			} else if (fd == ctx->timer_fd) {
				uint64_t ticks;

				if (read(ctx->timer_fd, &ticks,
					 sizeof(ticks)) > 0)
					on_timer(ctx);
			} else if (fd == ctx->sig_fd) {
				struct signalfd_siginfo si;

				while (read(ctx->sig_fd, &si, sizeof(si)) ==
				       (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGUSR1) {
						gp_info("bridge stats: local_rx=%llu local_tx=%llu igw_rx=%llu igw_tx=%llu loops=%llu",
							(unsigned long long)ctx->stats.local_rx_pkts,
							(unsigned long long)ctx->stats.local_tx_pkts,
							(unsigned long long)ctx->stats.igw_rx_pkts,
							(unsigned long long)ctx->stats.igw_tx_pkts,
							(unsigned long long)ctx->stats.loop_drops);
					} else if (si.ssi_signo != SIGUSR2 &&
						   si.ssi_signo != SIGHUP) {
						running = false;
					}
				}
			} else {
				for (i = 0; i < GP_MAX_GROUPS; i++) {
					if (ctx->groups[i].active &&
					    ctx->groups[i].rx_fd == fd) {
						g = &ctx->groups[i];
						break;
					}
				}
				if (g)
					handle_local_rx(ctx, g);
			}
		}
	}

out:
	if (ctx->epfd >= 0) {
		for (i = 0; i < GP_MAX_GROUPS; i++) {
			if (ctx->groups[i].rx_fd >= 0)
				close(ctx->groups[i].rx_fd);
		}
	}
	if (ctx->sig_fd >= 0)
		close(ctx->sig_fd);
	if (ctx->timer_fd >= 0)
		close(ctx->timer_fd);
	if (ctx->mcast_tx_fd >= 0)
		close(ctx->mcast_tx_fd);
	if (ctx->health_fd >= 0)
		close(ctx->health_fd);
	if (ctx->pub_fd >= 0)
		close(ctx->pub_fd);
	if (ctx->igw_ctrl_fd >= 0)
		close(ctx->igw_ctrl_fd);
	if (ctx->igw_data_fd >= 0)
		close(ctx->igw_data_fd);
	if (ctx->epfd >= 0)
		close(ctx->epfd);
	free(ctx);
	return ret;
}
