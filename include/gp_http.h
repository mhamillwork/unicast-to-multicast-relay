/* SPDX-License-Identifier: MIT */
#ifndef GP_HTTP_H
#define GP_HTTP_H

#include <stddef.h>

/* Minimal HTTP/1.1 GET. Supports http:// and https://.
 * token may be NULL. ca_file may be NULL.
 * Returns HTTP status code, or negative errno.
 */
int gp_http_get(const char *url, const char *token, const char *ca_file,
		char *body, size_t body_cap, size_t *body_len_out);

#endif /* GP_HTTP_H */
