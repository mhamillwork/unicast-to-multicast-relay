/* SPDX-License-Identifier: MIT */
#ifndef GP_INJECT_H
#define GP_INJECT_H

#include <stdbool.h>
#include <stddef.h>

struct gp_inject_cfg {
	char mode[8];
	char image[256];
	char image_pull_policy[32];
	char config_map[64];
	char log_level[16];
	bool inject_all;
};

/* Build an AdmissionReview response for one webhook request.
 * Returns 0 on success, or negative errno.
 */
int gp_inject_handle(const struct gp_inject_cfg *cfg, const char *review,
		     char *out, size_t out_cap);

#endif /* GP_INJECT_H */
