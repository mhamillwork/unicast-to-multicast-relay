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
}

static void test_ctrl_roundtrip(void)
{
	struct gp_ctrl_msg in;
	struct gp_ctrl_msg out;
	uint8_t wire[512];
	size_t n;

	memset(&in, 0, sizeof(in));
	in.cluster_id = 2002;
	in.gw_id = 77;
	in.seq = 9;
	in.data_port = 7000;
	in.type = GP_CTRL_HB;
	in.group_count = 3;
	in.groups[0] = 5000;
	in.groups[1] = 5001;
	in.groups[2] = 6000;

	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN + 6);

	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.cluster_id == 2002);
	assert(out.gw_id == 77);
	assert(out.seq == 9);
	assert(out.data_port == 7000);
	assert(out.type == GP_CTRL_HB);
	assert(out.group_count == 3);
	assert(out.groups[0] == 5000);
	assert(out.groups[1] == 5001);
	assert(out.groups[2] == 6000);

	/* Empty group list (leave all) */
	in.group_count = 0;
	n = gp_encode_ctrl(wire, sizeof(wire), &in);
	assert(n == GP_CTRL_HDR_LEN);
	assert(gp_decode_ctrl(wire, n, &out) == 0);
	assert(out.group_count == 0);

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
