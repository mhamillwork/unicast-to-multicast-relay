/* SPDX-License-Identifier: MIT */
#ifndef GP_LOG_H
#define GP_LOG_H

#include <stdarg.h>
#include <stdbool.h>

enum gp_log_level {
	GP_LOG_OFF   = 0,
	GP_LOG_ERROR = 1,
	GP_LOG_WARN  = 2,
	GP_LOG_INFO  = 3,
	GP_LOG_DEBUG = 4,
	GP_LOG_TRACE = 5,
};

extern enum gp_log_level gp_log_current_level;

void gp_log_set_level(enum gp_log_level level);
enum gp_log_level gp_log_get_level(void);
enum gp_log_level gp_log_cycle_level(void);
const char *gp_log_level_name(enum gp_log_level level);
int gp_log_parse_level(const char *str, enum gp_log_level *out);

static inline bool gp_log_enabled(enum gp_log_level level)
{
	return level != GP_LOG_OFF && level <= gp_log_current_level;
}

#if defined(__GNUC__) || defined(__clang__)
#define GP_PRINTF_FMT(a, b) __attribute__((format(printf, a, b)))
#else
#define GP_PRINTF_FMT(a, b)
#endif

void gp_log_msg(enum gp_log_level level, const char *fmt, ...)
	GP_PRINTF_FMT(2, 3);

#define gp_log(level, fmt, ...)						\
	do {								\
		if (gp_log_enabled(level))				\
			gp_log_msg((level), fmt, ##__VA_ARGS__);	\
	} while (0)

#define gp_err(fmt, ...)   gp_log(GP_LOG_ERROR, fmt, ##__VA_ARGS__)
#define gp_warn(fmt, ...)  gp_log(GP_LOG_WARN,  fmt, ##__VA_ARGS__)
#define gp_info(fmt, ...)  gp_log(GP_LOG_INFO,  fmt, ##__VA_ARGS__)
#define gp_debug(fmt, ...) gp_log(GP_LOG_DEBUG, fmt, ##__VA_ARGS__)
#define gp_trace(fmt, ...) gp_log(GP_LOG_TRACE, fmt, ##__VA_ARGS__)

#endif /* GP_LOG_H */
