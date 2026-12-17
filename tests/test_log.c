/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gp_log.h"

static void test_parse_levels(void)
{
	enum gp_log_level lvl;

	assert(gp_log_parse_level("off", &lvl) == 0 && lvl == GP_LOG_OFF);
	assert(gp_log_parse_level("NONE", &lvl) == 0 && lvl == GP_LOG_OFF);
	assert(gp_log_parse_level("error", &lvl) == 0 && lvl == GP_LOG_ERROR);
	assert(gp_log_parse_level("ERR", &lvl) == 0 && lvl == GP_LOG_ERROR);
	assert(gp_log_parse_level("warn", &lvl) == 0 && lvl == GP_LOG_WARN);
	assert(gp_log_parse_level("Warning", &lvl) == 0 && lvl == GP_LOG_WARN);
	assert(gp_log_parse_level("info", &lvl) == 0 && lvl == GP_LOG_INFO);
	assert(gp_log_parse_level("INF", &lvl) == 0 && lvl == GP_LOG_INFO);
	assert(gp_log_parse_level("debug", &lvl) == 0 && lvl == GP_LOG_DEBUG);
	assert(gp_log_parse_level("DBG", &lvl) == 0 && lvl == GP_LOG_DEBUG);
	assert(gp_log_parse_level("trace", &lvl) == 0 && lvl == GP_LOG_TRACE);
	assert(gp_log_parse_level("TRC", &lvl) == 0 && lvl == GP_LOG_TRACE);

	assert(gp_log_parse_level("", &lvl) < 0);
	assert(gp_log_parse_level("verbose", &lvl) < 0);
	assert(gp_log_parse_level(NULL, &lvl) < 0);
}

static void test_filtering_and_cycle(void)
{
	int side_effect = 0;

	gp_log_set_level(GP_LOG_OFF);
	assert(!gp_log_enabled(GP_LOG_ERROR));
	assert(!gp_log_enabled(GP_LOG_INFO));
	assert(strcmp(gp_log_level_name(GP_LOG_OFF), "off") == 0);

	/* Macro must short-circuit without evaluating arguments when disabled */
	gp_trace("should not run: %d", ++side_effect);
	assert(side_effect == 0);

	gp_log_set_level(GP_LOG_WARN);
	assert(gp_log_enabled(GP_LOG_ERROR));
	assert(gp_log_enabled(GP_LOG_WARN));
	assert(!gp_log_enabled(GP_LOG_INFO));
	assert(!gp_log_enabled(GP_LOG_DEBUG));
	assert(!gp_log_enabled(GP_LOG_TRACE));

	gp_log_set_level(GP_LOG_INFO);
	assert(gp_log_cycle_level() == GP_LOG_DEBUG);
	assert(gp_log_cycle_level() == GP_LOG_TRACE);
	assert(gp_log_cycle_level() == GP_LOG_WARN);
	assert(gp_log_cycle_level() == GP_LOG_ERROR);
	assert(gp_log_cycle_level() == GP_LOG_INFO);
	assert(gp_log_get_level() == GP_LOG_INFO);
}

int main(void)
{
	test_parse_levels();
	test_filtering_and_cycle();
	printf("test_log: PASS\n");
	return 0;
}
