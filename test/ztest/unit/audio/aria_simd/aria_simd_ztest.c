// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <stdint.h>
#include <string.h>
#include <sof/common.h>
#include <sof/audio/format.h>
#include "aria.h"
#include "ref_kernel.h"

const int32_t sof_aria_index_tab[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
	0, 1, 2, 3
};

#define MAX_RING_SAMPLES	512
#define GUARD_WORDS		8
#define GUARD_S32		((int32_t)0x5a5aa5a5)

static uint32_t rng_state;

static uint32_t next_u32(void)
{
	rng_state = rng_state * 1664525U + 1013904223U;
	return rng_state;
}

static int32_t gen_s24(size_t idx, int amplitude_shift)
{
	static const int32_t corners[] = {
		0, 1, -1, INT24_MAXVALUE, INT24_MINVALUE,
		0x55800000, (int32_t)0xaa7fffff,
		0x00400000, -0x00400000, 0x00100000, -0x00100000
	};

	if (amplitude_shift == 0 && idx < ARRAY_SIZE(corners))
		return corners[idx];

	int32_t v = ((int32_t)next_u32()) >> (8 + amplitude_shift);
	uint32_t dirty = (next_u32() & 0xff000000U);

	return (int32_t)(dirty | ((uint32_t)v & 0x00ffffffU));
}

ZTEST(aria_simd, test_aria_calc_gain_bit_exact)
{
	static const size_t ch_list[] = { 1, 2, 3, 4, 6, 8 };
	static const size_t frame_list[] = { 1, 3, 7, 16, 48 };
	static int32_t src_buf[MAX_RING_SAMPLES];
	size_t ci, fi, i;
	uint32_t att;
	int amp;

	rng_state = 0x13572468U;

	for (att = 0; att <= ARIA_MAX_ATT; att++) {
		for (ci = 0; ci < ARRAY_SIZE(ch_list); ci++) {
			size_t ch = ch_list[ci];

			for (fi = 0; fi < ARRAY_SIZE(frame_list); fi++) {
				size_t frames = frame_list[fi];
				size_t ring_len = frames * ch + 13 * ch;

				for (amp = 0; amp <= 4; amp += 2) {
					struct aria_data cd_ref, cd_opt;
					struct cir_buf_source src;
					size_t gidx = (att + ci + fi) % ARIA_MAX_GAIN_STATES;

					memset(&cd_ref, 0, sizeof(cd_ref));
					memset(&cd_opt, 0, sizeof(cd_opt));
					cd_ref.att = att;
					cd_ref.chan_cnt = ch;
					cd_opt.att = att;
					cd_opt.chan_cnt = ch;

					for (i = 0; i < ring_len; i++)
						src_buf[i] = gen_s24(i, amp);

					src.buf_start = src_buf;
					src.buf_end = src_buf + ring_len;
					src.ptr = src_buf + ((fi * 7 + ci * 3) % ring_len);

					ref_aria_algo_calc_gain(&cd_ref, gidx, &src, frames);
					aria_algo_calc_gain(&cd_opt, gidx, &src, frames);

					zassert_equal(cd_opt.gains[gidx], cd_ref.gains[gidx],
						      "calc_gain att=%u ch=%zu fr=%zu amp=%d: opt=0x%x ref=0x%x",
						      att, ch, frames, amp,
						      cd_opt.gains[gidx], cd_ref.gains[gidx]);
				}
			}
		}
	}
}

ZTEST(aria_simd, test_aria_get_data_bit_exact)
{
	static const size_t ch_list[] = { 1, 2, 3, 4, 6, 8 };
	static const size_t frame_list[] = { 1, 3, 7, 16, 48 };
	static int32_t data_buf[MAX_RING_SAMPLES];
	static int32_t out_ref[MAX_RING_SAMPLES + 2 * GUARD_WORDS];
	static int32_t out_opt[MAX_RING_SAMPLES + 2 * GUARD_WORDS];
	size_t ci, fi, step_idx, i;
	uint32_t att;

	rng_state = 0x24681357U;

	for (att = 0; att <= ARIA_MAX_ATT; att++) {
		for (ci = 0; ci < ARRAY_SIZE(ch_list); ci++) {
			size_t ch = ch_list[ci];

			for (fi = 0; fi < ARRAY_SIZE(frame_list); fi++) {
				size_t frames = frame_list[fi];
				size_t ring_frames = frames + 5;
				size_t ring_len = ring_frames * ch;
				struct processing_module mod_ref, mod_opt;
				struct aria_data cd_ref, cd_opt;
				aria_get_data_func fn_ref, fn_opt;

				memset(&mod_ref, 0, sizeof(mod_ref));
				memset(&mod_opt, 0, sizeof(mod_opt));
				memset(&cd_ref, 0, sizeof(cd_ref));
				memset(&cd_opt, 0, sizeof(cd_opt));

				cd_ref.att = att;
				cd_ref.chan_cnt = ch;
				cd_ref.buff_size = ring_len;
				cd_ref.data_addr = data_buf;
				cd_ref.data_end = data_buf + ring_len;
				cd_ref.data_ptr = data_buf + ((fi * 2 + 1) % ring_frames) * ch;
				cd_ref.gain_state = (att + ci) % ARIA_MAX_GAIN_STATES;

				for (i = 0; i < ARIA_MAX_GAIN_STATES; i++) {
					uint32_t max_g = (uint32_t)((1ULL << (32 - att - 1)) - 1);

					cd_ref.gains[i] = (int32_t)(next_u32() % (max_g + 1U));
				}

				cd_opt = cd_ref;
				mod_ref.priv.private = &cd_ref;
				mod_opt.priv.private = &cd_opt;

				fn_ref = ref_aria_algo_get_data_func(&mod_ref);
				fn_opt = aria_algo_get_data_func(&mod_opt);
				zassert_not_null(fn_ref);
				zassert_not_null(fn_opt);

				/* Run 3 consecutive blocks with gain transitions & ring wraps */
				for (step_idx = 0; step_idx < 3; step_idx++) {
					struct cir_buf_sink snk_ref, snk_opt;
					size_t out_off = ((step_idx * 3 + 2) % ring_frames) * ch;

					for (i = 0; i < ring_len; i++)
						data_buf[i] = gen_s24(i + step_idx * 3,
								      (int)(step_idx & 1));
					for (i = 0; i < ARRAY_SIZE(out_ref); i++) {
						out_ref[i] = GUARD_S32;
						out_opt[i] = GUARD_S32;
					}

					snk_ref.buf_start = out_ref + GUARD_WORDS;
					snk_ref.buf_end = out_ref + GUARD_WORDS + ring_len;
					snk_ref.ptr = out_ref + GUARD_WORDS + out_off;

					snk_opt.buf_start = out_opt + GUARD_WORDS;
					snk_opt.buf_end = out_opt + GUARD_WORDS + ring_len;
					snk_opt.ptr = out_opt + GUARD_WORDS + out_off;

					fn_ref(&mod_ref, &snk_ref, frames);
					fn_opt(&mod_opt, &snk_opt, frames);

					zassert_equal(cd_opt.gain_state, cd_ref.gain_state);
					for (i = 0; i < ARRAY_SIZE(out_ref); i++)
						zassert_equal(out_opt[i], out_ref[i],
							      "get_data att=%u ch=%zu fr=%zu blk=%zu idx=%zu: opt=0x%x ref=0x%x",
							      att, ch, frames, step_idx, i,
							      out_opt[i], out_ref[i]);

					/* Refresh next gain state to exercise ramp changes */
					{
						size_t gidx = sof_aria_index_tab[cd_ref.gain_state];
						uint32_t max_g =
							(uint32_t)((1ULL << (32 - att - 1)) - 1);
						int32_t ng = (int32_t)(next_u32() % (max_g + 1U));

						cd_ref.gains[gidx] = ng;
						cd_opt.gains[gidx] = ng;
					}
				}
			}
		}
	}
}

ZTEST_SUITE(aria_simd, NULL, NULL, NULL, NULL, NULL);
