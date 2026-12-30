/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"

static void write_tmp(const char *path, const char *content)
{
	FILE *fp = fopen(path, "w");

	assert(fp != NULL);
	assert(fputs(content, fp) >= 0);
	fclose(fp);
}

static void test_valid_configs(void)
{
	struct gp_config cfg;
	const char *p = "/tmp/gp_test_valid.conf";

	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = 1001\n"
		  "bind_addr = 127.0.0.1\n"
		  "data_port = 17000\n"
		  "ctrl_port = 17001\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_REFLECTOR);
	assert(cfg.cluster_id == 1001);
	assert(cfg.max_payload == GP_DEFAULT_MAX_PAYLOAD);

	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = any\n"
		  "data_port = 17000\n"
		  "ctrl_port = 17001\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.any_cluster);

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "mcast_addr = 198.18.0.1\n"
		  "reflector_active = reflector.internal.local:7000:7001\n"
		  "advertise_active_only = true\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "group = feed-b 5000 239.1.1.11\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_CLOUD);
	assert(cfg.auto_gateway_id);
	assert(cfg.advertise_active_only);
	assert(cfg.group_count == 2);

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "reflector_active = localhost:7000:7001\n"
		  "auto_discover = true\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.auto_discover);
	assert(cfg.group_count == 0);

	write_tmp(p,
		  "role = tun\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "gateway_id_file = /tmp/gp_test_gwid\n"
		  "reflector_active = 127.0.0.1:7000:7001\n"
		  "tun_iface = gp0\n"
		  "tun_addr = 198.18.0.10\n"
		  "igmp_query_ms = 5000\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_TUN);
	assert(strcmp(cfg.tun_iface, "gp0") == 0);
	assert(cfg.group_count == 0);

	write_tmp(p,
		  "role = lan\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "reflector_active = 127.0.0.1:7000:7001\n"
		  "lan_iface = eth1\n"
		  "group = feed-a 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_LAN);
	assert(strcmp(cfg.lan_iface, "eth1") == 0);

	write_tmp(p,
		  "role = bridge\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "reflector_active = 127.0.0.1:7000:7001\n"
		  "mcast_iface = eth0\n"
		  "membership_port = 7003\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_BRIDGE);
	assert(cfg.membership_port == 7003);

	unlink("/tmp/gp_test_gwid");
	{
		uint32_t id1 = gp_auto_gateway_id("/tmp/gp_test_gwid");
		uint32_t id2 = gp_auto_gateway_id("/tmp/gp_test_gwid");

		assert(id1 != 0);
		assert(id1 == id2);
	}
	unlink("/tmp/gp_test_gwid");
	unlink(p);
}

static void test_invalid_configs(void)
{
	struct gp_config cfg;
	const char *p = "/tmp/gp_test_invalid.conf";

	write_tmp(p, "role = reflector\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = any\n"
		  "gateway_id = auto\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "lan_iface = eth0\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 10.0.0.5\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = tun\n"
		  "cluster_id = 1\n"
		  "gateway_id = auto\n"
		  "reflector_active = 10.0.0.1\n"
		  "tun_iface = lo\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = lan\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = 1\n"
		  "max_payload = 65500\n");
	assert(gp_config_load(p, &cfg) < 0);

	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = 16777216\n");
	assert(gp_config_load(p, &cfg) < 0);

	unlink(p);
}

int main(void)
{
	gp_log_set_level(GP_LOG_ERROR);
	test_valid_configs();
	test_invalid_configs();
	printf("test_config: PASS\n");
	return 0;
}
