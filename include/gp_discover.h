/* SPDX-License-Identifier: MIT */
#ifndef GP_DISCOVER_H
#define GP_DISCOVER_H

#ifndef _WIN32

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "gp_proto.h"

#define GP_DISCOVER_MAX_IGMP	512U
#define GP_DISCOVER_MAX_WILDCARD 512U

struct gp_igmp_entry {
	uint32_t ip;	/* host byte order */
	uint32_t users;
};

struct gp_discover_snapshot {
	/* Non-link-local multicast IPs currently joined on target ifindex */
	struct gp_igmp_entry	igmp[GP_DISCOVER_MAX_IGMP];
	size_t			igmp_count;

	/* Exact (group_ip, port) bound by non-group-plane UDP sockets */
	struct gp_group_key	explicit_groups[GP_MAX_GROUPS];
	size_t			explicit_count;

	/* Wildcard 0.0.0.0:<port> bound by non-group-plane UDP sockets */
	uint16_t		wildcard_ports[GP_DISCOVER_MAX_WILDCARD];
	size_t			wildcard_count;
};

/*
 * Snapshot /proc/net/igmp (for target ifindex) and /proc/net/udp, excluding
 * sockets whose inode appears in own_inodes[0..own_inode_count-1].
 */
int gp_discover_scan(unsigned int ifindex,
		     const ino_t *own_inodes, size_t own_inode_count,
		     struct gp_discover_snapshot *out);

/*
 * Returns true if at least one non-group-plane local listener is active for
 * (group_ip, port) given how many sockets group-plane itself currently has
 * joined to group_ip (own_igmp_joins).
 */
bool gp_discover_has_listener(const struct gp_discover_snapshot *snap,
			      uint32_t group_ip, uint16_t port,
			      uint32_t own_igmp_joins);

/*
 * Returns true if (group_ip, port) was explicitly bound by a non-group-plane
 * socket AND group_ip is joined on our target interface by a non-group-plane
 * socket (Users > own_igmp_joins).
 */
bool gp_discover_is_explicit_active(const struct gp_discover_snapshot *snap,
				    uint32_t group_ip, uint16_t port,
				    uint32_t own_igmp_joins);

#endif /* !_WIN32 */
#endif /* GP_DISCOVER_H */
