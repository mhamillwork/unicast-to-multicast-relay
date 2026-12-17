/* SPDX-License-Identifier: MIT */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "gp_log.h"

enum gp_log_level gp_log_current_level = GP_LOG_INFO;

static int str_eq_ci(const char *a, const char *b)
{
	while (*a && *b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return 0;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static const char *level_tag(enum gp_log_level level)
{
	switch (level) {
	case GP_LOG_ERROR:
		return "ERR";
	case GP_LOG_WARN:
		return "WRN";
	case GP_LOG_INFO:
		return "INF";
	case GP_LOG_DEBUG:
		return "DBG";
	case GP_LOG_TRACE:
		return "TRC";
	default:
		return "OFF";
	}
}

const char *gp_log_level_name(enum gp_log_level level)
{
	switch (level) {
	case GP_LOG_OFF:
		return "off";
	case GP_LOG_ERROR:
		return "error";
	case GP_LOG_WARN:
		return "warn";
	case GP_LOG_INFO:
		return "info";
	case GP_LOG_DEBUG:
		return "debug";
	case GP_LOG_TRACE:
		return "trace";
	default:
		return "unknown";
	}
}

void gp_log_set_level(enum gp_log_level level)
{
	if (level < GP_LOG_OFF)
		level = GP_LOG_OFF;
	if (level > GP_LOG_TRACE)
		level = GP_LOG_TRACE;
	gp_log_current_level = level;
}

enum gp_log_level gp_log_get_level(void)
{
	return gp_log_current_level;
}

enum gp_log_level gp_log_cycle_level(void)
{
	enum gp_log_level next;

	switch (gp_log_current_level) {
	case GP_LOG_INFO:
		next = GP_LOG_DEBUG;
		break;
	case GP_LOG_DEBUG:
		next = GP_LOG_TRACE;
		break;
	case GP_LOG_TRACE:
		next = GP_LOG_WARN;
		break;
	case GP_LOG_WARN:
		next = GP_LOG_ERROR;
		break;
	default:
		next = GP_LOG_INFO;
		break;
	}

	gp_log_current_level = next;
	return next;
}

int gp_log_parse_level(const char *str, enum gp_log_level *out)
{
	if (!str || !out)
		return -1;

	if (str_eq_ci(str, "off") || str_eq_ci(str, "none")) {
		*out = GP_LOG_OFF;
		return 0;
	}
	if (str_eq_ci(str, "error") || str_eq_ci(str, "err")) {
		*out = GP_LOG_ERROR;
		return 0;
	}
	if (str_eq_ci(str, "warn") || str_eq_ci(str, "warning")) {
		*out = GP_LOG_WARN;
		return 0;
	}
	if (str_eq_ci(str, "info") || str_eq_ci(str, "inf")) {
		*out = GP_LOG_INFO;
		return 0;
	}
	if (str_eq_ci(str, "debug") || str_eq_ci(str, "dbg")) {
		*out = GP_LOG_DEBUG;
		return 0;
	}
	if (str_eq_ci(str, "trace") || str_eq_ci(str, "trc")) {
		*out = GP_LOG_TRACE;
		return 0;
	}
	return -1;
}

void gp_log_msg(enum gp_log_level level, const char *fmt, ...)
{
	va_list ap;

	if (!gp_log_enabled(level))
		return;

#ifdef _WIN32
	{
		SYSTEMTIME st;

		GetSystemTime(&st);
		fprintf(stderr, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ [%s] ",
			st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
			level_tag(level));
	}
#else
	{
		struct timespec ts;
		struct tm tm_buf;
		char time_buf[32];

		clock_gettime(CLOCK_REALTIME, &ts);
		gmtime_r(&ts.tv_sec, &tm_buf);
		strftime(time_buf, sizeof(time_buf), "%Y-%m-%dT%H:%M:%S",
			 &tm_buf);
		fprintf(stderr, "%s.%03ldZ [%s] ", time_buf,
			ts.tv_nsec / 1000000L, level_tag(level));
	}
#endif

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	fputc('\n', stderr);
	fflush(stderr);
}
