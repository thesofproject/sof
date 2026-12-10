// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <stdint.h>
#include <string.h>
#include <sof/common.h>
#include <sof/audio/format.h>
#include "mixin_mixout.h"
#include "ref_kernel.h"

#define BUF_LEN		97
#define GUARD_WORDS	8
#define GUARD_S16	((int16_t)0x5aa5)
#define GUARD_S32	((int32_t)0x5a5aa5a5)

static uint32_t rng_state;

static uint32_t next_u32(void)
{
	rng_state = rng_state * 1664525U + 1013904223U;
	return rng_state;
}

static int16_t gen_s16(size_t idx)
{
	static const int16_t corners[] = {
		0, 1, -1, 32767, -32768, 32766, -32767, 16384, -16384, 24576, -24576
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int16_t)(next_u32() >> 16);
}

static int32_t gen_s24(size_t idx)
{
	static const int32_t corners[] = {
		0, 1, -1, INT24_MAXVALUE, INT24_MINVALUE,
		INT24_MAXVALUE - 1, INT24_MINVALUE + 1,
		0x557fffff, (int32_t)0xaa800000, 0x00400000, -0x00400000
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int32_t)next_u32();
}

static int32_t gen_s32(size_t idx)
{
	static const int32_t corners[] = {
		0, 1, -1, INT32_MAX, INT32_MIN,
		INT32_MAX - 1, INT32_MIN + 1,
		0x40000000, -0x40000000
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int32_t)next_u32();
}

#if CONFIG_FORMAT_FLOAT
static float gen_f32(size_t idx)
{
	static const float corners[] = {
		0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 1.5f, -1.5f
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return ((float)(int32_t)next_u32()) * (1.0f / 2147483648.0f);
}
#endif

struct overlap_case {
	int32_t start_sample;
	int32_t mixed_samples;
	int32_t sample_count;
	size_t src_off;
	size_t dst_off;
};

static const struct overlap_case overlap_cases[] = {
	/* Pure mix, aligned */
	{ 0, 64, 64, 0, 0 },
	/* Pure mix, both 2-byte misaligned */
	{ 1, 64, 63, 1, 0 },
	/* Partial mix + partial copy, circular wrap */
	{ 5, 37, 69, 53, 61 },
	/* Pure copy, circular wrap */
	{ 12, 12, 55, 71, 47 },
	/* Small odd counts */
	{ 0, 7, 13, 3, 2 },
	/* Boundary wrap on dst + start_sample */
	{ 25, 50, 70, 80, 85 },
};

static const uint16_t gain_values[] = {
	0, 1, 256, 512, 768, IPC4_MIXIN_UNITY_GAIN, 1536, 0x8001
};

ZTEST(mixin_mixout_simd, test_mixin_s16_bit_exact)
{
	static int16_t src_buf[BUF_LEN];
	static int16_t dst_ref[BUF_LEN + 2 * GUARD_WORDS];
	static int16_t dst_opt[BUF_LEN + 2 * GUARD_WORDS];
	mix_func ref_mix, ref_gain, opt_mix, opt_gain;
	size_t c, g, i;

	ref_mix = ref_mixin_get_mix_func(SOF_IPC_FRAME_S16_LE);
	ref_gain = ref_mixin_get_gain_func(SOF_IPC_FRAME_S16_LE);
	zassert_not_null(ref_mix);
	zassert_not_null(ref_gain);
	zassert_true(mixin_get_processing_functions(SOF_IPC_FRAME_S16_LE, &opt_mix, &opt_gain));
	rng_state = 0x10203040U;

	for (c = 0; c < ARRAY_SIZE(overlap_cases); c++) {
		const struct overlap_case *oc = &overlap_cases[c];
		struct cir_buf_ptr src, snk_ref, snk_opt;

		for (i = 0; i < BUF_LEN; i++)
			src_buf[i] = gen_s16(i + c * 5);

		/* mix_s16 */
		for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
			int16_t v = (i >= GUARD_WORDS && i < GUARD_WORDS + BUF_LEN) ?
				    gen_s16(i + 7) : GUARD_S16;

			dst_ref[i] = v;
			dst_opt[i] = v;
		}
		src.buf_start = src_buf;
		src.buf_end = src_buf + BUF_LEN;
		src.ptr = src_buf + oc->src_off;
		snk_ref.buf_start = dst_ref + GUARD_WORDS;
		snk_ref.buf_end = dst_ref + GUARD_WORDS + BUF_LEN;
		snk_ref.ptr = dst_ref + GUARD_WORDS + oc->dst_off;
		snk_opt.buf_start = dst_opt + GUARD_WORDS;
		snk_opt.buf_end = dst_opt + GUARD_WORDS + BUF_LEN;
		snk_opt.ptr = dst_opt + GUARD_WORDS + oc->dst_off;

		ref_mix(&snk_ref, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);
		opt_mix(&snk_opt, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);

		for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
			zassert_equal(dst_opt[i], dst_ref[i],
				      "mix_s16 case=%zu idx=%zu: opt=%d ref=%d",
				      c, i, dst_opt[i], dst_ref[i]);

		/* mix_s16_gain */
		for (g = 0; g < ARRAY_SIZE(gain_values); g++) {
			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				int16_t v = (i >= GUARD_WORDS && i < GUARD_WORDS + BUF_LEN) ?
					    gen_s16(i + g * 3) : GUARD_S16;

				dst_ref[i] = v;
				dst_opt[i] = v;
			}
			ref_gain(&snk_ref, oc->start_sample, oc->mixed_samples, &src,
				 oc->sample_count, gain_values[g]);
			opt_gain(&snk_opt, oc->start_sample, oc->mixed_samples, &src,
				 oc->sample_count, gain_values[g]);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "mix_s16_gain case=%zu gain=%u idx=%zu: opt=%d ref=%d",
					      c, gain_values[g], i, dst_opt[i], dst_ref[i]);
		}
	}
}

static void verify_mixin_s32_fmt(enum sof_ipc_frame fmt, bool is_s24)
{
	static int32_t src_buf[BUF_LEN];
	static int32_t dst_ref[BUF_LEN + 2 * GUARD_WORDS];
	static int32_t dst_opt[BUF_LEN + 2 * GUARD_WORDS];
	mix_func ref_mix, ref_gain, opt_mix, opt_gain;
	size_t c, g, i;

	ref_mix = ref_mixin_get_mix_func(fmt);
	ref_gain = ref_mixin_get_gain_func(fmt);
	zassert_not_null(ref_mix);
	zassert_not_null(ref_gain);
	zassert_true(mixin_get_processing_functions(fmt, &opt_mix, &opt_gain));

	for (c = 0; c < ARRAY_SIZE(overlap_cases); c++) {
		const struct overlap_case *oc = &overlap_cases[c];
		struct cir_buf_ptr src, snk_ref, snk_opt;

		for (i = 0; i < BUF_LEN; i++)
			src_buf[i] = is_s24 ? gen_s24(i + c * 3) : gen_s32(i + c * 3);

		for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
			int32_t v = (i >= GUARD_WORDS && i < GUARD_WORDS + BUF_LEN) ?
				    (is_s24 ? gen_s24(i + 5) : gen_s32(i + 5)) : GUARD_S32;

			dst_ref[i] = v;
			dst_opt[i] = v;
		}
		src.buf_start = src_buf;
		src.buf_end = src_buf + BUF_LEN;
		src.ptr = src_buf + oc->src_off;
		snk_ref.buf_start = dst_ref + GUARD_WORDS;
		snk_ref.buf_end = dst_ref + GUARD_WORDS + BUF_LEN;
		snk_ref.ptr = dst_ref + GUARD_WORDS + oc->dst_off;
		snk_opt.buf_start = dst_opt + GUARD_WORDS;
		snk_opt.buf_end = dst_opt + GUARD_WORDS + BUF_LEN;
		snk_opt.ptr = dst_opt + GUARD_WORDS + oc->dst_off;

		ref_mix(&snk_ref, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);
		opt_mix(&snk_opt, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);

		for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
			zassert_equal(dst_opt[i], dst_ref[i],
				      "mix fmt=%d case=%zu idx=%zu: opt=0x%x ref=0x%x",
				      fmt, c, i, dst_opt[i], dst_ref[i]);

		for (g = 0; g < ARRAY_SIZE(gain_values); g++) {
			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				int32_t v = (i >= GUARD_WORDS && i < GUARD_WORDS + BUF_LEN) ?
					    (is_s24 ? gen_s24(i + g) : gen_s32(i + g)) : GUARD_S32;

				dst_ref[i] = v;
				dst_opt[i] = v;
			}
			ref_gain(&snk_ref, oc->start_sample, oc->mixed_samples, &src,
				 oc->sample_count, gain_values[g]);
			opt_gain(&snk_opt, oc->start_sample, oc->mixed_samples, &src,
				 oc->sample_count, gain_values[g]);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "mix_gain fmt=%d case=%zu gain=%u idx=%zu: opt=0x%x ref=0x%x",
					      fmt, c, gain_values[g], i, dst_opt[i], dst_ref[i]);
		}
	}
}

ZTEST(mixin_mixout_simd, test_mixin_s24_s32_bit_exact)
{
	rng_state = 0x50607080U;
	verify_mixin_s32_fmt(SOF_IPC_FRAME_S24_4LE, true);
	verify_mixin_s32_fmt(SOF_IPC_FRAME_S32_LE, false);
}

#if CONFIG_FORMAT_FLOAT
ZTEST(mixin_mixout_simd, test_mixin_float_bit_exact)
{
	static float src_buf[BUF_LEN];
	static float dst_ref[BUF_LEN];
	static float dst_opt[BUF_LEN];
	mix_func ref_mix, ref_gain, opt_mix, opt_gain;
	size_t c, i;

	ref_mix = ref_mixin_get_mix_func(SOF_IPC_FRAME_FLOAT);
	ref_gain = ref_mixin_get_gain_func(SOF_IPC_FRAME_FLOAT);
	zassert_not_null(ref_mix);
	zassert_not_null(ref_gain);
	zassert_true(mixin_get_processing_functions(SOF_IPC_FRAME_FLOAT, &opt_mix, &opt_gain));
	rng_state = 0x90a0b0c0U;

	for (c = 0; c < ARRAY_SIZE(overlap_cases); c++) {
		const struct overlap_case *oc = &overlap_cases[c];
		struct cir_buf_ptr src, snk_ref, snk_opt;

		for (i = 0; i < BUF_LEN; i++) {
			src_buf[i] = gen_f32(i + c);
			dst_ref[i] = gen_f32(i + 11);
			dst_opt[i] = dst_ref[i];
		}
		src.buf_start = src_buf;
		src.buf_end = src_buf + BUF_LEN;
		src.ptr = src_buf + oc->src_off;
		snk_ref.buf_start = dst_ref;
		snk_ref.buf_end = dst_ref + BUF_LEN;
		snk_ref.ptr = dst_ref + oc->dst_off;
		snk_opt.buf_start = dst_opt;
		snk_opt.buf_end = dst_opt + BUF_LEN;
		snk_opt.ptr = dst_opt + oc->dst_off;

		ref_mix(&snk_ref, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);
		opt_mix(&snk_opt, oc->start_sample, oc->mixed_samples, &src, oc->sample_count, 0);
		zassert_mem_equal(dst_opt, dst_ref, sizeof(dst_ref),
				  "mix_float mismatch case=%zu", c);

		ref_gain(&snk_ref, oc->start_sample, oc->mixed_samples, &src,
			 oc->sample_count, 512);
		opt_gain(&snk_opt, oc->start_sample, oc->mixed_samples, &src,
			 oc->sample_count, 512);
		zassert_mem_equal(dst_opt, dst_ref, sizeof(dst_ref),
				  "mix_float_gain mismatch case=%zu", c);
	}
}
#endif

ZTEST_SUITE(mixin_mixout_simd, NULL, NULL, NULL, NULL, NULL);
