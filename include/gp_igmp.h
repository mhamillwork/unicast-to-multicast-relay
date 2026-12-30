/* SPDX-License-Identifier: MIT */
#ifndef GP_IGMP_H
#define GP_IGMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gp_proto.h"

#define GP_IGMP_QUERY_PKT_LEN	32U	/* 24B IPv4 (Router Alert) + 8B IGMPv2 */

struct gp_igmp_entry {
	bool		active;
	uint32_t	group_ip;	/* host byte order */
	uint64_t	last_seen_ms;
};

struct gp_igmp_table {
	struct gp_igmp_entry	entries[GP_MAX_GROUPS];
	size_t			count;
};

void gp_igmp_init(struct gp_igmp_table *tbl);

/* True for 224.0.1.0 - 239.255.255.255 (excludes 224.0.0.0/24 link-local) */
bool gp_igmp_is_non_linklocal_mcast(uint32_t ip_host);

/* RFC 1071 one's-complement checksum (returned in host byte order) */
uint16_t gp_ipv4_checksum(const uint8_t *data, size_t len);

/*
 * Parse a raw IPv4 IGMP packet (proto == 2) from a TUN/Wintun device.
 * Handles IGMPv1/v2 Report (0x12/0x16), IGMPv2 Leave (0x17), and
 * IGMPv3 Membership Report (0x22).
 * Returns true if the active group membership set changed.
 */
bool gp_igmp_ingest(struct gp_igmp_table *tbl,
		    const uint8_t *ip_pkt, size_t ip_len,
		    uint64_t now_ms);

/*
 * Extract join and leave group IPs from one IPv4 IGMP packet.
 * Returns 0 on success, -1 if the packet is not a usable IGMP report.
 */
int gp_igmp_parse(const uint8_t *ip_pkt, size_t ip_len,
		  uint32_t *joins, size_t *njoins, size_t join_cap,
		  uint32_t *leaves, size_t *nleaves, size_t leave_cap);

/*
 * Expire groups not refreshed within timeout_ms.
 * Returns true if one or more groups were removed.
 */
bool gp_igmp_expire(struct gp_igmp_table *tbl,
		    uint64_t now_ms, uint64_t timeout_ms);

bool gp_igmp_contains(const struct gp_igmp_table *tbl, uint32_t group_ip);

/* Export active groups as L3 keys (ip = group_ip, port = 0). */
size_t gp_igmp_export(const struct gp_igmp_table *tbl,
		      struct gp_group_key *out, size_t max_out);

/*
 * Build a 32-byte IPv4 (with Router Alert option) + IGMPv2 General Query
 * addressed to 224.0.0.1 (TTL=1). Returns GP_IGMP_QUERY_PKT_LEN or 0 on error.
 */
size_t gp_igmp_build_query(uint8_t *dst, size_t dst_cap,
			   uint32_t src_ip_host, uint8_t max_resp_tenths);

#endif /* GP_IGMP_H */
