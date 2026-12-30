/* SPDX-License-Identifier: MIT */
/*
 * Crash-oriented decoder fuzzer. Uses a deterministic PRNG so `make test`
 * is reproducible. Built with ASan/UBSan under `make sanitize`.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_igmp.h"
#include "gp_proto.h"

static uint32_t rng_state = 0xC0FFEE01U;

static uint32_t rng_u32(void)
{
	rng_state = rng_state * 1664525U + 1013904223U;
	return rng_state;
}

static void fill_noise(uint8_t *buf, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		buf[i] = (uint8_t)rng_u32();
}

static void mutate(uint8_t *buf, size_t n)
{
	unsigned int flips = 1U + (rng_u32() % 8U);
	unsigned int i;

	if (n == 0)
		return;
	for (i = 0; i < flips; i++)
		buf[rng_u32() % n] ^= (uint8_t)(1U << (rng_u32() % 8U));
}

int main(void)
{
	uint8_t seed[256];
	uint8_t buf[512];
	struct gp_vxlan_pkt vx;
	struct gp_ctrl_msg ctrl;
	struct gp_pub_msg pub;
	struct gp_mem_msg mem;
	uint32_t joins[8];
	uint32_t leaves[8];
	size_t njoins;
	size_t nleaves;
	const uint8_t payload[] = "fuzz";
	size_t seed_len;
	unsigned int i;
	unsigned int iters = 20000;
	const char *env = getenv("GP_FUZZ_ITERS");

	if (env && env[0])
		iters = (unsigned int)strtoul(env, NULL, 10);

	seed_len = gp_vxlan_encode_udp(seed, sizeof(seed), 1001,
				       0x0a000001U, 40000,
				       0xef01010aU, 5000,
				       payload, 4);
	if (seed_len == 0)
		return 1;

	for (i = 0; i < iters; i++) {
		size_t n = 1U + (rng_u32() % sizeof(buf));

		if ((i & 1U) == 0 && seed_len <= sizeof(buf)) {
			memcpy(buf, seed, seed_len);
			n = seed_len;
			mutate(buf, n);
			if ((rng_u32() % 5U) == 0 && n > 1)
				n -= 1U + (rng_u32() % (n - 1U));
		} else {
			fill_noise(buf, n);
		}

		(void)gp_vxlan_decode(buf, n, &vx);
		(void)gp_decode_ctrl(buf, n, &ctrl);
		(void)gp_decode_pub(buf, n, &pub);
		(void)gp_decode_mem(buf, n, &mem);
		njoins = 0;
		nleaves = 0;
		(void)gp_igmp_parse(buf, n, joins, &njoins, 8, leaves, &nleaves, 8);
	}

	printf("fuzz_decode: PASS (%u iterations)\n", iters);
	return 0;
}
