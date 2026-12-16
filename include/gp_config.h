/* SPDX-License-Identifier: MIT */
#ifndef GP_CONFIG_H
#define GP_CONFIG_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef IFNAMSIZ
#define IFNAMSIZ 16
#endif
#else
#include <net/if.h>
#include <netinet/in.h>
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gp_log.h"
#include "gp_proto.h"

#define GP_NAME_MAX	64

enum gp_role {
	GP_ROLE_NONE = 0,
	GP_ROLE_REFLECTOR,
	GP_ROLE_NODE,
	GP_ROLE_CLOUD,
	GP_ROLE_LAN,
};

struct gp_reflector_ep {
	bool		configured;
	struct in_addr	ip;
	uint16_t	data_port;
	uint16_t	ctrl_port;
};

struct gp_group_cfg {
	char		name[GP_NAME_MAX];
	uint16_t	port;
	struct in_addr	lan_group;
};

struct gp_static_member_cfg {
	uint16_t	group_port;
	struct in_addr	ip;
	uint16_t	port;
};

struct gp_config {
	enum gp_role		role;
	uint32_t		cluster_id;
	uint32_t		gateway_id;

	struct in_addr		bind_addr;
	uint16_t		data_port;
	uint16_t		ctrl_port;
	uint16_t		member_ctrl_port;

	struct gp_reflector_ep	reflectors[2];	/* 0 = active, 1 = standby */

	char			lan_iface[IFNAMSIZ];
	bool			has_mcast_addr;
	struct in_addr		mcast_addr;	/* Windows KM-TEST / LAN IP */
	uint8_t			lan_ttl;

	uint16_t		max_payload;
	uint32_t		hb_interval_ms;
	uint32_t		hb_miss_limit;
	enum gp_log_level	log_level;

	struct gp_group_cfg	groups[GP_MAX_GROUPS];
	size_t			group_count;

	struct gp_static_member_cfg static_members[GP_MAX_LOCAL_MEMBERS];
	size_t			static_member_count;
};

void gp_config_init(struct gp_config *cfg);
int gp_config_load(const char *path, struct gp_config *cfg);
int gp_config_validate(const struct gp_config *cfg);
const char *gp_role_name(enum gp_role role);

#endif /* GP_CONFIG_H */
