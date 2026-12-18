/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gp_proto.h"

static void test_data_roundtrip(void)
{
	struct gp_data_hdr in = {
		.cluster_id = 1001,
		.sender_id = 42,
		.group_ip = 0xef01010aU, /* 239.1.1.10 */
		.group_port = 5000,
		.payload_len = 11,
	};
	const uint8_t payload[] = "hello-mcast";
	uint8_t wire[128];
	struct gp_data_hdr out;
	const uint8_t *out_payload = NULL;
	size_t n;

	n = gp_encode_data(wire, sizeof(wire), &in, payload);
	assert(n == GP_DATA_HDR_LEN + 11);

	assert(gp_decode_data(wire, n, &out, &out_payload) == 0);
	assert(out.cluster_id == in.cluster_id);
	assert(out.sender_id == in.sender_id);
	assert(out.group_ip == 0xef01010aU);
	assert(out.group_port == in.group_port);
	assert(out.payload_len == in.payload_len);
	assert(memcmp(out_payload, payload, 11) == 0);

	/* Corrupt magic */
	wire[0] ^= 0xff;
	assert(gp_decode_data(wire, n, &out, &out_payload) < 0);
	wire[0] ^= 0xff;

	/* Truncated frame */
	assert(gp_decode_data(wire, n - 1, &out, &out_payload) < 0);

	/* Trailing garbage */
	assert(gp_decode_data(wire, n + 1, &out, &out_payload) < 0);

	/* GPD3 (L3 raw IPv4) roundtrip */
	memset(&in, 0, sizeof(in));
	in.cluster_id = 1001;
	in.sender_id = 99;
	in.group_ip = 0xef0a0001U; /* 239.10.0.1 */
	in.group_port = 0;
	in.payload_len = 11;
	in.is_l3 = true;

	n = gp_encode_data(wire, sizeof(wire), &in, payload);
	assert(n == GP_DATA_HDR_LEN + 11);
	assert(wire[3] == '3'); /* "GPD3" */
	assert(gp_decode_data(wire, n, &out, &out_payload) == 0);
	assert(out.is_l3);
	assert(out.group_ip == 0xef0a0001U);
	assert(out.group_port == 0);
	assert(memcmp(out_payload, payload, 11) == 0);

	/* GPD3 rejects non-multicast destination IP */
	in.group_ip = 0x0a000001U;
	n = gp_encode_data(wire, sizeof(wire), &in, payload);
	assert(gp_decode_data(wire, n, &out, &out_payload) < 0);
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
	/* Same port 5000 on two distinct multicast IPs */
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

	/* Max capacity roundtrip (GP_MAX_GROUPS = 512) */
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
	assert(out.groups[511].port == 5000);

	/* Empty group list (leave all) */
	in.group_count = 0;
	in.chunk_idx = 0;
	in.chunk_total = 1;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.group_count == 0);
	assert(out.chunk_idx == 0 && out.chunk_total == 1);

	/* Chunked GPC2 with L3 (mcast_ip, port=0) entries fits under 1400B MTU */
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
	assert(out.group_count == GP_CTRL_CHUNK_GROUPS);
	assert(out.groups[0].ip == 0xef020001U && out.groups[0].port == 0);

	/* HB_ACK carrying reflector DATA_EP flag */
	memset(&in, 0, sizeof(in));
	in.cluster_id = 3003;
	in.gw_id = 88;
	in.seq = 42;
	in.data_port = 7000;
	in.type = GP_CTRL_HB_ACK;
	in.flags = GP_CTRL_FLAG_DATA_EP;
	in.group_count = 1;
	in.groups[0].ip = 0x0af40105U; /* 10.244.1.5 */
	in.groups[0].port = 7000;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN + GP_CTRL_GROUP_ENTRY_LEN);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert((out.flags & GP_CTRL_FLAG_DATA_EP) != 0);
	assert(out.groups[0].ip == 0x0af40105U && out.groups[0].port == 7000);

	/* Invalid type */
	wire[20] = 99;
	assert(gp_decode_ctrl(wire, n, &out) < 0);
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

	/* Bad length */
	assert(gp_decode_mem(wire, n - 1, &out) < 0);
}

int main(void)
{
	test_data_roundtrip();
	test_ctrl_roundtrip();
	test_mem_roundtrip();
	printf("test_proto: PASS\n");
	return 0;
}
