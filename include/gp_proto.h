/* SPDX-License-Identifier: MIT */
#ifndef GP_PROTO_H
#define GP_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define GP_DATA_MAGIC		0x47504431U	/* "GPD1" */
#define GP_CTRL_MAGIC		0x47504331U	/* "GPC1" */
#define GP_MEM_MAGIC		0x47504d31U	/* "GPM1" */

#define GP_DATA_HDR_LEN		16U
#define GP_CTRL_HDR_LEN		24U
#define GP_MEM_MSG_LEN		12U

#define GP_MAX_GROUPS		64U
#define GP_MAX_GATEWAYS		256U
#define GP_MAX_LOCAL_MEMBERS	256U
#define GP_DEFAULT_MAX_PAYLOAD	1350U
#define GP_HARD_MAX_PAYLOAD	65000U

#define GP_DEFAULT_DATA_PORT	7000U
#define GP_DEFAULT_CTRL_PORT	7001U
#define GP_DEFAULT_MEM_PORT	7002U

#define GP_DEFAULT_HB_MS	1000U
#define GP_DEFAULT_HB_MISS	3U

enum gp_ctrl_type {
	GP_CTRL_HB	= 1,
	GP_CTRL_HB_ACK	= 2,
};

enum gp_mem_type {
	GP_MEM_JOIN	= 1,
	GP_MEM_LEAVE	= 2,
	GP_MEM_ACK	= 3,
};

struct gp_data_hdr {
	uint32_t cluster_id;
	uint32_t sender_id;
	uint16_t group_port;
	uint16_t payload_len;
};

struct gp_ctrl_msg {
	uint32_t cluster_id;
	uint32_t gw_id;
	uint32_t seq;
	uint16_t data_port;
	uint16_t group_count;
	uint8_t  type;
	uint16_t groups[GP_MAX_GROUPS];
};

struct gp_mem_msg {
	uint8_t  type;
	uint16_t group_port;
	uint16_t member_port;
};

/*
 * Explicit big-endian encode/decode helpers. No unaligned struct casts.
 */
size_t gp_encode_data(uint8_t *dst, size_t dst_cap,
		      const struct gp_data_hdr *hdr,
		      const uint8_t *payload);
int gp_decode_data(const uint8_t *src, size_t src_len,
		   struct gp_data_hdr *hdr,
		   const uint8_t **payload_out);

size_t gp_encode_ctrl(uint8_t *dst, size_t dst_cap,
		      const struct gp_ctrl_msg *msg);
int gp_decode_ctrl(const uint8_t *src, size_t src_len,
		   struct gp_ctrl_msg *msg);

size_t gp_encode_mem(uint8_t *dst, size_t dst_cap,
		     const struct gp_mem_msg *msg);
int gp_decode_mem(const uint8_t *src, size_t src_len,
		  struct gp_mem_msg *msg);

#endif /* GP_PROTO_H */
