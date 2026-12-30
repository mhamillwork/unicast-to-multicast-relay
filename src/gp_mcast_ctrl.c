/* SPDX-License-Identifier: MIT */
#include <string.h>

#include "gp_igmp.h"
#include "gp_mcast_ctrl.h"

void gp_mcast_state_init(struct gp_mcast_state *st,
			 uint32_t self_node_id, uint32_t self_cilium_ip)
{
	if (!st)
		return;
	memset(st, 0, sizeof(*st));
	st->self_node_id = self_node_id ? self_node_id : 1U;
	st->self_cilium_ip = self_cilium_ip;
}

int gp_mcast_add_static(struct gp_mcast_state *st, uint32_t group_ip,
			uint16_t port)
{
	size_t i;

	if (!st || !gp_igmp_is_non_linklocal_mcast(group_ip))
		return -1;
	for (i = 0; i < st->static_count; i++) {
		if (st->static_groups[i] == group_ip &&
		    st->static_ports[i] == port)
			return 0;
	}
	if (st->static_count >= GP_MAX_GROUPS)
		return -1;
	st->static_groups[st->static_count] = group_ip;
	st->static_ports[st->static_count] = port;
	st->static_count++;
	return 0;
}

static void note_drop_local(struct gp_mcast_state *st, uint32_t pod_ip)
{
	size_t i;

	if (!st || pod_ip == 0)
		return;
	for (i = 0; i < st->drop_local_count; i++) {
		if (st->drop_local_ips[i] == pod_ip)
			return;
	}
	if (st->drop_local_count >= GP_MCAST_MAX_LOCAL)
		return;
	st->drop_local_ips[st->drop_local_count++] = pod_ip;
}

static void note_drop_remote(struct gp_mcast_state *st, uint32_t cilium_ip)
{
	size_t i;

	if (!st || cilium_ip == 0)
		return;
	for (i = 0; i < st->drop_remote_count; i++) {
		if (st->drop_remote_ips[i] == cilium_ip)
			return;
	}
	if (st->drop_remote_count >= GP_MCAST_MAX_NODES)
		return;
	st->drop_remote_ips[st->drop_remote_count++] = cilium_ip;
}

bool gp_mcast_refresh_pod(struct gp_mcast_state *st, uint32_t pod_ip,
			  uint64_t now_ms)
{
	size_t i;
	bool found = false;

	if (!st || pod_ip == 0)
		return false;
	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		if (st->local[i].active && st->local[i].pod_ip == pod_ip) {
			st->local[i].last_seen_ms = now_ms;
			found = true;
		}
	}
	return found;
}

bool gp_mcast_drop_pod(struct gp_mcast_state *st, uint32_t pod_ip)
{
	size_t i;
	bool changed = false;

	if (!st || pod_ip == 0)
		return false;
	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		struct gp_mcast_local *e = &st->local[i];

		if (!e->active || e->pod_ip != pod_ip)
			continue;
		e->active = false;
		if (st->local_count > 0)
			st->local_count--;
		changed = true;
	}
	if (changed)
		note_drop_local(st, pod_ip);
	return changed;
}

bool gp_mcast_pod_known(const struct gp_mcast_state *st, uint32_t pod_ip)
{
	size_t i;

	if (!st || pod_ip == 0)
		return false;
	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		if (st->local[i].active && st->local[i].pod_ip == pod_ip)
			return true;
	}
	return false;
}

void gp_mcast_clear_drops(struct gp_mcast_state *st)
{
	if (!st)
		return;
	st->drop_local_count = 0;
	st->drop_remote_count = 0;
}

static struct gp_mcast_local *find_local(struct gp_mcast_state *st,
					 uint32_t group_ip, uint32_t pod_ip,
					 uint16_t port)
{
	size_t i;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		struct gp_mcast_local *e = &st->local[i];

		if (e->active && e->group_ip == group_ip &&
		    e->pod_ip == pod_ip && e->port == port)
			return e;
	}
	return NULL;
}

static struct gp_mcast_local *alloc_local(struct gp_mcast_state *st)
{
	size_t i;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		if (!st->local[i].active)
			return &st->local[i];
	}
	return NULL;
}

bool gp_mcast_note_join(struct gp_mcast_state *st, uint32_t group_ip,
			uint32_t pod_ip, unsigned int ifindex,
			uint64_t now_ms)
{
	struct gp_mcast_local *e;

	if (!st || !gp_igmp_is_non_linklocal_mcast(group_ip) || pod_ip == 0)
		return false;

	e = find_local(st, group_ip, pod_ip, 0);
	if (e) {
		bool changed = !e->pod_member;

		e->pod_member = true;
		e->ifindex = ifindex;
		e->last_seen_ms = now_ms;
		return changed;
	}

	e = alloc_local(st);
	if (!e)
		return false;
	memset(e, 0, sizeof(*e));
	e->active = true;
	e->group_ip = group_ip;
	e->pod_ip = pod_ip;
	e->ifindex = ifindex;
	e->pod_member = true;
	e->last_seen_ms = now_ms;
	st->local_count++;
	return true;
}

bool gp_mcast_note_leave(struct gp_mcast_state *st, uint32_t group_ip,
			 uint32_t pod_ip)
{
	struct gp_mcast_local *e;

	if (!st)
		return false;
	e = find_local(st, group_ip, pod_ip, 0);
	if (!e || !e->pod_member)
		return false;
	e->pod_member = false;
	note_drop_local(st, pod_ip);
	if (!e->send_seen && !e->static_group) {
		e->active = false;
		if (st->local_count > 0)
			st->local_count--;
	}
	return true;
}

bool gp_mcast_note_send(struct gp_mcast_state *st, uint32_t group_ip,
			uint16_t port, uint64_t now_ms)
{
	struct gp_mcast_local *e;
	size_t i;

	if (!st || !gp_igmp_is_non_linklocal_mcast(group_ip) || port == 0)
		return false;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		e = &st->local[i];
		if (e->active && e->group_ip == group_ip && e->port == port &&
		    e->send_seen) {
			e->last_seen_ms = now_ms;
			return false;
		}
	}

	e = alloc_local(st);
	if (!e)
		return false;
	memset(e, 0, sizeof(*e));
	e->active = true;
	e->group_ip = group_ip;
	e->port = port;
	e->send_seen = true;
	e->last_seen_ms = now_ms;
	st->local_count++;
	return true;
}

bool gp_mcast_note_peer(struct gp_mcast_state *st,
			const struct gp_pub_msg *msg, uint64_t now_ms)
{
	size_t i;
	struct gp_mcast_peer *slot = NULL;

	if (!st || !msg || msg->node_id == 0 ||
	    msg->node_id == st->self_node_id)
		return false;

	for (i = 0; i < GP_MCAST_MAX_NODES; i++) {
		if (st->peers[i].active &&
		    st->peers[i].node_id == msg->node_id) {
			slot = &st->peers[i];
			break;
		}
		if (!st->peers[i].active && !slot)
			slot = &st->peers[i];
	}
	if (!slot)
		return false;
	if (!slot->active) {
		memset(slot, 0, sizeof(*slot));
		slot->active = true;
		st->peer_count++;
	}
	slot->node_id = msg->node_id;
	slot->cilium_ip = msg->cilium_ip;
	slot->last_seen_ms = now_ms;
	slot->group_count = msg->group_count;
	if (msg->group_count > 0) {
		memcpy(slot->groups, msg->groups,
		       msg->group_count * sizeof(struct gp_pub_group));
	}
	return true;
}

bool gp_mcast_expire(struct gp_mcast_state *st, uint64_t now_ms,
		     uint64_t timeout_ms)
{
	size_t i;
	bool changed = false;

	if (!st)
		return false;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		struct gp_mcast_local *e = &st->local[i];

		if (!e->active || e->static_group)
			continue;
		/* Pod joins stay until leave or Kubernetes says the pod is
		 * gone. Cilium has no documented IGMP querier, so a live
		 * member may never emit another report.
		 */
		if (e->pod_member)
			continue;
		if (now_ms > e->last_seen_ms &&
		    (now_ms - e->last_seen_ms) > timeout_ms) {
			e->active = false;
			if (st->local_count > 0)
				st->local_count--;
			changed = true;
		}
	}
	for (i = 0; i < GP_MCAST_MAX_NODES; i++) {
		struct gp_mcast_peer *p = &st->peers[i];

		if (!p->active)
			continue;
		if (now_ms > p->last_seen_ms &&
		    (now_ms - p->last_seen_ms) > timeout_ms) {
			note_drop_remote(st, p->cilium_ip);
			p->active = false;
			if (st->peer_count > 0)
				st->peer_count--;
			changed = true;
		}
	}
	return changed;
}

static bool local_has_group(const struct gp_mcast_state *st, uint32_t group_ip)
{
	size_t i;

	for (i = 0; i < st->static_count; i++) {
		if (st->static_groups[i] == group_ip)
			return true;
	}
	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		if (st->local[i].active && st->local[i].group_ip == group_ip)
			return true;
	}
	return false;
}

static bool peer_has_group(const struct gp_mcast_peer *p, uint32_t group_ip)
{
	uint16_t i;

	for (i = 0; i < p->group_count; i++) {
		if (p->groups[i].ip == group_ip)
			return true;
	}
	return false;
}

static bool peer_has_member(const struct gp_mcast_peer *p, uint32_t group_ip)
{
	uint16_t i;

	for (i = 0; i < p->group_count; i++) {
		if (p->groups[i].ip == group_ip &&
		    (p->groups[i].flags & GP_PUB_FLAG_POD_MEMBER) != 0)
			return true;
	}
	return false;
}

bool gp_mcast_group_known(const struct gp_mcast_state *st, uint32_t group_ip)
{
	size_t i;

	if (!st)
		return false;
	if (local_has_group(st, group_ip))
		return true;
	for (i = 0; i < GP_MCAST_MAX_NODES; i++) {
		if (st->peers[i].active &&
		    peer_has_group(&st->peers[i], group_ip))
			return true;
	}
	return false;
}

static bool pub_has(const struct gp_pub_group *out, size_t n,
		    uint32_t ip, uint16_t port)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (out[i].ip == ip && out[i].port == port)
			return true;
	}
	return false;
}

static bool group_has_pod_member(const struct gp_mcast_state *st,
				 uint32_t group_ip)
{
	size_t i;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		if (st->local[i].active && st->local[i].pod_member &&
		    st->local[i].group_ip == group_ip)
			return true;
	}
	return false;
}

static void pub_mark_member(struct gp_pub_group *out, size_t n, uint32_t ip,
			    uint16_t port)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (out[i].ip == ip && out[i].port == port)
			out[i].flags |= GP_PUB_FLAG_POD_MEMBER;
	}
}

size_t gp_mcast_export_pub(const struct gp_mcast_state *st,
			   struct gp_pub_group *out, size_t max_out)
{
	size_t n = 0;
	size_t i;

	if (!st || !out || max_out == 0)
		return 0;

	for (i = 0; i < GP_MCAST_MAX_LOCAL && n < max_out; i++) {
		const struct gp_mcast_local *e = &st->local[i];

		if (!e->active || e->port == 0)
			continue;
		if (pub_has(out, n, e->group_ip, e->port))
			continue;
		out[n].ip = e->group_ip;
		out[n].port = e->port;
		out[n].flags = 0;
		if (e->pod_member || group_has_pod_member(st, e->group_ip))
			out[n].flags |= GP_PUB_FLAG_POD_MEMBER;
		if (e->send_seen)
			out[n].flags |= GP_PUB_FLAG_SEND_SEEN;
		n++;
	}

	/* IGMP joins are IP-only. Pair them with observed or static ports. */
	for (i = 0; i < GP_MCAST_MAX_LOCAL && n < max_out; i++) {
		const struct gp_mcast_local *e = &st->local[i];
		size_t p;

		if (!e->active || !e->pod_member)
			continue;
		for (p = 0; p < GP_MCAST_MAX_LOCAL && n < max_out; p++) {
			const struct gp_mcast_local *s = &st->local[p];

			if (!s->active || s->group_ip != e->group_ip ||
			    s->port == 0)
				continue;
			if (pub_has(out, n, e->group_ip, s->port)) {
				pub_mark_member(out, n, e->group_ip, s->port);
				continue;
			}
			out[n].ip = e->group_ip;
			out[n].port = s->port;
			out[n].flags = GP_PUB_FLAG_POD_MEMBER;
			n++;
		}
		for (p = 0; p < st->static_count && n < max_out; p++) {
			if (st->static_groups[p] != e->group_ip ||
			    st->static_ports[p] == 0)
				continue;
			if (pub_has(out, n, e->group_ip, st->static_ports[p])) {
				pub_mark_member(out, n, e->group_ip,
						st->static_ports[p]);
				continue;
			}
			out[n].ip = e->group_ip;
			out[n].port = st->static_ports[p];
			out[n].flags = GP_PUB_FLAG_POD_MEMBER;
			n++;
		}
	}

	for (i = 0; i < st->static_count && n < max_out; i++) {
		if (st->static_ports[i] == 0)
			continue;
		if (pub_has(out, n, st->static_groups[i], st->static_ports[i])) {
			if (group_has_pod_member(st, st->static_groups[i]))
				pub_mark_member(out, n, st->static_groups[i],
						st->static_ports[i]);
			continue;
		}
		out[n].ip = st->static_groups[i];
		out[n].port = st->static_ports[i];
		out[n].flags = GP_PUB_FLAG_SEND_SEEN;
		if (group_has_pod_member(st, st->static_groups[i]))
			out[n].flags |= GP_PUB_FLAG_POD_MEMBER;
		n++;
	}

	return n;
}

static struct gp_mcast_plan_group *plan_slot(struct gp_mcast_plan *plan,
					     uint32_t group_ip)
{
	size_t i;

	for (i = 0; i < plan->count; i++) {
		if (plan->groups[i].group_ip == group_ip)
			return &plan->groups[i];
	}
	if (plan->count >= GP_MAX_GROUPS)
		return NULL;
	memset(&plan->groups[plan->count], 0, sizeof(plan->groups[0]));
	plan->groups[plan->count].group_ip = group_ip;
	plan->groups[plan->count].create = true;
	return &plan->groups[plan->count++];
}

static void plan_add_remote(struct gp_mcast_plan_group *g, uint32_t cilium_ip)
{
	size_t i;

	if (!g || cilium_ip == 0)
		return;
	for (i = 0; i < g->remote_count; i++) {
		if (g->remote_cilium_ips[i] == cilium_ip)
			return;
	}
	if (g->remote_count >= GP_MCAST_MAX_NODES)
		return;
	g->remote_cilium_ips[g->remote_count++] = cilium_ip;
}

void gp_mcast_build_plan(const struct gp_mcast_state *st,
			 struct gp_mcast_plan *plan)
{
	size_t i;

	if (!plan)
		return;
	memset(plan, 0, sizeof(*plan));
	if (!st)
		return;

	for (i = 0; i < st->static_count; i++)
		(void)plan_slot(plan, st->static_groups[i]);

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		const struct gp_mcast_local *e = &st->local[i];
		struct gp_mcast_plan_group *g;

		if (!e->active)
			continue;
		g = plan_slot(plan, e->group_ip);
		if (!g)
			continue;
		if (e->pod_member && e->pod_ip != 0 &&
		    g->local_count < GP_MCAST_MAX_LOCAL) {
			g->local_pod_ips[g->local_count] = e->pod_ip;
			g->local_ifindexes[g->local_count] = e->ifindex;
			g->local_count++;
		}
	}

	for (i = 0; i < GP_MCAST_MAX_NODES; i++) {
		const struct gp_mcast_peer *p = &st->peers[i];
		uint16_t gidx;

		if (!p->active)
			continue;
		for (gidx = 0; gidx < p->group_count; gidx++) {
			struct gp_mcast_plan_group *g =
				plan_slot(plan, p->groups[gidx].ip);

			if (g && (p->groups[gidx].flags &
				  GP_PUB_FLAG_POD_MEMBER) != 0)
				plan_add_remote(g, p->cilium_ip);
		}
	}

	/* Remote subscribers are other nodes that have members. */
	for (i = 0; i < plan->count; i++) {
		struct gp_mcast_plan_group *g = &plan->groups[i];
		size_t p;

		for (p = 0; p < GP_MCAST_MAX_NODES; p++) {
			if (st->peers[p].active &&
			    peer_has_member(&st->peers[p], g->group_ip))
				plan_add_remote(g, st->peers[p].cilium_ip);
		}
	}

	plan->drop_local_count = st->drop_local_count;
	if (st->drop_local_count > 0) {
		memcpy(plan->drop_local_ips, st->drop_local_ips,
		       st->drop_local_count * sizeof(uint32_t));
	}
	plan->drop_remote_count = st->drop_remote_count;
	if (st->drop_remote_count > 0) {
		memcpy(plan->drop_remote_ips, st->drop_remote_ips,
		       st->drop_remote_count * sizeof(uint32_t));
	}
}
