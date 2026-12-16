/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"

#define GP_VERSION "1.0.0"

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s -c <config_file> [-t] [-v] [-h]\n"
		"\n"
		"Options:\n"
		"  -c <path>   Path to configuration file (required)\n"
		"  -t          Validate configuration and exit\n"
		"  -v          Print version and exit\n"
		"  -h          Print this help and exit\n"
		"\n"
		"Signals:\n"
		"  SIGINT/SIGTERM  Graceful shutdown with counter summary\n"
		"  SIGUSR1         Log current packet/drop counters\n",
		prog);
}

int main(int argc, char **argv)
{
	struct gp_config cfg;
	const char *cfg_path = NULL;
	bool check_only = false;
	int opt;
	int ret;

	while ((opt = getopt(argc, argv, "c:tvh")) != -1) {
		switch (opt) {
		case 'c':
			cfg_path = optarg;
			break;
		case 't':
			check_only = true;
			break;
		case 'v':
			printf("group-plane %s\n", GP_VERSION);
			return EXIT_SUCCESS;
		case 'h':
			usage(argv[0]);
			return EXIT_SUCCESS;
		default:
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (!cfg_path) {
		fprintf(stderr, "error: -c <config_file> is required\n");
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	ret = gp_config_load(cfg_path, &cfg);
	if (ret < 0)
		return EXIT_FAILURE;

	gp_log_set_level(cfg.log_level);

	if (check_only) {
		gp_info("config valid: role=%s cluster=%u groups=%zu",
			gp_role_name(cfg.role), cfg.cluster_id,
			cfg.group_count);
		return EXIT_SUCCESS;
	}

	if (cfg.role == GP_ROLE_REFLECTOR)
		ret = gp_run_reflector(&cfg);
	else
		ret = gp_run_gateway(&cfg);

	return (ret == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
