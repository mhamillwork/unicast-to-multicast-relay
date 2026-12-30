/* SPDX-License-Identifier: MIT */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <strings.h>
#endif
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"

static bool str_eq_ci(const char *a, const char *b)
{
	while (*a && *b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return false;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static char *trim(char *s)
{
	char *end;

	while (*s && isspace((unsigned char)*s))
		s++;
	if (*s == '\0')
		return s;

	end = s + strlen(s) - 1;
	while (end > s && isspace((unsigned char)*end)) {
		*end = '\0';
		end--;
	}
	return s;
}

static int parse_u32(const char *s, uint32_t *out)
{
	char *end = NULL;
	unsigned long long val;

	if (!s || *s == '\0' || *s == '-')
		return -1;

	errno = 0;
	val = strtoull(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || val > 0xffffffffULL)
		return -1;

	*out = (uint32_t)val;
	return 0;
}

static int parse_bool(const char *s, bool *out)
{
	if (str_eq_ci(s, "true") || str_eq_ci(s, "yes") ||
	    str_eq_ci(s, "on") || strcmp(s, "1") == 0) {
		*out = true;
		return 0;
	}
	if (str_eq_ci(s, "false") || str_eq_ci(s, "no") ||
	    str_eq_ci(s, "off") || strcmp(s, "0") == 0) {
		*out = false;
		return 0;
	}
	return -1;
}

static int parse_port(const char *s, bool allow_zero, uint16_t *out)
{
	uint32_t v;

	if (parse_u32(s, &v) < 0 || v > 65535U)
		return -1;
	if (!allow_zero && v == 0)
		return -1;

	*out = (uint16_t)v;
	return 0;
}

static bool valid_hostname(const char *s)
{
	size_t len;
	size_t i;

	if (!s || *s == '\0')
		return false;
	len = strlen(s);
	if (len >= GP_HOST_MAX)
		return false;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!(isalnum(c) || c == '.' || c == '-' || c == '_'))
			return false;
	}
	return true;
}

static int parse_reflector_ep(const char *val, struct gp_reflector_ep *ep)
{
	char buf[GP_HOST_MAX + 32];
	char *c1;
	char *c2;

	if (strlen(val) >= sizeof(buf))
		return -1;
	strcpy(buf, val);

	memset(ep, 0, sizeof(*ep));
	ep->data_port = GP_DEFAULT_DATA_PORT;
	ep->ctrl_port = GP_DEFAULT_CTRL_PORT;

	c1 = strchr(buf, ':');
	if (c1) {
		*c1++ = '\0';
		c2 = strchr(c1, ':');
		if (!c2)
			return -1;
		*c2++ = '\0';
		if (parse_port(c1, false, &ep->data_port) < 0)
			return -1;
		if (parse_port(c2, false, &ep->ctrl_port) < 0)
			return -1;
	}

	if (!valid_hostname(buf))
		return -1;

	strcpy(ep->host, buf);
	if (inet_pton(AF_INET, buf, &ep->ip) == 1)
		ep->has_ip = true;

	ep->configured = true;
	return 0;
}

static int parse_group(const char *val, struct gp_group_cfg *g)
{
	char name[GP_NAME_MAX];
	char port_str[16];
	char mcast_str[64];
	int n;

	n = sscanf(val, "%63s %15s %63s", name, port_str, mcast_str);
	if (n < 2)
		return -1;

	memset(g, 0, sizeof(*g));
	snprintf(g->name, sizeof(g->name), "%s", name);
	if (parse_port(port_str, (n == 3), &g->port) < 0)
		return -1;

	if (n == 3) {
		if (inet_pton(AF_INET, mcast_str, &g->lan_group) != 1)
			return -1;
		if (!gp_is_multicast_ipv4(g->lan_group))
			return -1;
	}

	return 0;
}

static int parse_static_member(const char *val,
			       struct gp_static_member_cfg *m)
{
	char gport_str[16];
	char addr_str[64];
	char *colon;

	if (sscanf(val, "%15s %63s", gport_str, addr_str) != 2)
		return -1;
	if (parse_port(gport_str, false, &m->group_port) < 0)
		return -1;

	colon = strchr(addr_str, ':');
	if (!colon)
		return -1;
	*colon++ = '\0';

	if (inet_pton(AF_INET, addr_str, &m->ip) != 1)
		return -1;
	if (parse_port(colon, false, &m->port) < 0)
		return -1;

	return 0;
}

void gp_config_init(struct gp_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->role = GP_ROLE_NONE;
	cfg->bind_addr.s_addr = htonl(INADDR_ANY);
	cfg->data_port = GP_DEFAULT_DATA_PORT;
	cfg->ctrl_port = GP_DEFAULT_CTRL_PORT;
	cfg->member_ctrl_port = GP_DEFAULT_MEM_PORT;
	cfg->membership_port = GP_DEFAULT_PUB_PORT;
	cfg->health_port = GP_DEFAULT_HEALTH_PORT;
	cfg->lan_ttl = 1;
	strcpy(cfg->mcast_iface, "eth0");
	strcpy(cfg->tun_iface, "gp0");
	cfg->igmp_query_ms = GP_DEFAULT_IGMP_QUERY_MS;
	cfg->max_payload = GP_DEFAULT_MAX_PAYLOAD;
	cfg->hb_interval_ms = GP_DEFAULT_HB_MS;
	cfg->hb_miss_limit = GP_DEFAULT_HB_MISS;
	cfg->log_level = GP_LOG_INFO;
}

const char *gp_role_name(enum gp_role role)
{
	switch (role) {
	case GP_ROLE_REFLECTOR:
		return "reflector";
	case GP_ROLE_NODE:
		return "node";
	case GP_ROLE_CLOUD:
		return "cloud";
	case GP_ROLE_LAN:
		return "lan";
	case GP_ROLE_TUN:
		return "tun";
	case GP_ROLE_BRIDGE:
		return "bridge";
	default:
		return "none";
	}
}

static int parse_role(const char *val, enum gp_role *out)
{
	if (strcmp(val, "reflector") == 0) {
		*out = GP_ROLE_REFLECTOR;
		return 0;
	}
	if (strcmp(val, "node") == 0) {
		*out = GP_ROLE_NODE;
		return 0;
	}
	if (strcmp(val, "cloud") == 0) {
		*out = GP_ROLE_CLOUD;
		return 0;
	}
	if (strcmp(val, "lan") == 0) {
		*out = GP_ROLE_LAN;
		return 0;
	}
	if (strcmp(val, "tun") == 0) {
		*out = GP_ROLE_TUN;
		return 0;
	}
	if (strcmp(val, "bridge") == 0) {
		*out = GP_ROLE_BRIDGE;
		return 0;
	}
	return -1;
}

int gp_config_load(const char *path, struct gp_config *cfg)
{
	FILE *fp;
	char line[512];
	int lineno = 0;

	if (!path || !cfg)
		return -EINVAL;

	gp_config_init(cfg);
	snprintf(cfg->config_path, sizeof(cfg->config_path), "%s", path);

	fp = fopen(path, "r");
	if (!fp) {
		gp_err("cannot open config '%s': %s", path, strerror(errno));
		return -errno;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		char *s;
		char *eq;
		char *key;
		char *val;
		char *hash;

		lineno++;
		hash = strchr(line, '#');
		if (hash)
			*hash = '\0';

		s = trim(line);
		if (*s == '\0')
			continue;

		eq = strchr(s, '=');
		if (!eq) {
			gp_err("%s:%d: expected 'key = value'", path, lineno);
			goto err_parse;
		}

		*eq = '\0';
		key = trim(s);
		val = trim(eq + 1);

		if (strcmp(key, "role") == 0) {
			if (parse_role(val, &cfg->role) < 0)
				goto err_val;
		} else if (strcmp(key, "cluster_id") == 0) {
			if (str_eq_ci(val, "any") || strcmp(val, "*") == 0) {
				cfg->any_cluster = true;
				cfg->cluster_id = 0;
			} else {
				cfg->any_cluster = false;
				if (parse_u32(val, &cfg->cluster_id) < 0)
					goto err_val;
			}
		} else if (strcmp(key, "gateway_id") == 0) {
			if (str_eq_ci(val, "auto")) {
				cfg->auto_gateway_id = true;
				cfg->gateway_id = 0;
			} else {
				cfg->auto_gateway_id = false;
				if (parse_u32(val, &cfg->gateway_id) < 0)
					goto err_val;
			}
		} else if (strcmp(key, "gateway_id_file") == 0) {
			if (val[0] == '\0' ||
			    strlen(val) >= sizeof(cfg->gateway_id_file))
				goto err_val;
			strcpy(cfg->gateway_id_file, val);
		} else if (strcmp(key, "bind_addr") == 0) {
			if (inet_pton(AF_INET, val, &cfg->bind_addr) != 1)
				goto err_val;
		} else if (strcmp(key, "data_port") == 0) {
			if (parse_port(val, true, &cfg->data_port) < 0)
				goto err_val;
		} else if (strcmp(key, "ctrl_port") == 0) {
			if (parse_port(val, true, &cfg->ctrl_port) < 0)
				goto err_val;
		} else if (strcmp(key, "member_ctrl_port") == 0) {
			if (parse_port(val, false, &cfg->member_ctrl_port) < 0)
				goto err_val;
		} else if (strcmp(key, "reflector_active") == 0) {
			if (parse_reflector_ep(val, &cfg->reflectors[0]) < 0)
				goto err_val;
		} else if (strcmp(key, "reflector_standby") == 0) {
			if (parse_reflector_ep(val, &cfg->reflectors[1]) < 0)
				goto err_val;
		} else if (strcmp(key, "lan_iface") == 0) {
			if (strlen(val) >= sizeof(cfg->lan_iface))
				goto err_val;
			strcpy(cfg->lan_iface, val);
		} else if (strcmp(key, "mcast_iface") == 0) {
			if (val[0] == '\0' ||
			    strlen(val) >= sizeof(cfg->mcast_iface))
				goto err_val;
			strcpy(cfg->mcast_iface, val);
		} else if (strcmp(key, "membership_port") == 0) {
			if (parse_port(val, false, &cfg->membership_port) < 0)
				goto err_val;
		} else if (strcmp(key, "health_port") == 0) {
			if (parse_port(val, false, &cfg->health_port) < 0)
				goto err_val;
		} else if (strcmp(key, "bridge_standby") == 0) {
			if (parse_bool(val, &cfg->bridge_standby) < 0)
				goto err_val;
		} else if (strcmp(key, "bridge_peer") == 0) {
			if (!valid_hostname(val))
				goto err_val;
			strcpy(cfg->bridge_peer, val);
		} else if (strcmp(key, "mcast_addr") == 0) {
			if (inet_pton(AF_INET, val, &cfg->mcast_addr) != 1)
				goto err_val;
			if (gp_is_multicast_ipv4(cfg->mcast_addr))
				goto err_val;
			cfg->has_mcast_addr = true;
		} else if (strcmp(key, "lan_ttl") == 0) {
			uint32_t ttl;

			if (parse_u32(val, &ttl) < 0 || ttl == 0 || ttl > 255U)
				goto err_val;
			cfg->lan_ttl = (uint8_t)ttl;
		} else if (strcmp(key, "tun_iface") == 0) {
			if (val[0] == '\0' ||
			    strlen(val) >= sizeof(cfg->tun_iface))
				goto err_val;
			strcpy(cfg->tun_iface, val);
		} else if (strcmp(key, "tun_addr") == 0) {
			if (str_eq_ci(val, "auto")) {
				cfg->has_tun_addr = false;
				cfg->tun_addr.s_addr = 0;
			} else {
				if (inet_pton(AF_INET, val, &cfg->tun_addr) != 1)
					goto err_val;
				if (gp_is_multicast_ipv4(cfg->tun_addr) ||
				    cfg->tun_addr.s_addr == 0)
					goto err_val;
				cfg->has_tun_addr = true;
			}
		} else if (strcmp(key, "igmp_query_ms") == 0) {
			if (parse_u32(val, &cfg->igmp_query_ms) < 0 ||
			    cfg->igmp_query_ms < 1000U ||
			    cfg->igmp_query_ms > 300000U)
				goto err_val;
		} else if (strcmp(key, "max_payload") == 0) {
			uint32_t mp;

			if (parse_u32(val, &mp) < 0 ||
			    mp < GP_IPV4_UDP_HDR_LEN ||
			    mp > GP_HARD_MAX_PAYLOAD)
				goto err_val;
			cfg->max_payload = (uint16_t)mp;
		} else if (strcmp(key, "hb_interval_ms") == 0) {
			if (parse_u32(val, &cfg->hb_interval_ms) < 0 ||
			    cfg->hb_interval_ms < 50U ||
			    cfg->hb_interval_ms > 60000U)
				goto err_val;
		} else if (strcmp(key, "hb_miss_limit") == 0) {
			if (parse_u32(val, &cfg->hb_miss_limit) < 0 ||
			    cfg->hb_miss_limit == 0 ||
			    cfg->hb_miss_limit > 100U)
				goto err_val;
		} else if (strcmp(key, "log_level") == 0) {
			if (gp_log_parse_level(val, &cfg->log_level) < 0)
				goto err_val;
		} else if (strcmp(key, "auto_discover") == 0) {
			if (parse_bool(val, &cfg->auto_discover) < 0)
				goto err_val;
		} else if (strcmp(key, "advertise_active_only") == 0) {
			if (parse_bool(val, &cfg->advertise_active_only) < 0)
				goto err_val;
		} else if (strcmp(key, "group") == 0) {
			if (cfg->group_count >= GP_MAX_GROUPS) {
				gp_err("%s:%d: too many groups (max %u)",
				       path, lineno, GP_MAX_GROUPS);
				goto err_parse;
			}
			if (parse_group(val, &cfg->groups[cfg->group_count]) < 0)
				goto err_val;
			cfg->group_count++;
		} else if (strcmp(key, "static_member") == 0) {
			if (cfg->static_member_count >= GP_MAX_LOCAL_MEMBERS) {
				gp_err("%s:%d: too many static_members (max %u)",
				       path, lineno, GP_MAX_LOCAL_MEMBERS);
				goto err_parse;
			}
			if (parse_static_member(val,
						&cfg->static_members[cfg->static_member_count]) < 0)
				goto err_val;
			cfg->static_member_count++;
		} else {
			gp_err("%s:%d: unknown key '%s'", path, lineno, key);
			goto err_parse;
		}
		continue;

err_val:
		gp_err("%s:%d: invalid value '%s' for '%s'",
		       path, lineno, val, key);
		goto err_parse;
	}

	fclose(fp);
	return gp_config_validate(cfg);

err_parse:
	fclose(fp);
	return -EINVAL;
}

int gp_config_validate(const struct gp_config *cfg)
{
	size_t i;
	size_t j;

	if (!cfg)
		return -EINVAL;

	if (cfg->role == GP_ROLE_NONE) {
		gp_err("config: 'role' is required (reflector|node|cloud|lan|tun|bridge)");
		return -EINVAL;
	}

	if (cfg->role == GP_ROLE_REFLECTOR) {
		if (!cfg->any_cluster && cfg->cluster_id == 0) {
			gp_err("config: 'cluster_id' must be nonzero or 'any'");
			return -EINVAL;
		}
		if (!cfg->any_cluster && cfg->cluster_id > GP_VNI_MAX) {
			gp_err("config: 'cluster_id' must fit in a 24-bit VXLAN VNI");
			return -EINVAL;
		}
		if (cfg->data_port == 0 || cfg->ctrl_port == 0) {
			gp_err("config: reflector requires nonzero data_port and ctrl_port");
			return -EINVAL;
		}
		if (cfg->data_port == cfg->ctrl_port) {
			gp_err("config: data_port and ctrl_port must differ");
			return -EINVAL;
		}
		return 0;
	}

	/* Gateway roles: node, cloud, lan, tun */
	if (cfg->any_cluster || cfg->cluster_id == 0) {
		gp_err("config: 'cluster_id' must be nonzero for %s role",
		       gp_role_name(cfg->role));
		return -EINVAL;
	}
	if (cfg->cluster_id > GP_VNI_MAX) {
		gp_err("config: 'cluster_id' must fit in a 24-bit VXLAN VNI");
		return -EINVAL;
	}
	if (!cfg->auto_gateway_id && cfg->gateway_id == 0) {
		gp_err("config: 'gateway_id' must be nonzero or 'auto' for %s role",
		       gp_role_name(cfg->role));
		return -EINVAL;
	}
	if (!cfg->reflectors[0].configured) {
		gp_err("config: 'reflector_active' is required");
		return -EINVAL;
	}
	if (cfg->role == GP_ROLE_TUN) {
		if (cfg->tun_iface[0] == '\0' ||
		    strcmp(cfg->tun_iface, "lo") == 0) {
			gp_err("config: 'tun_iface' must be a non-loopback name (e.g. gp0)");
			return -EINVAL;
		}
	} else if (cfg->role == GP_ROLE_BRIDGE) {
		if (cfg->mcast_iface[0] == '\0') {
			gp_err("config: 'mcast_iface' is required for bridge role");
			return -EINVAL;
		}
		if (cfg->bridge_standby && cfg->bridge_peer[0] == '\0') {
			gp_err("config: standby bridge requires 'bridge_peer'");
			return -EINVAL;
		}
	} else {
		if (cfg->role == GP_ROLE_NODE && cfg->auto_discover) {
			gp_err("config: 'auto_discover' is only supported in cloud or lan mode");
			return -EINVAL;
		}
#ifdef _WIN32
		if ((cfg->role == GP_ROLE_CLOUD || cfg->role == GP_ROLE_LAN) &&
		    cfg->auto_discover && cfg->group_count == 0) {
			gp_err("config: auto_discover is not supported in Windows L4 %s mode; "
			       "configure static 'group =' entries or use 'role = tun'",
			       gp_role_name(cfg->role));
			return -EINVAL;
		}
		if ((cfg->role == GP_ROLE_CLOUD || cfg->role == GP_ROLE_LAN) &&
		    (cfg->auto_discover || cfg->advertise_active_only)) {
			gp_warn("config: auto_discover/advertise_active_only are no-ops "
				"in Windows L4 mode (use 'role = tun' for IGMP discovery)");
		}
#endif
		if (cfg->group_count == 0 && !cfg->auto_discover) {
			gp_err("config: at least one 'group' is required (or set auto_discover = true)");
			return -EINVAL;
		}
	}
	if (cfg->role == GP_ROLE_LAN &&
	    cfg->lan_iface[0] == '\0' && !cfg->has_mcast_addr) {
		gp_err("config: 'lan_iface' (Linux) or 'mcast_addr' (Windows) is required for lan role");
		return -EINVAL;
	}
	if (cfg->role == GP_ROLE_CLOUD && cfg->lan_iface[0] != '\0') {
		gp_err("config: 'lan_iface' must not be set in cloud mode (use lo on Linux or mcast_addr on Windows)");
		return -EINVAL;
	}

	for (i = 0; i < cfg->group_count; i++) {
		const struct gp_group_cfg *g = &cfg->groups[i];

		if (cfg->role != GP_ROLE_TUN && g->port == 0) {
			gp_err("config: group '%s' requires a nonzero port in %s mode",
			       g->name, gp_role_name(cfg->role));
			return -EINVAL;
		}
		if ((cfg->role == GP_ROLE_CLOUD || cfg->role == GP_ROLE_LAN ||
		     cfg->role == GP_ROLE_TUN) &&
		    !gp_is_multicast_ipv4(g->lan_group)) {
			gp_err("config: group '%s' requires a multicast IP in %s mode",
			       g->name, gp_role_name(cfg->role));
			return -EINVAL;
		}
		if (cfg->role == GP_ROLE_NODE &&
		    (g->port == cfg->data_port || g->port == cfg->ctrl_port ||
		     g->port == cfg->member_ctrl_port)) {
			gp_err("config: group '%s' port %u conflicts with gateway ports",
			       g->name, g->port);
			return -EINVAL;
		}
		for (j = i + 1; j < cfg->group_count; j++) {
			const struct gp_group_cfg *o = &cfg->groups[j];
			uint32_t g_ip = (cfg->role == GP_ROLE_NODE) ?
				0U : g->lan_group.s_addr;
			uint32_t o_ip = (cfg->role == GP_ROLE_NODE) ?
				0U : o->lan_group.s_addr;
			uint16_t g_port = (cfg->role == GP_ROLE_TUN) ?
				0U : g->port;
			uint16_t o_port = (cfg->role == GP_ROLE_TUN) ?
				0U : o->port;

			if (g_ip == o_ip && g_port == o_port) {
				char ip_str[INET_ADDRSTRLEN];

				inet_ntop(AF_INET, &g->lan_group,
					  ip_str, sizeof(ip_str));
				gp_err("config: duplicate group (%s:%u)",
				       ip_str, g_port);
				return -EINVAL;
			}
		}
	}

	return 0;
}
