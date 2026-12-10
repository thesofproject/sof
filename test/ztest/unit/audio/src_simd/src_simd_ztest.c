// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <stdint.h>
#include <string.h>

#include "src_config.h"
#include "src_common.h"
#include "ref_kernel.h"

#define MAX_RING_WORDS	512
#define MAX_DELAY_WORDS	512
#define MAX_OUT_WORDS	128
#define MAX_COEFS	256

static uint32_t lcg_state = 0x13579bdfU;

static uint32_t next_rand32(void)
{
	lcg_state = lcg_state * 1664525U + 1013904223U;
	return lcg_state;
}

struct stage_desc {
	int idm;
	int odm;
	int num_of_subfilters;
	int subfilter_length;
	size_t blk_in;
	size_t blk_out;
	int shift;
	int times;
	bool sat_stress;
};

static const struct stage_desc test_stages[] = {
	/* Non-multiple-of-4 taps, upsample 2:3 */
	{ 1, 1, 3, 15, 2, 3, 1, 3, false },
	/* Multiple-of-4 taps, downsample 3:1 */
	{ 3, 1, 1, 24, 3, 1, 0, 4, false },
	/* Fractional 7:8 with odd tap count and saturation stress */
	{ 1, 1, 8, 13, 7, 8, 0, 2, true },
	/* Short subfilter (< 4 taps) */
	{ 1, 1, 2, 3, 1, 2, 0, 5, false },
};

static void build_stage_coefs(struct src_stage *st, const struct stage_desc *d,
			      int32_t *coef32, int16_t *coef16)
{
	size_t total = (size_t)d->num_of_subfilters * (size_t)d->subfilter_length;

	memset(st, 0, sizeof(*st));
	st->idm = d->idm;
	st->odm = d->odm;
	st->num_of_subfilters = d->num_of_subfilters;
	st->subfilter_length = d->subfilter_length;
	st->filter_length = d->num_of_subfilters * d->subfilter_length;
	st->blk_in = d->blk_in;
	st->blk_out = d->blk_out;
	st->shift = d->shift;

	for (size_t i = 0; i < total; i++) {
		int32_t r = (int32_t)next_rand32();

		if (d->sat_stress) {
			/* Large coefficients to intentionally exercise saturation */
			coef32[i] = (i & 1U) ? 0x60000000 : -0x60000000;
			coef16[i] = (i & 1U) ? 24576 : -24576;
		} else {
			coef32[i] = r >> 2;
			coef16[i] = (int16_t)(r >> 18);
		}
	}

#if SRC_SHORT
	st->coefs = coef16;
#else
	st->coefs = coef32;
#endif
}

static void init_src_state(struct src_state *st, const struct src_stage *cfg,
			   unsigned int nch, int32_t *fir_buf, int32_t *out_buf)
{
	st->fir_delay_size = src_fir_delay_length(cfg) * (int)nch;
	st->out_delay_size = src_out_delay_length(cfg) * (int)nch;
	zassert_true(st->fir_delay_size <= MAX_DELAY_WORDS);
	zassert_true(st->out_delay_size <= MAX_OUT_WORDS);

	st->fir_delay = fir_buf;
	st->out_delay = out_buf;
	st->fir_wp = &fir_buf[st->fir_delay_size - 1];
	st->out_rp = out_buf;

	for (int i = 0; i < st->fir_delay_size; i++)
		fir_buf[i] = (int32_t)next_rand32();
	memset(out_buf, 0, st->out_delay_size * sizeof(int32_t));
}

static void run_s32_stage_case(const struct stage_desc *d, unsigned int nch, int data_shift)
{
	static int32_t coef32[MAX_COEFS];
	static int16_t coef16[MAX_COEFS];
	static int32_t fir_ref[MAX_DELAY_WORDS];
	static int32_t fir_simd[MAX_DELAY_WORDS];
	static int32_t out_ref[MAX_OUT_WORDS];
	static int32_t out_simd[MAX_OUT_WORDS];
	static int32_t x_buf[MAX_RING_WORDS];
	static int32_t y_ref[MAX_RING_WORDS];
	static int32_t y_simd[MAX_RING_WORDS];
	struct src_stage cfg;
	struct src_state st_ref;
	struct src_state st_simd;
	struct src_stage_prm prm_ref;
	struct src_stage_prm prm_simd;
	size_t x_words = 40U * nch;
	size_t y_words = 48U * nch;

	zassert_true(x_words <= MAX_RING_WORDS && y_words <= MAX_RING_WORDS);
	build_stage_coefs(&cfg, d, coef32, coef16);
	init_src_state(&st_ref, &cfg, nch, fir_ref, out_ref);
	memcpy(fir_simd, fir_ref, st_ref.fir_delay_size * sizeof(int32_t));
	memcpy(out_simd, out_ref, st_ref.out_delay_size * sizeof(int32_t));
	st_simd = st_ref;
	st_simd.fir_delay = fir_simd;
	st_simd.out_delay = out_simd;
	st_simd.fir_wp = &fir_simd[st_ref.fir_wp - fir_ref];
	st_simd.out_rp = &out_simd[st_ref.out_rp - out_ref];

	for (size_t i = 0; i < x_words; i++) {
		int32_t v = (int32_t)next_rand32();

		if (data_shift == 8) {
			v >>= 8;
			if (i == 0)
				v = INT24_MAXVALUE;
			else if (i == 1)
				v = INT24_MINVALUE;
		} else {
			if (i == 0)
				v = INT32_MAX;
			else if (i == 1)
				v = INT32_MIN;
		}
		x_buf[i] = v;
	}
	memset(y_ref, 0x5a, y_words * sizeof(int32_t));
	memset(y_simd, 0x5a, y_words * sizeof(int32_t));

	/* Non-zero start offsets force circular wraps on x_buf and y_buf */
	prm_ref.nch = nch;
	prm_ref.times = d->times;
	prm_ref.x_rptr = &x_buf[(x_words - 5U * nch)];
	prm_ref.x_end_addr = &x_buf[x_words];
	prm_ref.x_size = x_words * sizeof(int32_t);
	prm_ref.y_wptr = &y_ref[(y_words - 7U * nch)];
	prm_ref.y_addr = y_ref;
	prm_ref.y_end_addr = &y_ref[y_words];
	prm_ref.y_size = y_words * sizeof(int32_t);
	prm_ref.shift = data_shift;
	prm_ref.state = &st_ref;
	prm_ref.stage = &cfg;

	prm_simd = prm_ref;
	prm_simd.y_wptr = &y_simd[(y_words - 7U * nch)];
	prm_simd.y_addr = y_simd;
	prm_simd.y_end_addr = &y_simd[y_words];
	prm_simd.state = &st_simd;

	/* Run 3 consecutive blocks to wrap internal delay lines */
	for (int iter = 0; iter < 3; iter++) {
		ref_src_polyphase_stage_cir(&prm_ref);
		src_polyphase_stage_cir(&prm_simd);

		zassert_mem_equal(y_simd, y_ref, y_words * sizeof(int32_t),
				  "s32 y mismatch nch=%u shift=%d iter=%d",
				  nch, data_shift, iter);
		zassert_mem_equal(fir_simd, fir_ref, st_ref.fir_delay_size * sizeof(int32_t),
				  "s32 fir_delay mismatch");
		zassert_equal(st_simd.fir_wp - fir_simd, st_ref.fir_wp - fir_ref);
		zassert_equal(st_simd.out_rp - out_simd, st_ref.out_rp - out_ref);
		zassert_equal(prm_simd.x_rptr, prm_ref.x_rptr);
		zassert_equal((int32_t *)prm_simd.y_wptr - y_simd,
			      (int32_t *)prm_ref.y_wptr - y_ref);
	}
}

static void run_s16_stage_case(const struct stage_desc *d, unsigned int nch)
{
	static int32_t coef32[MAX_COEFS];
	static int16_t coef16[MAX_COEFS];
	static int32_t fir_ref[MAX_DELAY_WORDS];
	static int32_t fir_simd[MAX_DELAY_WORDS];
	static int32_t out_ref[MAX_OUT_WORDS];
	static int32_t out_simd[MAX_OUT_WORDS];
	static int16_t x_buf[MAX_RING_WORDS];
	static int16_t y_ref[MAX_RING_WORDS];
	static int16_t y_simd[MAX_RING_WORDS];
	struct src_stage cfg;
	struct src_state st_ref;
	struct src_state st_simd;
	struct src_stage_prm prm_ref;
	struct src_stage_prm prm_simd;
	size_t x_words = 40U * nch;
	size_t y_words = 48U * nch;

	zassert_true(x_words <= MAX_RING_WORDS && y_words <= MAX_RING_WORDS);
	build_stage_coefs(&cfg, d, coef32, coef16);
	init_src_state(&st_ref, &cfg, nch, fir_ref, out_ref);
	memcpy(fir_simd, fir_ref, st_ref.fir_delay_size * sizeof(int32_t));
	memcpy(out_simd, out_ref, st_ref.out_delay_size * sizeof(int32_t));
	st_simd = st_ref;
	st_simd.fir_delay = fir_simd;
	st_simd.out_delay = out_simd;
	st_simd.fir_wp = &fir_simd[st_ref.fir_wp - fir_ref];
	st_simd.out_rp = &out_simd[st_ref.out_rp - out_ref];

	for (size_t i = 0; i < x_words; i++) {
		int16_t v = (int16_t)(next_rand32() >> 16);

		if (i == 0)
			v = INT16_MAX;
		else if (i == 1)
			v = INT16_MIN;
		else if (i == 2)
			v = -1;
		x_buf[i] = v;
	}
	memset(y_ref, 0x5a, y_words * sizeof(int16_t));
	memset(y_simd, 0x5a, y_words * sizeof(int16_t));

	prm_ref.nch = nch;
	prm_ref.times = d->times;
	prm_ref.x_rptr = &x_buf[(x_words - 5U * nch)];
	prm_ref.x_end_addr = &x_buf[x_words];
	prm_ref.x_size = x_words * sizeof(int16_t);
	prm_ref.y_wptr = &y_ref[(y_words - 7U * nch)];
	prm_ref.y_addr = y_ref;
	prm_ref.y_end_addr = &y_ref[y_words];
	prm_ref.y_size = y_words * sizeof(int16_t);
	prm_ref.shift = 0;
	prm_ref.state = &st_ref;
	prm_ref.stage = &cfg;

	prm_simd = prm_ref;
	prm_simd.y_wptr = &y_simd[(y_words - 7U * nch)];
	prm_simd.y_addr = y_simd;
	prm_simd.y_end_addr = &y_simd[y_words];
	prm_simd.state = &st_simd;

	for (int iter = 0; iter < 3; iter++) {
		ref_src_polyphase_stage_cir_s16(&prm_ref);
		src_polyphase_stage_cir_s16(&prm_simd);

		zassert_mem_equal(y_simd, y_ref, y_words * sizeof(int16_t),
				  "s16 y mismatch nch=%u iter=%d", nch, iter);
		zassert_mem_equal(fir_simd, fir_ref, st_ref.fir_delay_size * sizeof(int32_t),
				  "s16 fir_delay mismatch");
		zassert_equal(st_simd.fir_wp - fir_simd, st_ref.fir_wp - fir_ref);
		zassert_equal(st_simd.out_rp - out_simd, st_ref.out_rp - out_ref);
		zassert_equal(prm_simd.x_rptr, prm_ref.x_rptr);
		zassert_equal((int16_t *)prm_simd.y_wptr - y_simd,
			      (int16_t *)prm_ref.y_wptr - y_ref);
	}
}

ZTEST(src_simd, test_src_s24_s32_bit_exact)
{
	static const unsigned int chs[] = { 1, 2, 3, 4, 6 };

	for (size_t si = 0; si < ARRAY_SIZE(test_stages); si++) {
		for (size_t ci = 0; ci < ARRAY_SIZE(chs); ci++) {
			run_s32_stage_case(&test_stages[si], chs[ci], 0);
			run_s32_stage_case(&test_stages[si], chs[ci], 8);
		}
	}
}

ZTEST(src_simd, test_src_s16_bit_exact)
{
	static const unsigned int chs[] = { 1, 2, 3, 4, 6 };

	for (size_t si = 0; si < ARRAY_SIZE(test_stages); si++) {
		for (size_t ci = 0; ci < ARRAY_SIZE(chs); ci++)
			run_s16_stage_case(&test_stages[si], chs[ci]);
	}
}

ZTEST_SUITE(src_simd, NULL, NULL, NULL, NULL, NULL);
