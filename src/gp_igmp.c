/* SPDX-License-Identifier: MIT */
#include <string.h>

#include "gp_igmp.h"

#define IGMP_TYPE_QUERY		0x11U
#define IGMP_TYPE_V1_REPORT	0x12U
#define IGMP_TYPE_V2_REPORT	0x16U
#define IGMP_TYPE_V2_LEAVE	0x17U
#define IGMP_TYPE_V3_REPORT	0x22U

#define IGMPV3_MODE_IS_INCLUDE		1U
#define IGMPV3_MODE_IS_EXCLUDE		2U
#define IGMPV3_CHANGE_TO_INCLUDE	3U
#define IGMPV3_CHANGE_TO_EXCLUDE	4U
#define IGMPV3_ALLOW_NEW_SOURCES	5U
#define IGMPV3_BLOCK_OLD_SOURCES	6U

static uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffU);
}

static void wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

void gp_igmp_init(struct gp_igmp_table *tbl)
{
	if (!tbl)
		return;
	memset(tbl, 0, sizeof(*tbl));
}

bool gp_igmp_is_non_linklocal_mcast(uint32_t ip_host)
{
	if ((ip_host & 0xf0000000U) != 0xe0000000U)
		return false;
	if ((ip_host & 0xffffff00U) == 0xe0000000U)
		return false;
	return true;
}

uint16_t gp_ipv4_checksum(const uint8_t *data, size_t len)
{
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		sum += rd_be16(data + i);
	if (len & 1U)
		sum += (uint32_t)data[len - 1] << 8;

	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);

	return (uint16_t)(~sum & 0xffffU);
}

static bool table_join(struct gp_igmp_table *tbl, uint32_t group_ip,
		       uint64_t now_ms)
{
	size_t i;
	size_t free_idx = GP_MAX_GROUPS;

	if (!gp_igmp_is_non_linklocal_mcast(group_ip))
		return false;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (tbl->entries[i].active) {
			if (tbl->entries[i].group_ip == group_ip) {
				tbl->entries[i].last_seen_ms = now_ms;
				return false;
			}
		} else if (free_idx == GP_MAX_GROUPS) {
			free_idx = i;
		}
	}

	if (free_idx == GP_MAX_GROUPS)
		return false;

	tbl->entries[free_idx].active = true;
	tbl->entries[free_idx].group_ip = group_ip;
	tbl->entries[free_idx].last_seen_ms = now_ms;
	tbl->count++;
	return true;
}

static bool table_leave(struct gp_igmp_table *tbl, uint32_t group_ip)
{
	size_t i;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (tbl->entries[i].active &&
		    tbl->entries[i].group_ip == group_ip) {
			tbl->entries[i].active = false;
			tbl->entries[i].group_ip = 0;
			tbl->entries[i].last_seen_ms = 0;
			if (tbl->count > 0)
				tbl->count--;
			return true;
		}
	}
	return false;
}

bool gp_igmp_ingest(struct gp_igmp_table *tbl,
		    const uint8_t *ip_pkt, size_t ip_len,
		    uint64_t now_ms)
{
	uint8_t ver;
	size_t ihl;
	size_t tot_len;
	const uint8_t *igmp;
	size_t igmp_len;
	uint8_t type;

	if (!tbl || !ip_pkt || ip_len < 28U)
		return false;

	ver = (uint8_t)(ip_pkt[0] >> 4);
	ihl = (size_t)(ip_pkt[0] & 0x0fU) * 4U;
	if (ver != 4U || ihl < 20U || ihl + 8U > ip_len)
		return false;

	tot_len = (size_t)rd_be16(ip_pkt + 2);
	if (tot_len < ihl + 8U || tot_len > ip_len)
		return false;

	if (ip_pkt[9] != 2U) /* IPPROTO_IGMP */
		return false;

	igmp = ip_pkt + ihl;
	igmp_len = tot_len - ihl;
	type = igmp[0];

	if (type == IGMP_TYPE_V1_REPORT || type == IGMP_TYPE_V2_REPORT) {
		uint32_t grp = rd_be32(igmp + 4);

		return table_join(tbl, grp, now_ms);
	}

	if (type == IGMP_TYPE_V2_LEAVE) {
		uint32_t grp = rd_be32(igmp + 4);

		return table_leave(tbl, grp);
	}

	if (type == IGMP_TYPE_V3_REPORT) {
		uint16_t nrec;
		uint16_t r;
		size_t off = 8U;
		bool changed = false;

		if (igmp_len < 8U)
			return false;

		nrec = rd_be16(igmp + 6);
		for (r = 0; r < nrec; r++) {
			uint8_t rec_type;
			uint8_t aux_words;
			uint16_t nsrc;
			uint32_t grp;
			size_t rec_size;

			if (off + 8U > igmp_len)
				break;

			rec_type = igmp[off];
			aux_words = igmp[off + 1];
			nsrc = rd_be16(igmp + off + 2);
			grp = rd_be32(igmp + off + 4);
			rec_size = 8U + (size_t)nsrc * 4U +
				   (size_t)aux_words * 4U;
			if (off + rec_size > igmp_len)
				break;

			switch (rec_type) {
			case IGMPV3_MODE_IS_EXCLUDE:
			case IGMPV3_CHANGE_TO_EXCLUDE:
				if (table_join(tbl, grp, now_ms))
					changed = true;
				break;
			case IGMPV3_MODE_IS_INCLUDE:
			case IGMPV3_CHANGE_TO_INCLUDE:
				if (nsrc == 0) {
					if (table_leave(tbl, grp))
						changed = true;
				} else {
					if (table_join(tbl, grp, now_ms))
						changed = true;
				}
				break;
			case IGMPV3_ALLOW_NEW_SOURCES:
				if (nsrc > 0 && table_join(tbl, grp, now_ms))
					changed = true;
				break;
			case IGMPV3_BLOCK_OLD_SOURCES:
			default:
				break;
			}

			off += rec_size;
		}
		return changed;
	}

	return false;
}

static bool append_ip(uint32_t *out, size_t *n, size_t cap, uint32_t ip)
{
	size_t i;

	if (!gp_igmp_is_non_linklocal_mcast(ip))
		return false;
	for (i = 0; i < *n; i++) {
		if (out[i] == ip)
			return true;
	}
	if (*n >= cap)
		return false;
	out[(*n)++] = ip;
	return true;
}

int gp_igmp_parse(const uint8_t *ip_pkt, size_t ip_len,
		  uint32_t *joins, size_t *njoins, size_t join_cap,
		  uint32_t *leaves, size_t *nleaves, size_t leave_cap)
{
	uint8_t ver;
	size_t ihl;
	size_t tot_len;
	const uint8_t *igmp;
	size_t igmp_len;
	uint8_t type;

	if (!ip_pkt || !joins || !njoins || !leaves || !nleaves)
		return -1;
	*njoins = 0;
	*nleaves = 0;
	if (ip_len < 28U)
		return -1;

	ver = (uint8_t)(ip_pkt[0] >> 4);
	ihl = (size_t)(ip_pkt[0] & 0x0fU) * 4U;
	if (ver != 4U || ihl < 20U || ihl + 8U > ip_len)
		return -1;

	tot_len = (size_t)rd_be16(ip_pkt + 2);
	if (tot_len < ihl + 8U || tot_len > ip_len)
		return -1;
	if (ip_pkt[9] != 2U)
		return -1;

	igmp = ip_pkt + ihl;
	igmp_len = tot_len - ihl;
	type = igmp[0];

	if (type == IGMP_TYPE_V1_REPORT || type == IGMP_TYPE_V2_REPORT) {
		(void)append_ip(joins, njoins, join_cap, rd_be32(igmp + 4));
		return 0;
	}
	if (type == IGMP_TYPE_V2_LEAVE) {
		(void)append_ip(leaves, nleaves, leave_cap, rd_be32(igmp + 4));
		return 0;
	}
	if (type != IGMP_TYPE_V3_REPORT || igmp_len < 8U)
		return -1;

	{
		uint16_t nrec = rd_be16(igmp + 6);
		uint16_t r;
		size_t off = 8U;

		for (r = 0; r < nrec; r++) {
			uint8_t rec_type;
			uint8_t aux_words;
			uint16_t nsrc;
			uint32_t grp;
			size_t rec_size;

			if (off + 8U > igmp_len)
				break;
			rec_type = igmp[off];
			aux_words = igmp[off + 1];
			nsrc = rd_be16(igmp + off + 2);
			grp = rd_be32(igmp + off + 4);
			rec_size = 8U + (size_t)nsrc * 4U +
				   (size_t)aux_words * 4U;
			if (off + rec_size > igmp_len)
				break;

			switch (rec_type) {
			case IGMPV3_MODE_IS_EXCLUDE:
			case IGMPV3_CHANGE_TO_EXCLUDE:
				(void)append_ip(joins, njoins, join_cap, grp);
				break;
			case IGMPV3_MODE_IS_INCLUDE:
			case IGMPV3_CHANGE_TO_INCLUDE:
				if (nsrc == 0)
					(void)append_ip(leaves, nleaves,
							leave_cap, grp);
				else
					(void)append_ip(joins, njoins,
							join_cap, grp);
				break;
			case IGMPV3_ALLOW_NEW_SOURCES:
				if (nsrc > 0)
					(void)append_ip(joins, njoins,
							join_cap, grp);
				break;
			default:
				break;
			}
			off += rec_size;
		}
	}
	return 0;
}

bool gp_igmp_expire(struct gp_igmp_table *tbl,
		    uint64_t now_ms, uint64_t timeout_ms)
{
	size_t i;
	bool changed = false;

	if (!tbl)
		return false;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		struct gp_igmp_entry *e = &tbl->entries[i];

		if (!e->active)
			continue;
		if (now_ms > e->last_seen_ms &&
		    (now_ms - e->last_seen_ms) > timeout_ms) {
			e->active = false;
			e->group_ip = 0;
			e->last_seen_ms = 0;
			if (tbl->count > 0)
				tbl->count--;
			changed = true;
		}
	}
	return changed;
}

bool gp_igmp_contains(const struct gp_igmp_table *tbl, uint32_t group_ip)
{
	size_t i;

	if (!tbl)
		return false;

	for (i = 0; i < GP_MAX_GROUPS; i++) {
		if (tbl->entries[i].active &&
		    tbl->entries[i].group_ip == group_ip)
			return true;
	}
	return false;
}

size_t gp_igmp_export(const struct gp_igmp_table *tbl,
		      struct gp_group_key *out, size_t max_out)
{
	size_t i;
	size_t n = 0;

	if (!tbl || !out || max_out == 0)
		return 0;

	for (i = 0; i < GP_MAX_GROUPS && n < max_out; i++) {
		if (tbl->entries[i].active) {
			out[n].ip = tbl->entries[i].group_ip;
			out[n].port = 0;
			n++;
		}
	}
	return n;
}

size_t gp_igmp_build_query(uint8_t *dst, size_t dst_cap,
			   uint32_t src_ip_host, uint8_t max_resp_tenths)
{
	uint16_t ip_csum;
	uint16_t igmp_csum;

	if (!dst || dst_cap < GP_IGMP_QUERY_PKT_LEN)
		return 0;

	memset(dst, 0, GP_IGMP_QUERY_PKT_LEN);

	/* IPv4 header (24 bytes with RFC 2113 Router Alert option) */
	dst[0] = 0x46U;				/* version=4, ihl=6 (24B) */
	dst[1] = 0xc0U;				/* DSCP CS6 / internetwork ctrl */
	wr_be16(dst + 2, GP_IGMP_QUERY_PKT_LEN);
	wr_be16(dst + 4, 0x0001U);		/* identification */
	wr_be16(dst + 6, 0x4000U);		/* DF */
	dst[8] = 1U;				/* TTL = 1 */
	dst[9] = 2U;				/* IPPROTO_IGMP */
	wr_be32(dst + 12, src_ip_host);		/* src IP */
	wr_be32(dst + 16, 0xe0000001U);		/* dst = 224.0.0.1 (all-hosts) */
	/* Router Alert option: type=148 (0x94), len=4, value=0 */
	dst[20] = 0x94U;
	dst[21] = 0x04U;
	dst[22] = 0x00U;
	dst[23] = 0x00U;

	ip_csum = gp_ipv4_checksum(dst, 24U);
	wr_be16(dst + 10, ip_csum);

	/* IGMPv2 General Membership Query (8 bytes) */
	dst[24] = IGMP_TYPE_QUERY;
	dst[25] = (max_resp_tenths == 0) ? 10U : max_resp_tenths;
	wr_be32(dst + 28, 0U);			/* 0.0.0.0 = General Query */

	igmp_csum = gp_ipv4_checksum(dst + 24U, 8U);
	wr_be16(dst + 26, igmp_csum);

	return GP_IGMP_QUERY_PKT_LEN;
}
