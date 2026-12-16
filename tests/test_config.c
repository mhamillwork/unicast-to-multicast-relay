/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"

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
	assert(cfg.data_port == 17000);
	assert(cfg.ctrl_port == 17001);
	assert(cfg.max_payload == GP_DEFAULT_MAX_PAYLOAD);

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

	write_tmp(p,
		  "role = cloud\n"
		  "cluster_id = 1001\n"
		  "gateway_id = 251\n"
		  "mcast_addr = 198.18.0.1\n"
		  "reflector_active = 10.10.0.10:7000:7001\n"
		  "group = feed-a 5000 239.1.1.10\n");
	assert(gp_config_load(p, &cfg) == 0);
	assert(cfg.role == GP_ROLE_CLOUD);
	assert(cfg.has_mcast_addr);

	unlink(p);
}

static void test_invalid_configs(void)
{
	struct gp_config cfg;
	const char *p = "/tmp/gp_test_invalid.conf";

	/* Missing cluster_id */
	write_tmp(p, "role = reflector\n");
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

	/* Duplicate group port */
	write_tmp(p,
		  "role = node\n"
		  "cluster_id = 1\n"
		  "gateway_id = 1\n"
		  "reflector_active = 10.0.0.1\n"
		  "group = feed-a 5000 239.1.1.10\n"
		  "group = feed-b 5000 239.1.1.11\n");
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
