/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gp_proto.h"

static void test_vxlan_udp_roundtrip(void)
{
	const uint8_t payload[] = "hello-mcast";
	uint8_t wire[256];
	struct gp_vxlan_pkt out;
	size_t n;

	n = gp_vxlan_encode_udp(wire, sizeof(wire), 1001,
				0x0a000001U, 40000,
				0xef01010aU, 5000,
				payload, 11);
	assert(n == GP_VXLAN_OVERHEAD + 20U + 8U + 11U);
	assert(wire[0] == GP_VXLAN_FLAG_I);
	assert(wire[6] == 0xe9); /* VNI 1001 */

	assert(gp_vxlan_decode(wire, n, &out) == 0);
	assert(out.vni == 1001);
	assert(out.group_ip == 0xef01010aU);
	assert(out.group_port == 5000);
	assert(out.src_ip == 0x0a000001U);
	assert(out.src_port == 40000);
	assert(out.udp_payload_len == 11);
	assert(memcmp(out.udp_payload, payload, 11) == 0);

	wire[0] ^= 0xff;
	assert(gp_vxlan_decode(wire, n, &out) < 0);
	wire[0] ^= 0xff;
	assert(gp_vxlan_decode(wire, n - 1, &out) < 0);

	n = gp_vxlan_encode_udp(wire, sizeof(wire), 1001,
				0x0a000001U, 40000,
				0x0a000002U, 5000,
				payload, 11);
	assert(n == 0);

	n = gp_vxlan_encode_udp(wire, sizeof(wire), 0,
				0x0a000001U, 40000,
				0xef01010aU, 5000,
				payload, 11);
	assert(n == 0);

	n = gp_vxlan_encode_udp(wire, sizeof(wire), 0x01000000U,
				0x0a000001U, 40000,
				0xef01010aU, 5000,
				payload, 11);
	assert(n == 0);
}

static void test_vxlan_fragment_roundtrip(void)
{
	uint8_t ip[28];
	uint8_t wire[64];
	struct gp_vxlan_pkt out;
	size_t n;

	memset(ip, 0, sizeof(ip));
	ip[0] = 0x45;
	ip[2] = 0;
	ip[3] = 28;
	ip[8] = 1;
	ip[9] = 17;
	ip[12] = 10;
	ip[15] = 1;
	ip[16] = 239;
	ip[17] = 1;
	ip[18] = 1;
	ip[19] = 10;

	ip[6] = 0x20;
	ip[7] = 0;
	ip[20] = 0x9c;
	ip[21] = 0x40;
	ip[22] = 0x13;
	ip[23] = 0x88;
	ip[24] = 0;
	ip[25] = 16;
	n = gp_vxlan_encode_ip(wire, sizeof(wire), 1001, ip, sizeof(ip));
	assert(n == GP_VXLAN_OVERHEAD + 28U);
	assert(gp_vxlan_decode(wire, n, &out) == 0);
	assert(out.group_port == 5000);
	assert(out.src_port == 40000);

	ip[6] = 0;
	ip[7] = 1;
	memset(ip + 20, 0x5a, 8);
	n = gp_vxlan_encode_ip(wire, sizeof(wire), 1001, ip, sizeof(ip));
	assert(n == GP_VXLAN_OVERHEAD + 28U);
	assert(gp_vxlan_decode(wire, n, &out) == 0);
	assert(out.group_ip == 0xef01010aU);
	assert(out.group_port == 0);
	assert(out.udp_payload_len == 8);
}

static void test_ctrl_roundtrip(void)
{
	static struct gp_ctrl_msg in;
	static struct gp_ctrl_msg out;
	static uint8_t wire[GP_CTRL_BUF_MAX];
	size_t n;
	uint16_t i;

	memset(&in, 0, sizeof(in));
	in.cluster_id = 2002;
	in.gw_id = 77;
	in.seq = 9;
	in.data_port = 7000;
	in.type = GP_CTRL_HB;
	in.group_count = 3;
	in.groups[0].ip = 0xef01010aU;
	in.groups[0].port = 5000;
	in.groups[1].ip = 0xef01010bU;
	in.groups[1].port = 5000;
	in.groups[2].ip = 0U;
	in.groups[2].port = 6000;

	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN + 3 * GP_CTRL_GROUP_ENTRY_LEN);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.cluster_id == 2002);
	assert(out.gw_id == 77);
	assert(out.seq == 9);
	assert(out.data_port == 7000);
	assert(out.type == GP_CTRL_HB);
	assert(out.group_count == 3);
	assert(out.groups[0].ip == 0xef01010aU && out.groups[0].port == 5000);
	assert(out.groups[1].ip == 0xef01010bU && out.groups[1].port == 5000);
	assert(out.groups[2].ip == 0U && out.groups[2].port == 6000);

	in.group_count = GP_MAX_GROUPS;
	for (i = 0; i < GP_MAX_GROUPS; i++) {
		in.groups[i].ip = 0xef010000U + (uint32_t)i;
		in.groups[i].port = 5000;
	}
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_BUF_MAX);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.group_count == GP_MAX_GROUPS);
	assert(out.groups[511].ip == 0xef010000U + 511U);

	in.group_count = 0;
	in.chunk_idx = 0;
	in.chunk_total = 1;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.group_count == 0);

	memset(&in, 0, sizeof(in));
	in.cluster_id = 3003;
	in.gw_id = 88;
	in.seq = 42;
	in.data_port = 7000;
	in.type = GP_CTRL_HB;
	in.chunk_idx = 1;
	in.chunk_total = 3;
	in.group_count = GP_CTRL_CHUNK_GROUPS;
	for (i = 0; i < GP_CTRL_CHUNK_GROUPS; i++) {
		in.groups[i].ip = 0xef020001U + (uint32_t)i;
		in.groups[i].port = 0;
	}
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN +
		    GP_CTRL_CHUNK_GROUPS * GP_CTRL_GROUP_ENTRY_LEN);
	assert(n < 1400U);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.chunk_idx == 1 && out.chunk_total == 3);
	assert(out.groups[0].port == 0);

	memset(&in, 0, sizeof(in));
	in.cluster_id = 3003;
	in.gw_id = 88;
	in.seq = 42;
	in.data_port = 7000;
	in.type = GP_CTRL_HB_ACK;
	in.flags = GP_CTRL_FLAG_DATA_EP;
	in.group_count = 1;
	in.groups[0].ip = 0x0af40105U;
	in.groups[0].port = 7000;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert((out.flags & GP_CTRL_FLAG_DATA_EP) != 0);

	memset(&in, 0, sizeof(in));
	in.cluster_id = 3003;
	in.gw_id = 88;
	in.seq = 7;
	in.data_port = 7000;
	in.type = GP_CTRL_INTEREST;
	in.flags = GP_CTRL_FLAG_BRIDGE;
	in.group_count = 1;
	in.groups[0].ip = 0xef01010aU;
	in.groups[0].port = 5000;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.type == GP_CTRL_INTEREST);
	assert((out.flags & GP_CTRL_FLAG_BRIDGE) != 0);

	wire[20] = 99;
	assert(gp_decode_ctrl(wire, n, &out) < 0);

	assert(gp_decode_ctrl(wire, 4, &out) < 0);
	wire[0] ^= 0xff;
	assert(gp_decode_ctrl(wire, n, &out) < 0);
}

static void test_pub_roundtrip(void)
{
	struct gp_pub_msg in;
	struct gp_pub_msg out;
	uint8_t wire[GP_PUB_HDR_LEN + GP_PUB_MAX_GROUPS * GP_PUB_GROUP_ENTRY_LEN];
	size_t n;

	memset(&in, 0, sizeof(in));
	in.node_id = 11;
	in.cilium_ip = 0x0a000001U;
	in.seq = 3;
	in.flags = GP_PUB_HDR_FLAG_REPLY;
	in.group_count = 1;
	in.groups[0].ip = 0xef01010aU;
	in.groups[0].port = 5000;
	in.groups[0].flags = GP_PUB_FLAG_POD_MEMBER;

	n = gp_encode_pub(wire, sizeof(wire), &in);
	assert(n == GP_PUB_HDR_LEN + GP_PUB_GROUP_ENTRY_LEN);
	assert(gp_decode_pub(wire, n, &out) == 0);
	assert(out.node_id == 11);
	assert(out.cilium_ip == 0x0a000001U);
	assert(out.flags == GP_PUB_HDR_FLAG_REPLY);
	assert(out.groups[0].port == 5000);
	assert((out.groups[0].flags & GP_PUB_FLAG_POD_MEMBER) != 0);

	assert(gp_decode_pub(wire, 4, &out) < 0);
}

static void test_mem_roundtrip(void)
{
	struct gp_mem_msg in = {
		.type = GP_MEM_JOIN,
		.group_port = 5000,
		.member_port = 15000,
	};
	struct gp_mem_msg out;
	uint8_t wire[32];
	size_t n;

	n = gp_encode_mem(wire, sizeof(wire), &in);
	assert(n == GP_MEM_MSG_LEN);
	assert(gp_decode_mem(wire, n, &out) == 0);
	assert(out.type == GP_MEM_JOIN);
	assert(out.group_port == 5000);
	assert(out.member_port == 15000);
	assert(gp_decode_mem(wire, n - 1, &out) < 0);
}

int main(void)
{
	test_vxlan_udp_roundtrip();
	test_vxlan_fragment_roundtrip();
	test_ctrl_roundtrip();
	test_mem_roundtrip();
	test_pub_roundtrip();
	printf("test_proto: PASS\n");
	return 0;
}
