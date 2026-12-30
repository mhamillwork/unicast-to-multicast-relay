/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gp_igmp.h"

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffU);
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

static size_t make_igmpv2_pkt(uint8_t *buf, uint8_t type, uint32_t group_ip)
{
	memset(buf, 0, 28);
	buf[0] = 0x45;
	put_be16(buf + 2, 28);
	buf[8] = 1;
	buf[9] = 2;
	put_be32(buf + 12, 0x0a000001U);
	put_be32(buf + 16, group_ip);
	put_be16(buf + 10, gp_ipv4_checksum(buf, 20));

	buf[20] = type;
	put_be32(buf + 24, group_ip);
	put_be16(buf + 22, gp_ipv4_checksum(buf + 20, 8));
	return 28;
}

static size_t make_igmpv3_single(uint8_t *buf, uint8_t rec_type,
				 uint32_t group_ip, uint16_t nsrc)
{
	size_t igmp_len = 8U + 8U + (size_t)nsrc * 4U;
	size_t tot_len = 20U + igmp_len;
	uint16_t i;

	memset(buf, 0, tot_len);
	buf[0] = 0x45;
	put_be16(buf + 2, (uint16_t)tot_len);
	buf[8] = 1;
	buf[9] = 2;
	put_be32(buf + 12, 0x0a000001U);
	put_be32(buf + 16, 0xe0000016U);
	put_be16(buf + 10, gp_ipv4_checksum(buf, 20));

	buf[20] = 0x22;
	put_be16(buf + 26, 1);
	buf[28] = rec_type;
	buf[29] = 0;
	put_be16(buf + 30, nsrc);
	put_be32(buf + 32, group_ip);
	for (i = 0; i < nsrc; i++)
		put_be32(buf + 36 + i * 4, 0x0a000002U + i);
	put_be16(buf + 22, gp_ipv4_checksum(buf + 20, igmp_len));
	return tot_len;
}

static void test_query_build(void)
{
	uint8_t pkt[64];
	size_t n;

	n = gp_igmp_build_query(pkt, sizeof(pkt), 0xc6120001U, 10);
	assert(n == GP_IGMP_QUERY_PKT_LEN);
	assert(pkt[0] == 0x46);
	assert(pkt[8] == 1);
	assert(pkt[9] == 2);
	assert(gp_ipv4_checksum(pkt, 24) == 0);
	assert(gp_ipv4_checksum(pkt + 24, 8) == 0);
	assert(pkt[24] == 0x11);
	assert(pkt[25] == 10);
}

static void test_igmpv2_and_v3(void)
{
	struct gp_igmp_table tbl;
	uint8_t pkt[128];
	size_t n;
	struct gp_group_key keys[16];

	gp_igmp_init(&tbl);

	n = make_igmpv2_pkt(pkt, 0x16, 0xe00000fbU);
	assert(!gp_igmp_ingest(&tbl, pkt, n, 1000));
	assert(tbl.count == 0);

	n = make_igmpv2_pkt(pkt, 0x16, 0xef0a0001U);
	assert(gp_igmp_ingest(&tbl, pkt, n, 1000));
	assert(tbl.count == 1);
	assert(gp_igmp_contains(&tbl, 0xef0a0001U));

	assert(!gp_igmp_ingest(&tbl, pkt, n, 5000));
	assert(tbl.count == 1);

	n = make_igmpv3_single(pkt, 4, 0xe4060708U, 0);
	assert(gp_igmp_ingest(&tbl, pkt, n, 5000));
	assert(tbl.count == 2);
	assert(gp_igmp_contains(&tbl, 0xe4060708U));

	n = make_igmpv3_single(pkt, 5, 0xe8010203U, 1);
	assert(gp_igmp_ingest(&tbl, pkt, n, 6000));
	assert(tbl.count == 3);

	assert(gp_igmp_export(&tbl, keys, 16) == 3);
	assert(keys[0].port == 0 && keys[1].port == 0 && keys[2].port == 0);

	n = make_igmpv2_pkt(pkt, 0x17, 0xef0a0001U);
	assert(gp_igmp_ingest(&tbl, pkt, n, 7000));
	assert(tbl.count == 2);
	assert(!gp_igmp_contains(&tbl, 0xef0a0001U));

	n = make_igmpv3_single(pkt, 3, 0xe4060708U, 0);
	assert(gp_igmp_ingest(&tbl, pkt, n, 8000));
	assert(tbl.count == 1);

	assert(!gp_igmp_expire(&tbl, 27000, 22000));
	assert(tbl.count == 1);
	assert(gp_igmp_expire(&tbl, 29000, 22000));
	assert(tbl.count == 0);
}

static void test_igmp_parse_join_and_leave(void)
{
	uint8_t pkt[64];
	uint32_t joins[4];
	uint32_t leaves[4];
	size_t njoins = 0;
	size_t nleaves = 0;
	size_t n;

	n = make_igmpv2_pkt(pkt, 0x16, 0xef01010aU);
	assert(gp_igmp_parse(pkt, n, joins, &njoins, 4, leaves, &nleaves, 4) == 0);
	assert(njoins == 1 && joins[0] == 0xef01010aU);
	assert(nleaves == 0);

	n = make_igmpv2_pkt(pkt, 0x17, 0xef01010aU);
	assert(gp_igmp_parse(pkt, n, joins, &njoins, 4, leaves, &nleaves, 4) == 0);
	assert(njoins == 0);
	assert(nleaves == 1 && leaves[0] == 0xef01010aU);

	n = make_igmpv3_single(pkt, 3, 0xef01010bU, 0);
	assert(gp_igmp_parse(pkt, n, joins, &njoins, 4, leaves, &nleaves, 4) == 0);
	assert(njoins == 0);
	assert(nleaves == 1 && leaves[0] == 0xef01010bU);
}

int main(void)
{
	test_query_build();
	test_igmpv2_and_v3();
	test_igmp_parse_join_and_leave();
	printf("test_igmp: PASS\n");
	return 0;
}
