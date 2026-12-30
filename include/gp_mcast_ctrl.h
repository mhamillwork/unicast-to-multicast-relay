/* SPDX-License-Identifier: MIT */
#ifndef GP_MCAST_CTRL_H
#define GP_MCAST_CTRL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gp_proto.h"

#define GP_MCAST_MAX_NODES	256U
#define GP_MCAST_MAX_LOCAL	512U

struct gp_mcast_local {
	bool		active;
	uint32_t	group_ip;
	uint16_t	port;
	uint32_t	pod_ip;
	unsigned int	ifindex;
	uint64_t	last_seen_ms;
	bool		pod_member;
	bool		send_seen;
	bool		static_group;
};

struct gp_mcast_peer {
	bool		active;
	uint32_t	node_id;
	uint32_t	cilium_ip;
	uint64_t	last_seen_ms;
	struct gp_pub_group groups[GP_PUB_MAX_GROUPS];
	uint16_t	group_count;
};

struct gp_mcast_state {
	uint32_t		self_node_id;
	uint32_t		self_cilium_ip;
	struct gp_mcast_local	local[GP_MCAST_MAX_LOCAL];
	size_t			local_count;
	struct gp_mcast_peer	peers[GP_MCAST_MAX_NODES];
	size_t			peer_count;
	uint32_t		static_groups[GP_MAX_GROUPS];
	uint16_t		static_ports[GP_MAX_GROUPS];
	size_t			static_count;
	uint32_t		drop_local_ips[GP_MCAST_MAX_LOCAL];
	size_t			drop_local_count;
	uint32_t		drop_remote_ips[GP_MCAST_MAX_NODES];
	size_t			drop_remote_count;
};

struct gp_mcast_plan_group {
	uint32_t	group_ip;
	bool		create;
	uint32_t	remote_cilium_ips[GP_MCAST_MAX_NODES];
	size_t		remote_count;
	uint32_t	local_pod_ips[GP_MCAST_MAX_LOCAL];
	unsigned int	local_ifindexes[GP_MCAST_MAX_LOCAL];
	size_t		local_count;
};

struct gp_mcast_plan {
	struct gp_mcast_plan_group groups[GP_MAX_GROUPS];
	size_t			count;
	uint32_t		drop_local_ips[GP_MCAST_MAX_LOCAL];
	size_t			drop_local_count;
	uint32_t		drop_remote_ips[GP_MCAST_MAX_NODES];
	size_t			drop_remote_count;
};

void gp_mcast_state_init(struct gp_mcast_state *st,
			 uint32_t self_node_id, uint32_t self_cilium_ip);

int gp_mcast_add_static(struct gp_mcast_state *st, uint32_t group_ip,
			uint16_t port);

bool gp_mcast_refresh_pod(struct gp_mcast_state *st, uint32_t pod_ip,
			  uint64_t now_ms);

bool gp_mcast_drop_pod(struct gp_mcast_state *st, uint32_t pod_ip);

bool gp_mcast_pod_known(const struct gp_mcast_state *st, uint32_t pod_ip);

void gp_mcast_clear_drops(struct gp_mcast_state *st);

bool gp_mcast_note_join(struct gp_mcast_state *st, uint32_t group_ip,
			uint32_t pod_ip, unsigned int ifindex,
			uint64_t now_ms);

bool gp_mcast_note_leave(struct gp_mcast_state *st, uint32_t group_ip,
			 uint32_t pod_ip);

bool gp_mcast_note_send(struct gp_mcast_state *st, uint32_t group_ip,
			uint16_t port, uint64_t now_ms);

bool gp_mcast_note_peer(struct gp_mcast_state *st,
			const struct gp_pub_msg *msg, uint64_t now_ms);

bool gp_mcast_expire(struct gp_mcast_state *st, uint64_t now_ms,
		     uint64_t timeout_ms);

bool gp_mcast_group_known(const struct gp_mcast_state *st, uint32_t group_ip);

size_t gp_mcast_export_pub(const struct gp_mcast_state *st,
			   struct gp_pub_group *out, size_t max_out);

void gp_mcast_build_plan(const struct gp_mcast_state *st,
			 struct gp_mcast_plan *plan);

#endif /* GP_MCAST_CTRL_H */
