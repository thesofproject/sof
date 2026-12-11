// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <sof/common.h>
#include <sof/audio/audio_stream.h>
#include "tdfb.h"
#include "tdfb_comp.h"
#include "ref_kernels.h"
#include <limits.h>
#include <stdint.h>
#include <string.h>

#define MAX_FILTERS	8
#define MAX_TAPS	32
#define MAX_DELAY_LEN	(MAX_TAPS + 4)
#define MAX_BUF_FRAMES	48
#define MAX_CHANNELS	4

static struct tdfb_comp_data cd_ref;
static struct tdfb_comp_data cd_opt;
static struct sof_tdfb_config tdfb_cfg;
static int16_t in_sel_arr[MAX_FILTERS];
static int16_t out_mix_arr[MAX_FILTERS];
static int16_t coef_arr[MAX_FILTERS][MAX_TAPS];
static int32_t delay_ref[MAX_FILTERS][MAX_DELAY_LEN];
static int32_t delay_opt[MAX_FILTERS][MAX_DELAY_LEN];

static int16_t src_s16[MAX_BUF_FRAMES * MAX_CHANNELS];
static int16_t dst_s16_ref[MAX_BUF_FRAMES * MAX_CHANNELS];
static int16_t dst_s16_opt[MAX_BUF_FRAMES * MAX_CHANNELS];

static int32_t src_s32[MAX_BUF_FRAMES * MAX_CHANNELS];
static int32_t dst_s32_ref[MAX_BUF_FRAMES * MAX_CHANNELS];
static int32_t dst_s32_opt[MAX_BUF_FRAMES * MAX_CHANNELS];

static uint32_t prng_state = 0x51a7c0deU;
static uint32_t emp_hash;
static uint32_t emp_count;

void tdfb_direction_copy_emphasis(struct tdfb_comp_data *cd, unsigned int channels,
				  unsigned int *channel, int32_t x)
{
	ARG_UNUSED(cd);
	emp_hash = emp_hash * 16777619U ^ (uint32_t)x ^ (*channel << 24);
	emp_count++;
	(*channel)++;
	if (*channel >= channels)
		*channel = 0;
}

static uint32_t next_u32(void)
{
	uint32_t x = prng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	prng_state = x;
	return x;
}

static void setup_tdfb_pair(int num_filters, int taps, int out_shift,
			    unsigned int in_nch, unsigned int out_nch,
			    bool dir_upd, bool include_bypass)
{
	int i, t;

	memset(&cd_ref, 0, sizeof(cd_ref));
	memset(&cd_opt, 0, sizeof(cd_opt));
	memset(&tdfb_cfg, 0, sizeof(tdfb_cfg));
	memset(delay_ref, 0, sizeof(delay_ref));
	memset(delay_opt, 0, sizeof(delay_opt));

	tdfb_cfg.num_filters = (uint16_t)num_filters;
	tdfb_cfg.num_output_channels = (uint16_t)out_nch;

	for (i = 0; i < num_filters; i++) {
		int ftaps = (include_bypass && i == num_filters - 1) ? 0 : taps;

		in_sel_arr[i] = (int16_t)(i % (int)in_nch);
		/* Cover empty, single-bit, multi-bit, and high-bit-set masks */
		switch (i % 4) {
		case 0:
			out_mix_arr[i] = (int16_t)(1 << (i % (int)out_nch));
			break;
		case 1:
			out_mix_arr[i] = (int16_t)((1 << out_nch) - 1);
			break;
		case 2:
			out_mix_arr[i] = (int16_t)(0x5555 | (1 << (i % (int)out_nch)));
			break;
		default:
			out_mix_arr[i] = (i == 3 && num_filters > 4) ? 0 : 1;
			break;
		}

		for (t = 0; t < taps; t++)
			coef_arr[i][t] = (int16_t)next_u32();

		cd_ref.fir[i].rwi = (i * 2) % (taps + 2);
		cd_ref.fir[i].taps = ftaps;
		cd_ref.fir[i].length = ftaps ? (ftaps + 2) : 0;
		cd_ref.fir[i].out_shift = out_shift;
		cd_ref.fir[i].coef = coef_arr[i];
		cd_ref.fir[i].delay = delay_ref[i];

		for (t = 0; t < taps + 2; t++) {
			int32_t d = (int32_t)next_u32();

			delay_ref[i][t] = d;
			delay_opt[i][t] = d;
		}

		cd_opt.fir[i] = cd_ref.fir[i];
		cd_opt.fir[i].delay = delay_opt[i];
	}

	cd_ref.config = &tdfb_cfg;
	cd_ref.input_channel_select = in_sel_arr;
	cd_ref.output_channel_mix = out_mix_arr;
	cd_ref.direction_updates = dir_upd;

	cd_opt.config = &tdfb_cfg;
	cd_opt.input_channel_select = in_sel_arr;
	cd_opt.output_channel_mix = out_mix_arr;
	cd_opt.direction_updates = dir_upd;
}

ZTEST(audio_tdfb_simd, test_simd_backend_selected)
{
#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
#ifndef TDFB_ARM
	zassert_unreachable("Expected TDFB_ARM on ARM/ARM64");
#endif
#elif defined(CONFIG_RISCV)
#ifndef TDFB_RISCV
	zassert_unreachable("Expected TDFB_RISCV on RISC-V");
#endif
#endif
	zassert_true(true, "Backend selection verified");
}

static void verify_s16_case(unsigned int in_nch, unsigned int out_nch, int num_filters,
			    int taps, int out_shift, size_t src_off_fr, size_t dst_off_fr,
			    size_t frames, bool dir_upd, bool extreme, bool bypass)
{
	struct cir_buf_source src;
	struct cir_buf_sink snk_ref, snk_opt;
	size_t total_in = MAX_BUF_FRAMES * in_nch;
	size_t total_out = MAX_BUF_FRAMES * out_nch;
	uint32_t ref_hash, ref_cnt, opt_hash, opt_cnt;
	size_t i;

	setup_tdfb_pair(num_filters, taps, out_shift, in_nch, out_nch, dir_upd, bypass);
	for (i = 0; i < total_in; i++) {
		if (extreme) {
			static const int16_t c[4] = { INT16_MIN, INT16_MAX, -1, 1 };

			src_s16[i] = c[i & 3];
		} else {
			src_s16[i] = (int16_t)next_u32();
		}
	}
	memset(dst_s16_ref, 0x5a, total_out * sizeof(int16_t));
	memset(dst_s16_opt, 0x5a, total_out * sizeof(int16_t));

	src.buf_start = src_s16;
	src.buf_end = src_s16 + total_in;
	src.ptr = src_s16 + src_off_fr * in_nch;

	snk_ref.buf_start = dst_s16_ref;
	snk_ref.buf_end = dst_s16_ref + total_out;
	snk_ref.ptr = dst_s16_ref + dst_off_fr * out_nch;

	snk_opt.buf_start = dst_s16_opt;
	snk_opt.buf_end = dst_s16_opt + total_out;
	snk_opt.ptr = dst_s16_opt + dst_off_fr * out_nch;

	emp_hash = 2166136261U;
	emp_count = 0;
	ref_tdfb_fir_s16(&cd_ref, &src, in_nch, &snk_ref, out_nch, frames);
	ref_hash = emp_hash;
	ref_cnt = emp_count;

	emp_hash = 2166136261U;
	emp_count = 0;
	tdfb_fir_s16(&cd_opt, &src, in_nch, &snk_opt, out_nch, frames);
	opt_hash = emp_hash;
	opt_cnt = emp_count;

	zassert_equal(opt_cnt, ref_cnt, "s16 emphasis call count mismatch");
	zassert_equal(opt_hash, ref_hash, "s16 emphasis sample hash mismatch");
	zassert_mem_equal(dst_s16_opt, dst_s16_ref, total_out * sizeof(int16_t),
			  "s16 output mismatch in=%u out=%u nf=%d taps=%d",
			  in_nch, out_nch, num_filters, taps);
	for (i = 0; i < (size_t)num_filters; i++)
		zassert_equal(cd_opt.fir[i].rwi, cd_ref.fir[i].rwi, "s16 rwi mismatch");
}

ZTEST(audio_tdfb_simd, test_tdfb_s16_bit_exact)
{
	prng_state = 0x11112222U;
	verify_s16_case(2, 2, 4, 16, 0, 0, 0, 32, false, false, false);
	verify_s16_case(4, 2, 4, 32, -2, 36, 40, 24, false, true, false);
	verify_s16_case(4, 4, 8, 20, 1, 42, 38, 28, true, false, true);
	verify_s16_case(2, 4, 4, 12, -3, 44, 46, 16, true, true, false);
}

static void verify_s24_case(unsigned int in_nch, unsigned int out_nch, int num_filters,
			    int taps, int out_shift, size_t src_off_fr, size_t dst_off_fr,
			    size_t frames, bool dir_upd, bool extreme, bool bypass)
{
	struct cir_buf_source src;
	struct cir_buf_sink snk_ref, snk_opt;
	size_t total_in = MAX_BUF_FRAMES * in_nch;
	size_t total_out = MAX_BUF_FRAMES * out_nch;
	uint32_t ref_hash, ref_cnt, opt_hash, opt_cnt;
	size_t i;

	setup_tdfb_pair(num_filters, taps, out_shift, in_nch, out_nch, dir_upd, bypass);
	for (i = 0; i < total_in; i++) {
		if (extreme) {
			static const int32_t c[4] = { -8388608, 8388607, -1, 1 };

			src_s32[i] = c[i & 3];
		} else {
			src_s32[i] = ((int32_t)next_u32()) >> 8;
		}
	}
	memset(dst_s32_ref, 0x5a, total_out * sizeof(int32_t));
	memset(dst_s32_opt, 0x5a, total_out * sizeof(int32_t));

	src.buf_start = src_s32;
	src.buf_end = src_s32 + total_in;
	src.ptr = src_s32 + src_off_fr * in_nch;

	snk_ref.buf_start = dst_s32_ref;
	snk_ref.buf_end = dst_s32_ref + total_out;
	snk_ref.ptr = dst_s32_ref + dst_off_fr * out_nch;

	snk_opt.buf_start = dst_s32_opt;
	snk_opt.buf_end = dst_s32_opt + total_out;
	snk_opt.ptr = dst_s32_opt + dst_off_fr * out_nch;

	emp_hash = 2166136261U;
	emp_count = 0;
	ref_tdfb_fir_s24(&cd_ref, &src, in_nch, &snk_ref, out_nch, frames);
	ref_hash = emp_hash;
	ref_cnt = emp_count;

	emp_hash = 2166136261U;
	emp_count = 0;
	tdfb_fir_s24(&cd_opt, &src, in_nch, &snk_opt, out_nch, frames);
	opt_hash = emp_hash;
	opt_cnt = emp_count;

	zassert_equal(opt_cnt, ref_cnt, "s24 emphasis call count mismatch");
	zassert_equal(opt_hash, ref_hash, "s24 emphasis sample hash mismatch");
	zassert_mem_equal(dst_s32_opt, dst_s32_ref, total_out * sizeof(int32_t),
			  "s24 output mismatch in=%u out=%u nf=%d taps=%d",
			  in_nch, out_nch, num_filters, taps);
}

ZTEST(audio_tdfb_simd, test_tdfb_s24_bit_exact)
{
	prng_state = 0x33334444U;
	verify_s24_case(2, 2, 4, 16, 0, 0, 0, 32, false, false, false);
	verify_s24_case(4, 2, 4, 32, -2, 36, 40, 24, false, true, false);
	verify_s24_case(4, 4, 8, 20, 1, 42, 38, 28, true, false, true);
	verify_s24_case(2, 4, 4, 12, -3, 44, 46, 16, true, true, false);
}

static void verify_s32_case(unsigned int in_nch, unsigned int out_nch, int num_filters,
			    int taps, int out_shift, size_t src_off_fr, size_t dst_off_fr,
			    size_t frames, bool dir_upd, bool extreme, bool bypass)
{
	struct cir_buf_source src;
	struct cir_buf_sink snk_ref, snk_opt;
	size_t total_in = MAX_BUF_FRAMES * in_nch;
	size_t total_out = MAX_BUF_FRAMES * out_nch;
	uint32_t ref_hash, ref_cnt, opt_hash, opt_cnt;
	size_t i;

	setup_tdfb_pair(num_filters, taps, out_shift, in_nch, out_nch, dir_upd, bypass);
	for (i = 0; i < total_in; i++) {
		if (extreme) {
			static const int32_t c[4] = { INT32_MIN, INT32_MAX, -1, 1 };

			src_s32[i] = c[i & 3];
		} else {
			src_s32[i] = (int32_t)next_u32();
		}
	}
	memset(dst_s32_ref, 0x5a, total_out * sizeof(int32_t));
	memset(dst_s32_opt, 0x5a, total_out * sizeof(int32_t));

	src.buf_start = src_s32;
	src.buf_end = src_s32 + total_in;
	src.ptr = src_s32 + src_off_fr * in_nch;

	snk_ref.buf_start = dst_s32_ref;
	snk_ref.buf_end = dst_s32_ref + total_out;
	snk_ref.ptr = dst_s32_ref + dst_off_fr * out_nch;

	snk_opt.buf_start = dst_s32_opt;
	snk_opt.buf_end = dst_s32_opt + total_out;
	snk_opt.ptr = dst_s32_opt + dst_off_fr * out_nch;

	emp_hash = 2166136261U;
	emp_count = 0;
	ref_tdfb_fir_s32(&cd_ref, &src, in_nch, &snk_ref, out_nch, frames);
	ref_hash = emp_hash;
	ref_cnt = emp_count;

	emp_hash = 2166136261U;
	emp_count = 0;
	tdfb_fir_s32(&cd_opt, &src, in_nch, &snk_opt, out_nch, frames);
	opt_hash = emp_hash;
	opt_cnt = emp_count;

	zassert_equal(opt_cnt, ref_cnt, "s32 emphasis call count mismatch");
	zassert_equal(opt_hash, ref_hash, "s32 emphasis sample hash mismatch");
	zassert_mem_equal(dst_s32_opt, dst_s32_ref, total_out * sizeof(int32_t),
			  "s32 output mismatch in=%u out=%u nf=%d taps=%d",
			  in_nch, out_nch, num_filters, taps);
}

ZTEST(audio_tdfb_simd, test_tdfb_s32_bit_exact)
{
	prng_state = 0x55556666U;
	verify_s32_case(2, 2, 4, 16, 0, 0, 0, 32, false, false, false);
	verify_s32_case(4, 2, 4, 32, -2, 36, 40, 24, false, true, false);
	verify_s32_case(4, 4, 8, 20, 1, 42, 38, 28, true, false, true);
	verify_s32_case(2, 4, 4, 12, -3, 44, 46, 16, true, true, false);
}

#if TDFB_ARM || TDFB_RISCV
/*
 * Verify odd frame counts (including frames == 1 and odd wrap boundaries) on
 * ARM/RISC-V backends against ref_tdfb_fir_s*() run on frames + 1 even frames
 * from an even-aligned ring offset (causal FIR output for frames 0..N-1 is
 * independent of frame N). Also checks guard bytes immediately after frame N.
 */
ZTEST(audio_tdfb_simd, test_tdfb_odd_frames)
{
	static const size_t odd_counts[] = { 1, 3, 17 };
	const unsigned int in_nch = 2;
	const unsigned int out_nch = 2;
	const int num_filters = 4;
	const int taps = 16;
	const size_t total_in = MAX_BUF_FRAMES * in_nch;
	const size_t total_out = MAX_BUF_FRAMES * out_nch;
	size_t ci, f, i;

	prng_state = 0x77778888U;

	for (ci = 0; ci < ARRAY_SIZE(odd_counts); ci++) {
		size_t frames = odd_counts[ci];
		size_t src_off_fr = MAX_BUF_FRAMES - 1; /* f = 1 before wrap -> odd rwi */
		size_t dst_off_fr = MAX_BUF_FRAMES - 3;
		struct cir_buf_source src_ref, src_opt;
		struct cir_buf_sink snk_ref, snk_opt;

		/* --- S16 --- */
		setup_tdfb_pair(num_filters, taps, 0, in_nch, out_nch, true, false);
		for (i = 0; i < total_in; i++)
			src_s16[i] = (int16_t)next_u32();
		memset(dst_s16_ref, 0x5a, total_out * sizeof(int16_t));
		memset(dst_s16_opt, 0x5a, total_out * sizeof(int16_t));

		/* Even-offset linearized ref copy for frames + 1 */
		{
			static int16_t ref_in_s16[MAX_BUF_FRAMES * MAX_CHANNELS];

			for (f = 0; f < frames + 1; f++) {
				size_t sidx = ((src_off_fr + f) % MAX_BUF_FRAMES) * in_nch;

				for (i = 0; i < in_nch; i++)
					ref_in_s16[f * in_nch + i] = src_s16[sidx + i];
			}
			src_ref.buf_start = ref_in_s16;
			src_ref.buf_end = ref_in_s16 + total_in;
			src_ref.ptr = ref_in_s16;
			snk_ref.buf_start = dst_s16_ref;
			snk_ref.buf_end = dst_s16_ref + total_out;
			snk_ref.ptr = dst_s16_ref;
			ref_tdfb_fir_s16(&cd_ref, &src_ref, in_nch, &snk_ref, out_nch, frames + 1);
		}

		src_opt.buf_start = src_s16;
		src_opt.buf_end = src_s16 + total_in;
		src_opt.ptr = src_s16 + src_off_fr * in_nch;
		snk_opt.buf_start = dst_s16_opt;
		snk_opt.buf_end = dst_s16_opt + total_out;
		snk_opt.ptr = dst_s16_opt + dst_off_fr * out_nch;
		tdfb_fir_s16(&cd_opt, &src_opt, in_nch, &snk_opt, out_nch, frames);

		for (f = 0; f < frames; f++) {
			size_t didx = ((dst_off_fr + f) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s16_opt[didx + i], dst_s16_ref[f * out_nch + i],
					      "odd s16 fr=%zu idx=%zu ch=%zu mismatch",
					      frames, f, i);
		}
		{
			size_t gidx = ((dst_off_fr + frames) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s16_opt[gidx + i], (int16_t)0x5a5a,
					      "odd s16 fr=%zu overwrote guard", frames);
		}

		/* --- S24 --- */
		setup_tdfb_pair(num_filters, taps, 0, in_nch, out_nch, true, false);
		for (i = 0; i < total_in; i++)
			src_s32[i] = ((int32_t)next_u32()) >> 8;
		memset(dst_s32_ref, 0x5a, total_out * sizeof(int32_t));
		memset(dst_s32_opt, 0x5a, total_out * sizeof(int32_t));

		{
			static int32_t ref_in_s32[MAX_BUF_FRAMES * MAX_CHANNELS];

			for (f = 0; f < frames + 1; f++) {
				size_t sidx = ((src_off_fr + f) % MAX_BUF_FRAMES) * in_nch;

				for (i = 0; i < in_nch; i++)
					ref_in_s32[f * in_nch + i] = src_s32[sidx + i];
			}
			src_ref.buf_start = ref_in_s32;
			src_ref.buf_end = ref_in_s32 + total_in;
			src_ref.ptr = ref_in_s32;
			snk_ref.buf_start = dst_s32_ref;
			snk_ref.buf_end = dst_s32_ref + total_out;
			snk_ref.ptr = dst_s32_ref;
			ref_tdfb_fir_s24(&cd_ref, &src_ref, in_nch, &snk_ref, out_nch, frames + 1);
		}

		src_opt.buf_start = src_s32;
		src_opt.buf_end = src_s32 + total_in;
		src_opt.ptr = src_s32 + src_off_fr * in_nch;
		snk_opt.buf_start = dst_s32_opt;
		snk_opt.buf_end = dst_s32_opt + total_out;
		snk_opt.ptr = dst_s32_opt + dst_off_fr * out_nch;
		tdfb_fir_s24(&cd_opt, &src_opt, in_nch, &snk_opt, out_nch, frames);

		for (f = 0; f < frames; f++) {
			size_t didx = ((dst_off_fr + f) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s32_opt[didx + i], dst_s32_ref[f * out_nch + i],
					      "odd s24 fr=%zu idx=%zu ch=%zu mismatch",
					      frames, f, i);
		}
		{
			size_t gidx = ((dst_off_fr + frames) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s32_opt[gidx + i], (int32_t)0x5a5a5a5a,
					      "odd s24 fr=%zu overwrote guard", frames);
		}

		/* --- S32 --- */
		setup_tdfb_pair(num_filters, taps, 0, in_nch, out_nch, true, false);
		for (i = 0; i < total_in; i++)
			src_s32[i] = (int32_t)next_u32();
		memset(dst_s32_ref, 0x5a, total_out * sizeof(int32_t));
		memset(dst_s32_opt, 0x5a, total_out * sizeof(int32_t));

		{
			static int32_t ref_in_s32[MAX_BUF_FRAMES * MAX_CHANNELS];

			for (f = 0; f < frames + 1; f++) {
				size_t sidx = ((src_off_fr + f) % MAX_BUF_FRAMES) * in_nch;

				for (i = 0; i < in_nch; i++)
					ref_in_s32[f * in_nch + i] = src_s32[sidx + i];
			}
			src_ref.buf_start = ref_in_s32;
			src_ref.buf_end = ref_in_s32 + total_in;
			src_ref.ptr = ref_in_s32;
			snk_ref.buf_start = dst_s32_ref;
			snk_ref.buf_end = dst_s32_ref + total_out;
			snk_ref.ptr = dst_s32_ref;
			ref_tdfb_fir_s32(&cd_ref, &src_ref, in_nch, &snk_ref, out_nch, frames + 1);
		}

		src_opt.buf_start = src_s32;
		src_opt.buf_end = src_s32 + total_in;
		src_opt.ptr = src_s32 + src_off_fr * in_nch;
		snk_opt.buf_start = dst_s32_opt;
		snk_opt.buf_end = dst_s32_opt + total_out;
		snk_opt.ptr = dst_s32_opt + dst_off_fr * out_nch;
		tdfb_fir_s32(&cd_opt, &src_opt, in_nch, &snk_opt, out_nch, frames);

		for (f = 0; f < frames; f++) {
			size_t didx = ((dst_off_fr + f) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s32_opt[didx + i], dst_s32_ref[f * out_nch + i],
					      "odd s32 fr=%zu idx=%zu ch=%zu mismatch",
					      frames, f, i);
		}
		{
			size_t gidx = ((dst_off_fr + frames) % MAX_BUF_FRAMES) * out_nch;

			for (i = 0; i < out_nch; i++)
				zassert_equal(dst_s32_opt[gidx + i], (int32_t)0x5a5a5a5a,
					      "odd s32 fr=%zu overwrote guard", frames);
		}
	}
}
#endif

ZTEST_SUITE(audio_tdfb_simd, NULL, NULL, NULL, NULL, NULL);
