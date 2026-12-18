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

size_t gp_encode_data(uint8_t *dst, size_t dst_cap,
		      const struct gp_data_hdr *hdr,
		      const uint8_t *payload)
{
	size_t total;

	if (!dst || !hdr)
		return 0;
	if (hdr->payload_len > 0 && !payload)
		return 0;

	total = GP_DATA_HDR_LEN + (size_t)hdr->payload_len;
	if (total > dst_cap)
		return 0;

	put_be32(dst + 0, hdr->is_l3 ? GP_DATA_L3_MAGIC : GP_DATA_MAGIC);
	put_be32(dst + 4, hdr->cluster_id);
	put_be32(dst + 8, hdr->sender_id);
	put_be32(dst + 12, hdr->group_ip);
	put_be16(dst + 16, hdr->is_l3 ? 0U : hdr->group_port);
	put_be16(dst + 18, hdr->payload_len);

	if (hdr->payload_len > 0)
		memcpy(dst + GP_DATA_HDR_LEN, payload, hdr->payload_len);

	return total;
}

int gp_decode_data(const uint8_t *src, size_t src_len,
		   struct gp_data_hdr *hdr,
		   const uint8_t **payload_out)
{
	uint32_t magic;
	uint16_t plen;

	if (!src || !hdr || src_len < GP_DATA_HDR_LEN)
		return -1;

	magic = get_be32(src + 0);
	if (magic == GP_DATA_MAGIC) {
		hdr->is_l3 = false;
	} else if (magic == GP_DATA_L3_MAGIC) {
		hdr->is_l3 = true;
	} else {
		return -1;
	}

	hdr->cluster_id = get_be32(src + 4);
	hdr->sender_id = get_be32(src + 8);
	hdr->group_ip = get_be32(src + 12);
	hdr->group_port = hdr->is_l3 ? 0U : get_be16(src + 16);
	plen = get_be16(src + 18);
	hdr->payload_len = plen;

	if (hdr->cluster_id == 0 || hdr->sender_id == 0)
		return -1;
	if (!hdr->is_l3 && hdr->group_port == 0)
		return -1;
	if (hdr->is_l3 && !is_mcast_host(hdr->group_ip))
		return -1;
	if (src_len != GP_DATA_HDR_LEN + (size_t)plen)
		return -1;

	if (payload_out)
		*payload_out = src + GP_DATA_HDR_LEN;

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
	if (msg->type != GP_CTRL_HB && msg->type != GP_CTRL_HB_ACK)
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
