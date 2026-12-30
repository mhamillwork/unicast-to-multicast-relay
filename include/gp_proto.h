/* SPDX-License-Identifier: MIT */
#ifndef GP_PROTO_H
#define GP_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GP_CTRL_MAGIC		0x47504332U	/* "GPC2" */
#define GP_MEM_MAGIC		0x47504d31U	/* "GPM1" */
#define GP_PUB_MAGIC		0x47504947U	/* "GPIG" gp-igmp membership publish */

#define GP_VXLAN_HDR_LEN	8U
#define GP_ETH_HDR_LEN		14U
#define GP_VXLAN_OVERHEAD	(GP_VXLAN_HDR_LEN + GP_ETH_HDR_LEN)
#define GP_VXLAN_FLAG_I		0x08U
#define GP_VNI_MAX		0x00ffffffU
#define GP_DATA_HDR_LEN		GP_VXLAN_OVERHEAD	/* VXLAN + inner Ethernet */
#define GP_CTRL_HDR_LEN		24U
#define GP_CTRL_GROUP_ENTRY_LEN	6U
#define GP_CTRL_CHUNK_GROUPS	200U		/* <= 1224B per UDP HB chunk */
#define GP_CTRL_MAX_CHUNKS	8U
#define GP_MEM_MSG_LEN		12U
#define GP_PUB_HDR_LEN		20U
#define GP_PUB_GROUP_ENTRY_LEN	8U
#define GP_PUB_MAX_GROUPS	160U		/* keep publish datagrams under 1400B */

#define GP_CTRL_FLAG_DATA_EP		0x01U	/* HB_ACK carries reflector data IP:port */
#define GP_CTRL_FLAG_BRIDGE		0x02U	/* heartbeat from the Cilium-mode cluster bridge */
#define GP_CTRL_FLAG_BRIDGE_STANDBY	0x04U	/* idle bridge standby */

#define GP_PUB_FLAG_POD_MEMBER		0x0001U
#define GP_PUB_FLAG_SEND_SEEN		0x0002U
#define GP_PUB_HDR_FLAG_REPLY		0x0001U	/* gossip reply; do not answer */

#define GP_MAX_GROUPS		512U
#define GP_MAX_GATEWAYS		4096U
#define GP_MAX_LOCAL_MEMBERS	256U
#define GP_DEFAULT_MAX_PAYLOAD	1350U
#define GP_HARD_MAX_PAYLOAD	65000U
#define GP_IPV4_UDP_HDR_LEN	28U

#define GP_DEFAULT_DATA_PORT	7000U
#define GP_DEFAULT_CTRL_PORT	7001U
#define GP_DEFAULT_MEM_PORT	7002U
#define GP_DEFAULT_PUB_PORT	7003U
#define GP_DEFAULT_HEALTH_PORT	7004U

#define GP_DEFAULT_HB_MS	1000U
#define GP_DEFAULT_HB_MISS	3U

#define GP_CTRL_BUF_MAX		(GP_CTRL_HDR_LEN + \
				 GP_MAX_GROUPS * GP_CTRL_GROUP_ENTRY_LEN)

enum gp_ctrl_type {
	GP_CTRL_HB	= 1,
	GP_CTRL_HB_ACK	= 2,
	GP_CTRL_INTEREST = 3,	/* reflector -> bridge: outside group interest */
};

enum gp_mem_type {
	GP_MEM_JOIN	= 1,
	GP_MEM_LEAVE	= 2,
	GP_MEM_ACK	= 3,
};

/*
 * Group identity: (group_ip, port), both in host byte order.
 * In node mode without a multicast address, ip is 0 (0.0.0.0).
 */
struct gp_group_key {
	uint32_t ip;
	uint16_t port;
};

static inline bool gp_group_key_eq(const struct gp_group_key *a,
				   const struct gp_group_key *b)
{
	return a->ip == b->ip && a->port == b->port;
}

/* L4 roles reconstruct IPv4/UDP, so the UDP payload must fit in max_payload. */
static inline bool gp_l4_payload_ok(uint16_t max_payload, size_t udp_len)
{
	return max_payload >= GP_IPV4_UDP_HDR_LEN &&
	       udp_len <= (size_t)max_payload - GP_IPV4_UDP_HDR_LEN;
}

/* Decoded unicast VXLAN data frame: VNI is the cluster id. */
struct gp_vxlan_pkt {
	uint32_t	vni;
	uint32_t	group_ip;	/* inner IPv4 dest, host order */
	uint16_t	group_port;	/* inner UDP dest port */
	uint32_t	src_ip;		/* inner IPv4 src, host order */
	uint16_t	src_port;	/* inner UDP src port */
	const uint8_t	*ip_pkt;
	uint16_t	ip_len;
	const uint8_t	*udp_payload;
	uint16_t	udp_payload_len;
};

struct gp_ctrl_msg {
	uint32_t		cluster_id;
	uint32_t		gw_id;
	uint32_t		seq;
	uint16_t		data_port;
	uint16_t		group_count;
	uint8_t			type;
	uint8_t			chunk_idx;	/* 0-based chunk index */
	uint8_t			chunk_total;	/* 0 or 1 = single chunk */
	uint8_t			flags;
	struct gp_group_key	groups[GP_MAX_GROUPS];
};

struct gp_mem_msg {
	uint8_t  type;
	uint16_t group_port;
	uint16_t member_port;
};

struct gp_pub_group {
	uint32_t	ip;
	uint16_t	port;
	uint16_t	flags;
};

struct gp_pub_msg {
	uint32_t		node_id;
	uint32_t		cilium_ip;	/* host byte order */
	uint32_t		seq;
	uint16_t		group_count;
	uint16_t		flags;
	struct gp_pub_group	groups[GP_PUB_MAX_GROUPS];
};

/*
 * Explicit big-endian encode/decode helpers. No unaligned struct casts.
 */
size_t gp_vxlan_encode_ip(uint8_t *dst, size_t dst_cap, uint32_t vni,
			  const uint8_t *ip_pkt, size_t ip_len);
size_t gp_vxlan_encode_udp(uint8_t *dst, size_t dst_cap, uint32_t vni,
			   uint32_t src_ip, uint16_t src_port,
			   uint32_t group_ip, uint16_t group_port,
			   const uint8_t *payload, size_t payload_len);
int gp_vxlan_decode(const uint8_t *src, size_t src_len,
		    struct gp_vxlan_pkt *out);

size_t gp_encode_ctrl(uint8_t *dst, size_t dst_cap,
		      const struct gp_ctrl_msg *msg);
int gp_decode_ctrl(const uint8_t *src, size_t src_len,
		   struct gp_ctrl_msg *msg);

size_t gp_encode_mem(uint8_t *dst, size_t dst_cap,
		     const struct gp_mem_msg *msg);
int gp_decode_mem(const uint8_t *src, size_t src_len,
		  struct gp_mem_msg *msg);

size_t gp_encode_pub(uint8_t *dst, size_t dst_cap,
		     const struct gp_pub_msg *msg);
int gp_decode_pub(const uint8_t *src, size_t src_len,
		  struct gp_pub_msg *msg);

#endif /* GP_PROTO_H */
