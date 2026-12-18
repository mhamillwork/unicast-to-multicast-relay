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
	assert(!cfg.any_cluster);
	assert(cfg.cluster_id == 1001);
	assert(cfg.data_port == 17000);
	assert(cfg.ctrl_port == 17001);
	assert(cfg.max_payload == GP_DEFAULT_MAX_PAYLOAD);

	/* Multi-cluster reflector (cluster_id = any) */
	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = any\n"
		  "data_port = 17000\n"
		  "ctrl_port = 17001\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.any_cluster);
	assert(cfg.cluster_id == 0);

	/* Node mode */
	write_tmp(p,
		  "role = node\n"
		  "cluster_id = 1001\n"
		  "gateway_id = 10\n"
		  "reflector_active = 127.0.0.1:17000:17001\n"
		  "reflector_standby = 127.0.0.1:17100:17101\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "static_member = 5000 127.0.0.1:15000\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_NODE);
	assert(cfg.reflectors[0].configured);
	assert(cfg.reflectors[1].configured);
	assert(cfg.reflectors[1].data_port == 17100);
	assert(cfg.group_count == 1);
	assert(cfg.static_member_count == 1);

	/*
	 * Cloud mode with:
	 * - gateway_id = auto
	 * - DNS reflector hostname
	 * - same port 5000 on TWO distinct multicast IPs (now allowed!)
	 * - advertise_active_only = true
	 */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "mcast_addr = 198.18.0.1\n"
		  "reflector_active = reflector.internal.local:7000:7001\n"
		  "reflector_standby = reflector-b.internal.local\n"
		  "advertise_active_only = true\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "group = feed-b 5000 239.1.1.11\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_CLOUD);
	assert(cfg.auto_gateway_id);
	assert(cfg.has_mcast_addr);
	assert(cfg.advertise_active_only);
	assert(strcmp(cfg.reflectors[0].host, "reflector.internal.local") == 0);
	assert(!cfg.reflectors[0].has_ip);
	assert(cfg.reflectors[1].data_port == GP_DEFAULT_DATA_PORT);
	assert(cfg.group_count == 2);

	/* Cloud mode with auto_discover = true and ZERO static group lines */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1001\n"
		  "gateway_id = auto\n"
		  "reflector_active = localhost:7000:7001\n"
		  "auto_discover = true\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.auto_discover);
	assert(cfg.group_count == 0);

	/* Layer-3 TUN mode with zero static groups and custom tun options */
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
	assert(cfg.has_tun_addr);
	assert(strcmp(cfg.tun_iface, "gp0") == 0);
	assert(cfg.igmp_query_ms == 5000U);
	assert(cfg.group_count == 0);

	/* Verify CSPRNG gateway_id persistence */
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

	/* Missing cluster_id */
	write_tmp(p, "role = reflector\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Gateway rejects cluster_id = any */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = any\n"
		  "gateway_id = auto\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Cloud mode rejects lan_iface */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "lan_iface = eth0\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Cloud mode rejects non-multicast group address */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed 5000 10.0.0.5\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Duplicate (ip, port) tuple in cloud mode */
	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "group = feed-b 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Duplicate port in node mode */
	write_tmp(p,
		  "role = node\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "group = feed-b 5000 239.1.1.11\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* TUN mode rejects lo as tun_iface */
	write_tmp(p,
		  "role = tun\n"
		  "cluster_id = 1\n"
		  "gateway_id = auto\n"
		  "reflector_active = 10.0.0.1\n"
		  "tun_iface = lo\n");
	assert(gp_config_load(p, &cfg) < 0);

	/* Oversize max_payload */
	write_tmp(p,
		  "role = reflector\n"
		  "cluster_id = 1\n"
		  "max_payload = 65500\n");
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
