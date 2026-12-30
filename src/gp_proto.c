/* SPDX-License-Identifier: MIT */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif
#include <string.h>

#include "gp_proto.h"

static void put_be16(uint8_t *p, uint16_t v)
{
	uint16_t be = htons(v);

	memcpy(p, &be, sizeof(be));
}

static void put_be32(uint8_t *p, uint32_t v)
{
	uint32_t be = htonl(v);

	memcpy(p, &be, sizeof(be));
}

static uint16_t get_be16(const uint8_t *p)
{
	uint16_t be;

	memcpy(&be, p, sizeof(be));
	return ntohs(be);
}

static uint32_t get_be32(const uint8_t *p)
{
	uint32_t be;

	memcpy(&be, p, sizeof(be));
	return ntohl(be);
}

static bool is_mcast_host(uint32_t ip_host)
{
	return (ip_host & 0xf0000000U) == 0xe0000000U;
}

static uint16_t ipv4_checksum(const uint8_t *data, size_t len)
{
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		sum += get_be16(data + i);
	if (len & 1U)
		sum += (uint32_t)data[len - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);
	return (uint16_t)(~sum & 0xffffU);
}

static void fill_mcast_eth(uint8_t *eth, uint32_t group_ip)
{
	eth[0] = 0x01;
	eth[1] = 0x00;
	eth[2] = 0x5e;
	eth[3] = (uint8_t)((group_ip >> 16) & 0x7fU);
	eth[4] = (uint8_t)((group_ip >> 8) & 0xffU);
	eth[5] = (uint8_t)(group_ip & 0xffU);
	eth[6] = 0x02;
	eth[7] = 0x00;
	eth[8] = 0x00;
	eth[9] = 0x00;
	eth[10] = 0x00;
	eth[11] = 0x01;
	eth[12] = 0x08;
	eth[13] = 0x00;
}

size_t gp_vxlan_encode_ip(uint8_t *dst, size_t dst_cap, uint32_t vni,
			  const uint8_t *ip_pkt, size_t ip_len)
{
	uint32_t group_ip;
	size_t ihl;
	size_t tot_len;
	size_t total;

	if (!dst || !ip_pkt || ip_len < 20U || ip_len > GP_HARD_MAX_PAYLOAD)
		return 0;
	if (vni == 0 || vni > GP_VNI_MAX)
		return 0;
	if ((ip_pkt[0] >> 4) != 4U)
		return 0;
	ihl = (size_t)(ip_pkt[0] & 0x0fU) * 4U;
	tot_len = get_be16(ip_pkt + 2);
	if (ihl < 20U || tot_len < ihl || tot_len > ip_len)
		return 0;
	group_ip = get_be32(ip_pkt + 16);
	if (!is_mcast_host(group_ip))
		return 0;

	total = GP_VXLAN_OVERHEAD + tot_len;
	if (total > dst_cap)
		return 0;

	dst[0] = GP_VXLAN_FLAG_I;
	dst[1] = 0;
	dst[2] = 0;
	dst[3] = 0;
	dst[4] = (uint8_t)((vni >> 16) & 0xffU);
	dst[5] = (uint8_t)((vni >> 8) & 0xffU);
	dst[6] = (uint8_t)(vni & 0xffU);
	dst[7] = 0;
	fill_mcast_eth(dst + GP_VXLAN_HDR_LEN, group_ip);
	memcpy(dst + GP_VXLAN_OVERHEAD, ip_pkt, tot_len);
	return total;
}

size_t gp_vxlan_encode_udp(uint8_t *dst, size_t dst_cap, uint32_t vni,
			   uint32_t src_ip, uint16_t src_port,
			   uint32_t group_ip, uint16_t group_port,
			   const uint8_t *payload, size_t payload_len)
{
	uint8_t ip[20U + 8U + GP_HARD_MAX_PAYLOAD];
	size_t ip_len;
	uint16_t udp_len;

	if (payload_len > 0 && !payload)
		return 0;
	if (payload_len > GP_HARD_MAX_PAYLOAD - 28U)
		return 0;
	if (group_port == 0 || src_port == 0)
		return 0;

	udp_len = (uint16_t)(8U + payload_len);
	ip_len = 20U + (size_t)udp_len;
	memset(ip, 0, 20U);
	ip[0] = 0x45;
	put_be16(ip + 2, (uint16_t)ip_len);
	ip[8] = 1;		/* TTL */
	ip[9] = 17;		/* UDP */
	put_be32(ip + 12, src_ip);
	put_be32(ip + 16, group_ip);
	put_be16(ip + 10, ipv4_checksum(ip, 20U));

	put_be16(ip + 20, src_port);
	put_be16(ip + 22, group_port);
	put_be16(ip + 24, udp_len);
	put_be16(ip + 26, 0);	/* IPv4 UDP checksum optional */
	if (payload_len > 0)
		memcpy(ip + 28, payload, payload_len);

	return gp_vxlan_encode_ip(dst, dst_cap, vni, ip, ip_len);
}

int gp_vxlan_decode(const uint8_t *src, size_t src_len,
		    struct gp_vxlan_pkt *out)
{
	const uint8_t *eth;
	const uint8_t *ip;
	size_t ip_len;
	size_t ihl;
	size_t tot_len;
	size_t udp_off;
	uint16_t udp_len;
	uint32_t vni;

	if (!src || !out || src_len < GP_VXLAN_OVERHEAD + 20U)
		return -1;
	if ((src[0] & GP_VXLAN_FLAG_I) == 0)
		return -1;

	vni = ((uint32_t)src[4] << 16) | ((uint32_t)src[5] << 8) |
	      (uint32_t)src[6];
	if (vni == 0)
		return -1;

	eth = src + GP_VXLAN_HDR_LEN;
	if (eth[12] != 0x08 || eth[13] != 0x00)
		return -1;

	ip = eth + GP_ETH_HDR_LEN;
	ip_len = src_len - GP_VXLAN_OVERHEAD;
	if ((ip[0] >> 4) != 4U)
		return -1;
	ihl = (size_t)(ip[0] & 0x0fU) * 4U;
	tot_len = get_be16(ip + 2);
	if (ihl < 20U || tot_len < ihl || tot_len > ip_len)
		return -1;
	if (ip[9] != 17U)
		return -1;
	if (!is_mcast_host(get_be32(ip + 16)))
		return -1;

	memset(out, 0, sizeof(*out));
	out->vni = vni;
	out->src_ip = get_be32(ip + 12);
	out->group_ip = get_be32(ip + 16);
	out->ip_pkt = ip;
	out->ip_len = (uint16_t)tot_len;

	/* Non-first fragments carry no UDP header. Port stays 0. */
	if ((((uint16_t)ip[6] << 8) | ip[7]) & 0x1fffU) {
		out->udp_payload = ip + ihl;
		out->udp_payload_len = (uint16_t)(tot_len - ihl);
		return 0;
	}

	if (tot_len < ihl + 8U)
		return -1;
	udp_off = ihl;
	udp_len = get_be16(ip + udp_off + 4);
	if (udp_len < 8U)
		return -1;
	/* First fragment may be shorter than the full UDP length. */
	if ((ip[6] & 0x20U) == 0 && udp_off + udp_len > tot_len)
		return -1;

	out->src_port = get_be16(ip + udp_off);
	out->group_port = get_be16(ip + udp_off + 2);
	if (out->group_port == 0 || out->src_port == 0)
		return -1;
	if (tot_len >= udp_off + 8U) {
		out->udp_payload = ip + udp_off + 8U;
		out->udp_payload_len = (uint16_t)(tot_len - udp_off - 8U);
	}
	return 0;
}

size_t gp_encode_ctrl(uint8_t *dst, size_t dst_cap,
		      const struct gp_ctrl_msg *msg)
{
	size_t total;
	uint16_t i;
	uint8_t chunk_total;
	uint8_t chunk_idx;

	if (!dst || !msg || msg->group_count > GP_MAX_GROUPS)
		return 0;

	chunk_total = (msg->chunk_total == 0) ? 1U : msg->chunk_total;
	chunk_idx = msg->chunk_idx;
	if (chunk_total > GP_CTRL_MAX_CHUNKS || chunk_idx >= chunk_total)
		return 0;

	total = GP_CTRL_HDR_LEN +
		(size_t)msg->group_count * GP_CTRL_GROUP_ENTRY_LEN;
	if (total > dst_cap)
		return 0;

	put_be32(dst + 0, GP_CTRL_MAGIC);
	put_be32(dst + 4, msg->cluster_id);
	put_be32(dst + 8, msg->gw_id);
	put_be32(dst + 12, msg->seq);
	put_be16(dst + 16, msg->data_port);
	put_be16(dst + 18, msg->group_count);
	dst[20] = msg->type;
	dst[21] = chunk_idx;
	dst[22] = chunk_total;
	dst[23] = msg->flags;

	for (i = 0; i < msg->group_count; i++) {
		size_t off = GP_CTRL_HDR_LEN +
			     (size_t)i * GP_CTRL_GROUP_ENTRY_LEN;

		put_be32(dst + off, msg->groups[i].ip);
		put_be16(dst + off + 4, msg->groups[i].port);
	}

	return total;
}

int gp_decode_ctrl(const uint8_t *src, size_t src_len,
		   struct gp_ctrl_msg *msg)
{
	uint32_t magic;
	uint16_t count;
	uint16_t i;

	if (!src || !msg || src_len < GP_CTRL_HDR_LEN)
		return -1;

	magic = get_be32(src + 0);
	if (magic != GP_CTRL_MAGIC)
		return -1;

	msg->cluster_id = get_be32(src + 4);
	msg->gw_id = get_be32(src + 8);
	msg->seq = get_be32(src + 12);
	msg->data_port = get_be16(src + 16);
	count = get_be16(src + 18);
	msg->group_count = count;
	msg->type = src[20];
	msg->chunk_idx = src[21];
	msg->chunk_total = (src[22] == 0) ? 1U : src[22];
	msg->flags = src[23];

	if (msg->cluster_id == 0)
		return -1;
	if (msg->type != GP_CTRL_HB && msg->type != GP_CTRL_HB_ACK &&
	    msg->type != GP_CTRL_INTEREST)
		return -1;
	if (msg->chunk_total > GP_CTRL_MAX_CHUNKS ||
	    msg->chunk_idx >= msg->chunk_total)
		return -1;
	if (count > GP_MAX_GROUPS)
		return -1;
	if (src_len != GP_CTRL_HDR_LEN +
		       (size_t)count * GP_CTRL_GROUP_ENTRY_LEN)
		return -1;

	for (i = 0; i < count; i++) {
		size_t off = GP_CTRL_HDR_LEN +
			     (size_t)i * GP_CTRL_GROUP_ENTRY_LEN;
		uint32_t ip = get_be32(src + off);
		uint16_t port = get_be16(src + off + 4);

		msg->groups[i].ip = ip;
		msg->groups[i].port = port;
		/*
		 * Port 0 is valid only for L3 multicast group subscriptions
		 * (ip in 224.0.0.0/4).
		 */
		if (port == 0 && !is_mcast_host(ip))
			return -1;
	}

	return 0;
}

size_t gp_encode_mem(uint8_t *dst, size_t dst_cap,
		     const struct gp_mem_msg *msg)
{
	if (!dst || !msg || dst_cap < GP_MEM_MSG_LEN)
		return 0;

	put_be32(dst + 0, GP_MEM_MAGIC);
	dst[4] = msg->type;
	dst[5] = 0;
	put_be16(dst + 6, msg->group_port);
	put_be16(dst + 8, msg->member_port);
	put_be16(dst + 10, 0);

	return GP_MEM_MSG_LEN;
}

int gp_decode_mem(const uint8_t *src, size_t src_len,
		  struct gp_mem_msg *msg)
{
	uint32_t magic;

	if (!src || !msg || src_len != GP_MEM_MSG_LEN)
		return -1;

	magic = get_be32(src + 0);
	if (magic != GP_MEM_MAGIC)
		return -1;

	msg->type = src[4];
	msg->group_port = get_be16(src + 6);
	msg->member_port = get_be16(src + 8);

	if (msg->type != GP_MEM_JOIN && msg->type != GP_MEM_LEAVE &&
	    msg->type != GP_MEM_ACK)
		return -1;
	if (msg->group_port == 0)
		return -1;
	if (msg->type != GP_MEM_ACK && msg->member_port == 0)
		return -1;

	return 0;
}

size_t gp_encode_pub(uint8_t *dst, size_t dst_cap,
		     const struct gp_pub_msg *msg)
{
	size_t total;
	uint16_t i;

	if (!dst || !msg || msg->group_count > GP_PUB_MAX_GROUPS)
		return 0;

	total = GP_PUB_HDR_LEN +
		(size_t)msg->group_count * GP_PUB_GROUP_ENTRY_LEN;
	if (total > dst_cap)
		return 0;

	put_be32(dst + 0, GP_PUB_MAGIC);
	put_be32(dst + 4, msg->node_id);
	put_be32(dst + 8, msg->cilium_ip);
	put_be32(dst + 12, msg->seq);
	put_be16(dst + 16, msg->group_count);
	put_be16(dst + 18, msg->flags);

	for (i = 0; i < msg->group_count; i++) {
		size_t off = GP_PUB_HDR_LEN +
			     (size_t)i * GP_PUB_GROUP_ENTRY_LEN;

		put_be32(dst + off, msg->groups[i].ip);
		put_be16(dst + off + 4, msg->groups[i].port);
		put_be16(dst + off + 6, msg->groups[i].flags);
	}

	return total;
}

int gp_decode_pub(const uint8_t *src, size_t src_len,
		  struct gp_pub_msg *msg)
{
	uint32_t magic;
	uint16_t count;
	uint16_t i;

	if (!src || !msg || src_len < GP_PUB_HDR_LEN)
		return -1;

	magic = get_be32(src + 0);
	if (magic != GP_PUB_MAGIC)
		return -1;

	msg->node_id = get_be32(src + 4);
	msg->cilium_ip = get_be32(src + 8);
	msg->seq = get_be32(src + 12);
	count = get_be16(src + 16);
	msg->group_count = count;
	msg->flags = get_be16(src + 18);

	if (msg->node_id == 0 || count > GP_PUB_MAX_GROUPS)
		return -1;
	if (src_len != GP_PUB_HDR_LEN +
		       (size_t)count * GP_PUB_GROUP_ENTRY_LEN)
		return -1;

	for (i = 0; i < count; i++) {
		size_t off = GP_PUB_HDR_LEN +
			     (size_t)i * GP_PUB_GROUP_ENTRY_LEN;
		uint32_t ip = get_be32(src + off);

		if (!is_mcast_host(ip))
			return -1;
		msg->groups[i].ip = ip;
		msg->groups[i].port = get_be16(src + off + 4);
		msg->groups[i].flags = get_be16(src + off + 6);
	}

	return 0;
}
