/* SPDX-License-Identifier: MIT */
#ifndef GP_LOG_H
#define GP_LOG_H

#include <stdarg.h>

enum gp_log_level {
	GP_LOG_ERROR = 0,
	GP_LOG_WARN  = 1,
	GP_LOG_INFO  = 2,
	GP_LOG_DEBUG = 3,
};

void gp_log_set_level(enum gp_log_level level);
int gp_log_parse_level(const char *str, enum gp_log_level *out);
void gp_log_msg(enum gp_log_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

#define gp_err(fmt, ...)   gp_log_msg(GP_LOG_ERROR, fmt, ##__VA_ARGS__)
#define gp_warn(fmt, ...)  gp_log_msg(GP_LOG_WARN,  fmt, ##__VA_ARGS__)
#define gp_info(fmt, ...)  gp_log_msg(GP_LOG_INFO,  fmt, ##__VA_ARGS__)
#define gp_debug(fmt, ...) gp_log_msg(GP_LOG_DEBUG, fmt, ##__VA_ARGS__)

#endif /* GP_LOG_H */
