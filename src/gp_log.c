/* SPDX-License-Identifier: MIT */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "gp_log.h"

static enum gp_log_level current_level = GP_LOG_INFO;

static const char *level_str(enum gp_log_level level)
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
	default:
		return "UNK";
	}
}

void gp_log_set_level(enum gp_log_level level)
{
	current_level = level;
}

int gp_log_parse_level(const char *str, enum gp_log_level *out)
{
	if (!str || !out)
		return -1;

	if (strcmp(str, "error") == 0) {
		*out = GP_LOG_ERROR;
		return 0;
	}
	if (strcmp(str, "warn") == 0) {
		*out = GP_LOG_WARN;
		return 0;
	}
	if (strcmp(str, "info") == 0) {
		*out = GP_LOG_INFO;
		return 0;
	}
	if (strcmp(str, "debug") == 0) {
		*out = GP_LOG_DEBUG;
		return 0;
	}
	return -1;
}

void gp_log_msg(enum gp_log_level level, const char *fmt, ...)
{
	va_list ap;

	if (level > current_level)
		return;

#ifdef _WIN32
	{
		SYSTEMTIME st;

		GetSystemTime(&st);
		fprintf(stderr, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ [%s] ",
			st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
			level_str(level));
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
			ts.tv_nsec / 1000000L, level_str(level));
	}
#endif

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	fputc('\n', stderr);
	fflush(stderr);
}
