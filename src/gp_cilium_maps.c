/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/bpf.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "gp_cilium_maps.h"
#include "gp_log.h"

#define MCAST_SUB_F_REMOTE	(1U << 0)
#define MCAST_MAX_SUBSCRIBERS	1024U
#define MCAST_MAX_GROUPS	1024U

struct mcast_subscriber_v4 {
	uint32_t	saddr;		/* big endian */
	uint32_t	ifindex;
	uint16_t	pad1;
	uint8_t		pad2;
	uint8_t		flags;
};

static int sys_bpf(enum bpf_cmd cmd, union bpf_attr *attr)
{
	return (int)syscall(__NR_bpf, cmd, attr, sizeof(*attr));
}

static int bpf_obj_get(const char *path)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.pathname = (uint64_t)(uintptr_t)path;
	return sys_bpf(BPF_OBJ_GET, &attr);
}

static int bpf_map_create_hash(uint32_t key_size, uint32_t value_size,
			       uint32_t max_entries, uint32_t flags)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_type = BPF_MAP_TYPE_HASH;
	attr.key_size = key_size;
	attr.value_size = value_size;
	attr.max_entries = max_entries;
	attr.map_flags = flags;
	return sys_bpf(BPF_MAP_CREATE, &attr);
}

static int bpf_map_lookup(int fd, const void *key, void *value)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_fd = (uint32_t)fd;
	attr.key = (uint64_t)(uintptr_t)key;
	attr.value = (uint64_t)(uintptr_t)value;
	return sys_bpf(BPF_MAP_LOOKUP_ELEM, &attr);
}

static int bpf_map_update(int fd, const void *key, const void *value)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_fd = (uint32_t)fd;
	attr.key = (uint64_t)(uintptr_t)key;
	attr.value = (uint64_t)(uintptr_t)value;
	attr.flags = BPF_ANY;
	return sys_bpf(BPF_MAP_UPDATE_ELEM, &attr);
}

static int bpf_map_delete(int fd, const void *key)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_fd = (uint32_t)fd;
	attr.key = (uint64_t)(uintptr_t)key;
	return sys_bpf(BPF_MAP_DELETE_ELEM, &attr);
}

static int bpf_map_next_key(int fd, const void *key, void *next)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_fd = (uint32_t)fd;
	attr.key = (uint64_t)(uintptr_t)key;
	attr.next_key = (uint64_t)(uintptr_t)next;
	return sys_bpf(BPF_MAP_GET_NEXT_KEY, &attr);
}

static int bpf_map_get_fd_by_id(uint32_t id)
{
	union bpf_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.map_id = id;
	return sys_bpf(BPF_MAP_GET_FD_BY_ID, &attr);
}

int gp_cilium_maps_open(struct gp_cilium_maps *maps, const char *pin_dir,
			const char *vxlan_iface)
{
	char path[320];

	if (!maps)
		return -EINVAL;
	memset(maps, 0, sizeof(*maps));
	maps->outer_fd = -1;
	snprintf(maps->pin_dir, sizeof(maps->pin_dir), "%s",
		 pin_dir && pin_dir[0] ? pin_dir : "/sys/fs/bpf/tc/globals");
	snprintf(maps->vxlan_iface, sizeof(maps->vxlan_iface), "%s",
		 vxlan_iface && vxlan_iface[0] ? vxlan_iface : "cilium_vxlan");

	snprintf(path, sizeof(path), "%s/cilium_mcast_group_outer_v4_map",
		 maps->pin_dir);
	maps->outer_fd = bpf_obj_get(path);
	if (maps->outer_fd < 0) {
		gp_warn("Cilium multicast outer map not available at %s: %s "
			"(dry-run reconcile only)",
			path, strerror(errno));
		maps->dry_run = true;
		return 0;
	}
	return 0;
}

void gp_cilium_maps_close(struct gp_cilium_maps *maps)
{
	if (!maps)
		return;
	if (maps->outer_fd >= 0)
		close(maps->outer_fd);
	maps->outer_fd = -1;
}

static int create_inner_map(void)
{
	int fd;

	fd = bpf_map_create_hash(sizeof(uint32_t),
				 sizeof(struct mcast_subscriber_v4),
				 MCAST_MAX_SUBSCRIBERS, BPF_F_NO_PREALLOC);
	if (fd >= 0)
		return fd;
	return bpf_map_create_hash(sizeof(uint32_t),
				   sizeof(struct mcast_subscriber_v4),
				   MCAST_MAX_SUBSCRIBERS, 0);
}

static int ensure_group(struct gp_cilium_maps *maps, uint32_t group_ip_host,
			int *inner_fd_out)
{
	uint32_t key = htonl(group_ip_host);
	uint32_t inner_id = 0;
	int inner_fd;

	if (bpf_map_lookup(maps->outer_fd, &key, &inner_id) == 0) {
		inner_fd = bpf_map_get_fd_by_id(inner_id);
		if (inner_fd < 0)
			return -errno;
		*inner_fd_out = inner_fd;
		return 0;
	}

	inner_fd = create_inner_map();
	if (inner_fd < 0)
		return -errno;
	if (bpf_map_update(maps->outer_fd, &key, &inner_fd) < 0) {
		int saved = errno;

		close(inner_fd);
		if (bpf_map_lookup(maps->outer_fd, &key, &inner_id) == 0) {
			inner_fd = bpf_map_get_fd_by_id(inner_id);
			if (inner_fd < 0)
				return -errno;
			*inner_fd_out = inner_fd;
			return 0;
		}
		return -saved;
	}
	*inner_fd_out = inner_fd;
	gp_info("created Cilium multicast group %08x", group_ip_host);
	return 0;
}

static int add_subscriber(int inner_fd, uint32_t ip_host, unsigned int ifindex,
			  bool remote)
{
	uint32_t key = htonl(ip_host);
	struct mcast_subscriber_v4 sub;

	memset(&sub, 0, sizeof(sub));
	sub.saddr = key;
	sub.ifindex = ifindex;
	if (remote)
		sub.flags = MCAST_SUB_F_REMOTE;
	if (bpf_map_update(inner_fd, &key, &sub) < 0)
		return -errno;
	return 0;
}

static void delete_subscriber(int inner_fd, uint32_t ip_host)
{
	uint32_t key = htonl(ip_host);

	(void)bpf_map_delete(inner_fd, &key);
}

static bool plan_has_group(const struct gp_mcast_plan *plan, uint32_t group_ip)
{
	size_t i;

	for (i = 0; i < plan->count; i++) {
		if (plan->groups[i].group_ip == group_ip)
			return true;
	}
	return false;
}

static void prune_group_subscribers(int inner_fd,
				    const struct gp_mcast_plan *plan,
				    const struct gp_mcast_plan_group *g)
{
	size_t i;

	for (i = 0; i < plan->drop_local_count; i++)
		delete_subscriber(inner_fd, plan->drop_local_ips[i]);
	for (i = 0; i < plan->drop_remote_count; i++)
		delete_subscriber(inner_fd, plan->drop_remote_ips[i]);

	if (!g)
		return;

	/* Drop remote subscribers that are no longer in the plan. */
	{
		uint32_t key = 0;
		uint32_t next = 0;
		bool first = true;
		unsigned int guard;

		for (guard = 0; guard < MCAST_MAX_SUBSCRIBERS; guard++) {
			struct mcast_subscriber_v4 sub;
			uint32_t ip_host;
			bool keep = false;
			size_t s;

			if (bpf_map_next_key(inner_fd, first ? NULL : &key,
					     &next) < 0)
				break;
			first = false;
			key = next;
			if (bpf_map_lookup(inner_fd, &key, &sub) < 0)
				continue;
			if ((sub.flags & MCAST_SUB_F_REMOTE) == 0)
				continue;
			ip_host = ntohl(key);
			for (s = 0; s < g->remote_count; s++) {
				if (g->remote_cilium_ips[s] == ip_host) {
					keep = true;
					break;
				}
			}
			if (!keep)
				delete_subscriber(inner_fd, ip_host);
		}
	}
}

static void prune_missing_groups(struct gp_cilium_maps *maps,
				 const struct gp_mcast_plan *plan)
{
	uint32_t key = 0;
	uint32_t next = 0;
	bool first = true;
	unsigned int guard;

	for (guard = 0; guard < MCAST_MAX_GROUPS; guard++) {
		uint32_t group_ip;

		if (bpf_map_next_key(maps->outer_fd, first ? NULL : &key,
				     &next) < 0)
			break;
		first = false;
		key = next;
		group_ip = ntohl(key);
		if (!plan_has_group(plan, group_ip)) {
			(void)bpf_map_delete(maps->outer_fd, &key);
			gp_info("removed stale Cilium multicast group %08x",
				group_ip);
		}
	}
}

int gp_cilium_apply_plan(struct gp_cilium_maps *maps,
			 const struct gp_mcast_plan *plan,
			 bool allow_deletes)
{
	size_t i;
	unsigned int vxlan_ifindex = 0;

	if (!maps || !plan)
		return -EINVAL;
	if (maps->dry_run)
		return 0;

	vxlan_ifindex = if_nametoindex(maps->vxlan_iface);

	for (i = 0; i < plan->count; i++) {
		const struct gp_mcast_plan_group *g = &plan->groups[i];
		int inner_fd = -1;
		size_t s;

		if (ensure_group(maps, g->group_ip, &inner_fd) < 0) {
			gp_warn("failed to ensure Cilium group %08x: %s",
				g->group_ip, strerror(errno));
			continue;
		}

		for (s = 0; s < g->local_count; s++) {
			unsigned int ifindex = g->local_ifindexes[s];

			if (ifindex == 0) {
				gp_warn("skip local subscriber %08x: ifindex 0",
					g->local_pod_ips[s]);
				continue;
			}
			if (add_subscriber(inner_fd, g->local_pod_ips[s],
					   ifindex, false) < 0)
				gp_warn("local subscriber update failed: %s",
					strerror(errno));
		}
		for (s = 0; s < g->remote_count; s++) {
			if (vxlan_ifindex == 0)
				continue;
			if (add_subscriber(inner_fd, g->remote_cilium_ips[s],
					   vxlan_ifindex, true) < 0)
				gp_warn("remote subscriber update failed: %s",
					strerror(errno));
		}
		if (allow_deletes)
			prune_group_subscribers(inner_fd, plan, g);
		close(inner_fd);
	}

	if (allow_deletes)
		prune_missing_groups(maps, plan);
	return 0;
}
