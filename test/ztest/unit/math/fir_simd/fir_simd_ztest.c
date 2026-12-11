// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Cross-architecture side-by-side bit-exactness verification for ARM and
 * RISC-V SIMD FIR filter kernels against fir_generic.c.
 */

#include <zephyr/ztest.h>
#include <sof/common.h>
#include <sof/math/fir_generic.h>
#include <user/fir.h>
#include <stdint.h>
#include <string.h>

#include "ref_kernel.h"

#if !SOF_USE_ARM_SIMD(FILTER) && !SOF_USE_RISCV_SIMD(FILTER)
#error "fir_simd ztest requires CONFIG_FILTER_ARM_SIMD or CONFIG_FILTER_RISCV_SIMD"
#endif

#define MAX_TAPS	128
#define NUM_SAMPLES	192
#define GUARD_WORD	0x5a5a5a5a

static uint32_t rnd_state = 0x7319a5c3U;

static uint32_t rnd_next(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return rnd_state;
}

static const int32_t edge32[] = {
	0, 1, -1, INT32_MIN, INT32_MAX, 0x40000000, -0x40000000,
	0x7fff0000, -0x7fff0000, INT32_MIN + 1, INT32_MAX - 1,
};

static int32_t rnd_sample(void)
{
	return (rnd_next() & 3U) ? (int32_t)rnd_next() :
		edge32[rnd_next() % ARRAY_SIZE(edge32)];
}

static uint8_t coef_buf[sizeof(struct sof_fir_coef_data) +
			(MAX_TAPS + 4) * sizeof(int16_t)] __aligned(16);
static int32_t delay_simd[MAX_TAPS + 16] __aligned(16);
static int32_t delay_ref[MAX_TAPS + 16] __aligned(16);
static int32_t in_samples[NUM_SAMPLES];

static void verify_fir_config(int taps, int out_shift, bool saturating)
{
	struct sof_fir_coef_data *coef_hdr = (struct sof_fir_coef_data *)coef_buf;
	struct fir_state_32x16 st_simd, st_ref;
	int32_t *d_simd = &delay_simd[4];
	int32_t *d_ref = &delay_ref[4];
	int i, delay_words;

	memset(coef_buf, 0, sizeof(coef_buf));
	coef_hdr->length = (int16_t)taps;
	coef_hdr->out_shift = (int16_t)out_shift;
	for (i = 0; i < taps; i++) {
		coef_hdr->coef[i] = saturating ?
			((i & 1) ? INT16_MAX : INT16_MIN) : (int16_t)rnd_next();
	}

	zassert_equal(fir_delay_size(coef_hdr), ref_fir_delay_size(coef_hdr),
		      "taps=%d: fir_delay_size mismatch", taps);

	for (i = 0; i < NUM_SAMPLES; i++) {
		in_samples[i] = saturating ?
			((i & 1) ? INT32_MAX : INT32_MIN) : rnd_sample();
	}

	/* 1. Single-sample fir_32x16() */
	memset(delay_simd, 0, sizeof(delay_simd));
	memset(delay_ref, 0, sizeof(delay_ref));
	zassert_ok(fir_init_coef(&st_simd, coef_hdr));
	zassert_ok(ref_fir_init_coef(&st_ref, coef_hdr));
	delay_words = st_simd.length;
	delay_simd[3] = GUARD_WORD;
	delay_simd[4 + delay_words + 2] = GUARD_WORD;
	fir_init_delay(&st_simd, &d_simd);
	ref_fir_init_delay(&st_ref, &d_ref);

	for (i = 0; i < NUM_SAMPLES; i++) {
		int32_t y_simd = fir_32x16(&st_simd, in_samples[i]);
		int32_t y_ref = ref_fir_32x16(&st_ref, in_samples[i]);

		zassert_equal(y_simd, y_ref,
			      "1x taps=%d shift=%d idx=%d: got=%ld exp=%ld",
			      taps, out_shift, i, (long)y_simd, (long)y_ref);
	}
	zassert_equal(delay_simd[3], GUARD_WORD, "1x leading delay guard overwritten");
	zassert_equal(delay_simd[4 + delay_words + 2], GUARD_WORD,
		      "1x trailing delay guard overwritten");

	/* 2. Dual-sample fir_32x16_2x() */
	d_simd = &delay_simd[4];
	d_ref = &delay_ref[4];
	memset(delay_simd, 0, sizeof(delay_simd));
	memset(delay_ref, 0, sizeof(delay_ref));
	zassert_ok(fir_init_coef(&st_simd, coef_hdr));
	zassert_ok(ref_fir_init_coef(&st_ref, coef_hdr));
	delay_simd[3] = GUARD_WORD;
	delay_simd[4 + delay_words + 2] = GUARD_WORD;
	fir_init_delay(&st_simd, &d_simd);
	ref_fir_init_delay(&st_ref, &d_ref);

	for (i = 0; i < NUM_SAMPLES; i += 2) {
		int32_t y0_simd, y1_simd, y0_ref, y1_ref;

		fir_32x16_2x(&st_simd, in_samples[i], in_samples[i + 1], &y0_simd, &y1_simd);
		ref_fir_32x16_2x(&st_ref, in_samples[i], in_samples[i + 1], &y0_ref, &y1_ref);
		zassert_equal(y0_simd, y0_ref,
			      "2x y0 taps=%d shift=%d idx=%d: got=%ld exp=%ld",
			      taps, out_shift, i, (long)y0_simd, (long)y0_ref);
		zassert_equal(y1_simd, y1_ref,
			      "2x y1 taps=%d shift=%d idx=%d: got=%ld exp=%ld",
			      taps, out_shift, i, (long)y1_simd, (long)y1_ref);
	}
	zassert_equal(delay_simd[3], GUARD_WORD, "2x leading delay guard overwritten");
	zassert_equal(delay_simd[4 + delay_words + 2], GUARD_WORD,
		      "2x trailing delay guard overwritten");
}

ZTEST(fir_simd_suite, test_fir_bit_exact_all_lengths)
{
	static const int tap_counts[] = { 4, 8, 12, 16, 20, 28, 32, 64, 128 };
	static const int shifts[] = { -2, 0, 1, 3 };
	size_t ti, si;

	rnd_state = 0x7319a5c3U;

	for (ti = 0; ti < ARRAY_SIZE(tap_counts); ti++) {
		for (si = 0; si < ARRAY_SIZE(shifts); si++)
			verify_fir_config(tap_counts[ti], shifts[si], false);
	}
}

ZTEST(fir_simd_suite, test_fir_saturation_and_bypass)
{
	struct fir_state_32x16 st;
	int32_t y0, y1;

	verify_fir_config(16, -2, true);
	verify_fir_config(32, 0, true);

	/* Bypass behavior after fir_reset() from an active filter state */
	st.rwi = 4;
	st.taps = 16;
	st.length = 18;
	st.out_shift = 2;
	st.delay = NULL;
	fir_reset(&st);
	zassert_equal(st.taps, 0, "fir_reset must clear taps");
	zassert_equal(st.length, 0, "fir_reset must clear length");
	zassert_equal(fir_32x16(&st, 0x12345678), 0x12345678, "1x bypass mismatch");
	fir_32x16_2x(&st, 0x11223344, -0x55667788, &y0, &y1);
	zassert_equal(y0, 0x11223344, "2x y0 bypass mismatch");
	zassert_equal(y1, -0x55667788, "2x y1 bypass mismatch");
}

ZTEST_SUITE(fir_simd_suite, NULL, NULL, NULL, NULL, NULL);
