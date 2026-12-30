/* SPDX-License-Identifier: MIT */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"

#define GP_VERSION "1.0.0"

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s -c <config_file> [-l <level>] [-t] [-v] [-h]"
#ifdef _WIN32
		" [--service]"
#endif
		"\n\n"
		"Options:\n"
		"  -c <path>   Path to configuration file (required)\n"
		"  -l <level>  Log level: off|error|warn|info|debug|trace\n"
		"              (overrides GP_LOG_LEVEL env and config log_level)\n"
		"  -t          Validate configuration and exit\n"
		"  -v          Print version and exit\n"
		"  -h          Print this help and exit\n"
#ifdef _WIN32
		"  --service   Run under Windows Service Control Manager\n"
#else
		"\n"
		"Signals:\n"
		"  SIGINT/SIGTERM  Graceful shutdown with counter summary\n"
		"  SIGHUP          Live reload configuration file\n"
		"  SIGUSR1         Log current packet/drop counters\n"
		"  SIGUSR2         Cycle runtime log level (info->debug->trace->warn->error)\n"
#endif
		, prog);
}

#ifdef _WIN32
static struct gp_config svc_cfg;
static SERVICE_STATUS svc_status;
static SERVICE_STATUS_HANDLE svc_handle;

static void svc_set_state(DWORD state, DWORD exit_code)
{
	svc_status.dwCurrentState = state;
	svc_status.dwWin32ExitCode = exit_code;
	svc_status.dwControlsAccepted = (state == SERVICE_RUNNING) ?
		(SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN |
		 SERVICE_ACCEPT_PARAMCHANGE) : 0;
	SetServiceStatus(svc_handle, &svc_status);
}

static void WINAPI svc_ctrl_handler(DWORD ctrl)
{
	switch (ctrl) {
	case SERVICE_CONTROL_STOP:
	case SERVICE_CONTROL_SHUTDOWN:
		svc_set_state(SERVICE_STOP_PENDING, NO_ERROR);
		gp_win_request_stop();
		break;
	case SERVICE_CONTROL_PARAMCHANGE:
		gp_win_request_reload();
		break;
	default:
		break;
	}
}

static void WINAPI svc_main(DWORD argc, LPSTR *argv)
{
	int ret;

	(void)argc;
	(void)argv;

	svc_handle = RegisterServiceCtrlHandlerA("GroupPlane",
						 svc_ctrl_handler);
	if (!svc_handle)
		return;

	memset(&svc_status, 0, sizeof(svc_status));
	svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
	svc_set_state(SERVICE_START_PENDING, NO_ERROR);
	svc_set_state(SERVICE_RUNNING, NO_ERROR);

	if (svc_cfg.role == GP_ROLE_TUN)
		ret = gp_run_tun(&svc_cfg);
	else
		ret = gp_run_gateway(&svc_cfg);
	svc_set_state(SERVICE_STOPPED, (ret == 0) ? NO_ERROR : ERROR_GEN_FAILURE);
}
#endif

int main(int argc, char **argv)
{
	struct gp_config cfg;
	const char *cfg_path = NULL;
	const char *env_level = NULL;
	enum gp_log_level cli_level = GP_LOG_INFO;
	bool has_cli_level = false;
	bool check_only = false;
#ifdef _WIN32
	bool run_service = false;
#endif
	int i;
	int ret;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0) {
			if (i + 1 >= argc) {
				usage(argv[0]);
				return EXIT_FAILURE;
			}
			cfg_path = argv[++i];
		} else if (strcmp(argv[i], "-l") == 0) {
			if (i + 1 >= argc) {
				usage(argv[0]);
				return EXIT_FAILURE;
			}
			if (gp_log_parse_level(argv[++i], &cli_level) < 0) {
				fprintf(stderr,
					"error: invalid log level '%s' "
					"(expected off|error|warn|info|debug|trace)\n",
					argv[i]);
				return EXIT_FAILURE;
			}
			has_cli_level = true;
		} else if (strcmp(argv[i], "-t") == 0) {
			check_only = true;
		} else if (strcmp(argv[i], "-v") == 0) {
			printf("group-plane %s\n", GP_VERSION);
			return EXIT_SUCCESS;
		} else if (strcmp(argv[i], "-h") == 0 ||
			   strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
#ifdef _WIN32
		} else if (strcmp(argv[i], "--service") == 0) {
			run_service = true;
#endif
		} else {
			fprintf(stderr, "error: unknown argument '%s'\n",
				argv[i]);
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (!cfg_path) {
		fprintf(stderr, "error: -c <config_file> is required\n");
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	if (gp_net_init() < 0)
		return EXIT_FAILURE;

	ret = gp_config_load(cfg_path, &cfg);
	if (ret < 0) {
		gp_net_cleanup();
		return EXIT_FAILURE;
	}

	/*
	 * Precedence: -l CLI flag > GP_LOG_LEVEL env > config file log_level.
	 */
	gp_log_set_level(cfg.log_level);
	env_level = getenv("GP_LOG_LEVEL");
	if (env_level && env_level[0] != '\0') {
		enum gp_log_level parsed;

		if (gp_log_parse_level(env_level, &parsed) < 0) {
			gp_err("invalid GP_LOG_LEVEL='%s'", env_level);
			gp_net_cleanup();
			return EXIT_FAILURE;
		}
		gp_log_set_level(parsed);
	}
	if (has_cli_level)
		gp_log_set_level(cli_level);

	if (check_only) {
		gp_info("config valid: role=%s cluster=%u groups=%zu "
			"log_level=%s",
			gp_role_name(cfg.role), cfg.cluster_id,
			cfg.group_count,
			gp_log_level_name(gp_log_get_level()));
		gp_net_cleanup();
		return EXIT_SUCCESS;
	}

#ifdef _WIN32
	if (run_service) {
		static char svc_name[] = "GroupPlane";
		SERVICE_TABLE_ENTRYA table[2];

		svc_cfg = cfg;
		table[0].lpServiceName = svc_name;
		table[0].lpServiceProc = svc_main;
		table[1].lpServiceName = NULL;
		table[1].lpServiceProc = NULL;

		ret = StartServiceCtrlDispatcherA(table) ? 0 : -1;
		gp_net_cleanup();
		return (ret == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
	}
#endif

	if (cfg.role == GP_ROLE_REFLECTOR)
		ret = gp_run_reflector(&cfg);
	else if (cfg.role == GP_ROLE_TUN)
		ret = gp_run_tun(&cfg);
	else if (cfg.role == GP_ROLE_BRIDGE)
#ifdef _WIN32
	{
		gp_err("role=bridge is Linux-only");
		ret = -1;
	}
#else
		ret = gp_run_bridge(&cfg);
#endif
	else
		ret = gp_run_gateway(&cfg);

	gp_net_cleanup();
	return (ret == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
