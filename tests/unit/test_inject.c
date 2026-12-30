/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_inject.h"

static const char review_plain[] =
	"{\"apiVersion\":\"admission.k8s.io/v1\",\"kind\":\"AdmissionReview\","
	"\"request\":{\"uid\":\"abc-123\",\"object\":{"
	"\"metadata\":{\"name\":\"app\",\"labels\":{\"app\":\"demo\"}},"
	"\"spec\":{\"containers\":[{\"name\":\"app\",\"image\":\"demo:1\"}]}}}}";

static const char review_skip[] =
	"{\"apiVersion\":\"admission.k8s.io/v1\",\"kind\":\"AdmissionReview\","
	"\"request\":{\"uid\":\"skip-1\",\"object\":{"
	"\"metadata\":{\"name\":\"app\",\"labels\":{\"group-plane.io/inject\":\"false\"}},"
	"\"spec\":{\"containers\":[{\"name\":\"app\",\"image\":\"demo:1\"}]}}}}";

static const char review_reflector[] =
	"{\"apiVersion\":\"admission.k8s.io/v1\",\"kind\":\"AdmissionReview\","
	"\"request\":{\"uid\":\"ref-1\",\"object\":{"
	"\"metadata\":{\"name\":\"reflector\",\"labels\":{"
	"\"app.kubernetes.io/component\":\"reflector-active\"}},"
	"\"spec\":{\"containers\":[{\"name\":\"reflector\",\"image\":\"gp:1\"}]}}}}";

static int b64_decode(const char *in, char *out, size_t out_cap)
{
	static const char tab[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t n = 0;
	unsigned int val = 0;
	int valb = -8;

	for (; *in && *in != '='; in++) {
		const char *p = strchr(tab, *in);

		if (!p)
			return -1;
		val = (val << 6) + (unsigned int)(p - tab);
		valb += 6;
		if (valb >= 0) {
			if (n + 1U >= out_cap)
				return -1;
			out[n++] = (char)((val >> valb) & 0xFF);
			valb -= 8;
		}
	}
	out[n] = '\0';
	return 0;
}

static void decode_patch(const char *review_out, char *patch, size_t cap)
{
	const char *p = strstr(review_out, "\"patch\":\"");
	char b64[12288];
	size_t n = 0;

	assert(p);
	p += strlen("\"patch\":\"");
	while (*p && *p != '"' && n + 1U < sizeof(b64))
		b64[n++] = *p++;
	b64[n] = '\0';
	assert(b64_decode(b64, patch, cap) == 0);
}

int main(void)
{
	struct gp_inject_cfg cfg;
	char out[16384];
	char patch[8192];

	memset(&cfg, 0, sizeof(cfg));
	snprintf(cfg.mode, sizeof(cfg.mode), "tun");
	snprintf(cfg.image, sizeof(cfg.image), "example/group-plane:test");
	snprintf(cfg.image_pull_policy, sizeof(cfg.image_pull_policy),
		 "IfNotPresent");
	snprintf(cfg.config_map, sizeof(cfg.config_map), "group-plane-config");
	snprintf(cfg.log_level, sizeof(cfg.log_level), "info");
	cfg.inject_all = true;

	assert(gp_inject_handle(&cfg, review_plain, out, sizeof(out)) == 0);
	assert(strstr(out, "\"uid\":\"abc-123\""));
	assert(strstr(out, "\"allowed\":true"));
	assert(strstr(out, "\"patchType\":\"JSONPatch\""));
	decode_patch(out, patch, sizeof(patch));
	assert(strstr(patch, "\"name\":\"group-plane\""));
	assert(strstr(patch, "/etc/group-plane/tun.conf"));
	assert(strstr(patch, "\"privileged\":true"));
	assert(strstr(patch, "dev gp0"));
	assert(strstr(patch, "\"restartPolicy\":\"Always\""));
	assert(strstr(patch, "group-plane-config"));

	assert(gp_inject_handle(&cfg, review_skip, out, sizeof(out)) == 0);
	assert(strstr(out, "\"uid\":\"skip-1\""));
	assert(strstr(out, "\"patchType\"") == NULL);

	assert(gp_inject_handle(&cfg, review_reflector, out, sizeof(out)) == 0);
	assert(strstr(out, "\"uid\":\"ref-1\""));
	assert(strstr(out, "\"patchType\"") == NULL);

	snprintf(cfg.mode, sizeof(cfg.mode), "cloud");
	assert(gp_inject_handle(&cfg, review_plain, out, sizeof(out)) == 0);
	decode_patch(out, patch, sizeof(patch));
	assert(strstr(patch, "mcast-lo-setup"));
	assert(strstr(patch, "/etc/group-plane/cloud.conf"));
	assert(strstr(patch, "dev lo"));

	cfg.inject_all = false;
	assert(gp_inject_handle(&cfg, review_plain, out, sizeof(out)) == 0);
	assert(strstr(out, "\"patchType\"") == NULL);

	printf("PASS test_inject\n");
	return 0;
}
