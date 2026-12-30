/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gp_mcast_ctrl.h"
#include "gp_proto.h"

static void test_join_creates_group_and_local_subscriber(void)
{
	struct gp_mcast_state st;
	struct gp_mcast_plan plan;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_join(&st, 0xef01010aU, 0x0a0a0002U, 12, 1000));
	assert(gp_mcast_group_known(&st, 0xef01010aU));

	gp_mcast_build_plan(&st, &plan);
	assert(plan.count == 1);
	assert(plan.groups[0].group_ip == 0xef01010aU);
	assert(plan.groups[0].create);
	assert(plan.groups[0].local_count == 1);
	assert(plan.groups[0].local_pod_ips[0] == 0x0a0a0002U);
}

static void test_send_only_creates_group(void)
{
	struct gp_mcast_state st;
	struct gp_mcast_plan plan;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_send(&st, 0xef01010bU, 5000, 1000));
	gp_mcast_build_plan(&st, &plan);
	assert(plan.count == 1);
	assert(plan.groups[0].group_ip == 0xef01010bU);
}

static void test_leave_one_group_keeps_the_other(void)
{
	struct gp_mcast_state st;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_join(&st, 0xef01010aU, 0x0a0a0002U, 12, 1000));
	assert(gp_mcast_note_join(&st, 0xef01010bU, 0x0a0a0002U, 12, 1000));
	assert(gp_mcast_note_leave(&st, 0xef01010aU, 0x0a0a0002U));
	assert(!gp_mcast_group_known(&st, 0xef01010aU));
	assert(gp_mcast_group_known(&st, 0xef01010bU));
}

static void test_drop_pod_then_reuse_ip(void)
{
	struct gp_mcast_state st;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_join(&st, 0xef01010aU, 0x0a0a0002U, 12, 1000));
	assert(gp_mcast_drop_pod(&st, 0x0a0a0002U));
	assert(!gp_mcast_group_known(&st, 0xef01010aU));
	assert(gp_mcast_note_join(&st, 0xef01010cU, 0x0a0a0002U, 13, 2000));
	assert(gp_mcast_group_known(&st, 0xef01010cU));
	assert(!gp_mcast_group_known(&st, 0xef01010aU));
}

static void test_remote_subscriber_only_for_nodes_with_members(void)
{
	struct gp_mcast_state st;
	struct gp_mcast_plan plan;
	struct gp_pub_msg peer;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_join(&st, 0xef01010aU, 0x0a0a0002U, 12, 1000));

	memset(&peer, 0, sizeof(peer));
	peer.node_id = 2;
	peer.cilium_ip = 0x0a000002U;
	peer.group_count = 1;
	peer.groups[0].ip = 0xef01010aU;
	peer.groups[0].port = 5000;
	peer.groups[0].flags = GP_PUB_FLAG_POD_MEMBER;
	assert(gp_mcast_note_peer(&st, &peer, 1000));

	gp_mcast_build_plan(&st, &plan);
	assert(plan.groups[0].remote_count == 1);

	peer.node_id = 3;
	peer.cilium_ip = 0x0a000003U;
	peer.groups[0].ip = 0xef01010dU;
	assert(gp_mcast_note_peer(&st, &peer, 1000));
	gp_mcast_build_plan(&st, &plan);
	assert(plan.groups[0].remote_count == 1);
}

static void test_expire_keeps_pod_join_and_drops_stale_send(void)
{
	struct gp_mcast_state st;

	gp_mcast_state_init(&st, 1, 0x0a000001U);
	assert(gp_mcast_note_join(&st, 0xef01010aU, 0x0a0a0002U, 12, 1000));
	assert(!gp_mcast_expire(&st, 30000, 25000));
	assert(gp_mcast_group_known(&st, 0xef01010aU));

	assert(gp_mcast_note_send(&st, 0xef01010bU, 5000, 1000));
	assert(gp_mcast_expire(&st, 30000, 25000));
	assert(!gp_mcast_group_known(&st, 0xef01010bU));
	assert(gp_mcast_group_known(&st, 0xef01010aU));
}

int main(void)
{
	test_join_creates_group_and_local_subscriber();
	test_send_only_creates_group();
	test_leave_one_group_keeps_the_other();
	test_drop_pod_then_reuse_ip();
	test_remote_subscriber_only_for_nodes_with_members();
	test_expire_keeps_pod_join_and_drops_stale_send();
	printf("test_mcast_ctrl: PASS\n");
	return 0;
}
