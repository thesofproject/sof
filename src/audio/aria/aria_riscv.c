// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include "aria.h"

#if SOF_USE_RISCV_SIMD(ARIA)

extern const int32_t sof_aria_index_tab[];

static inline int32_t aria_rv_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

static inline int32_t aria_rv_abs_s24(int32_t x)
{
	int32_t s = aria_rv_sext24(x);
	int32_t m = s >> 31;

	return (s ^ m) - m;
}

static inline int32_t aria_rv_sat_s24(int32_t x)
{
	if (__builtin_expect(x >= INT24_MINVALUE && x <= INT24_MAXVALUE, 1))
		return x;
	return (x > INT24_MAXVALUE) ? INT24_MAXVALUE : INT24_MINVALUE;
}

static inline int32_t aria_rv_scale_s24(int32_t x, int32_t gain, int shift, int64_t rnd)
{
	int64_t prod = ((int64_t)aria_rv_sext24(x) * gain + rnd) >> shift;

	return aria_rv_sat_s24((int32_t)prod);
}

void aria_algo_calc_gain(struct aria_data *cd, size_t gain_idx,
			 struct cir_buf_source *source, size_t frames)
{
	int32_t max_data = 0;
	uint32_t att = cd->att;
	int64_t gain = (1ULL << (att + 32)) - 1;
	size_t samples = frames * cd->chan_cnt;
	const int32_t *src = source->ptr;
	size_t i, n;

	while (samples) {
		int32_t m0 = max_data;
		int32_t m1 = 0;

		n = cir_buf_samples_without_wrap_s32(src, source->buf_end);
		n = MIN(samples, n);
		i = 0;
		for (; i + 4 <= n; i += 4) {
			int32_t a0 = aria_rv_abs_s24(src[i + 0]);
			int32_t a1 = aria_rv_abs_s24(src[i + 1]);
			int32_t a2 = aria_rv_abs_s24(src[i + 2]);
			int32_t a3 = aria_rv_abs_s24(src[i + 3]);

			if (a0 > m0)
				m0 = a0;
			if (a1 > m1)
				m1 = a1;
			if (a2 > m0)
				m0 = a2;
			if (a3 > m1)
				m1 = a3;
		}
		max_data = MAX(m0, m1);
		for (; i < n; i++) {
			int32_t a = aria_rv_abs_s24(src[i]);

			if (a > max_data)
				max_data = a;
		}

		src = source_cir_buf_wrap(src + n, source->buf_start, source->buf_end);
		samples -= n;
	}

	if (max_data > (0x007fffff >> att))
		gain = (0x007fffffULL << 32) / max_data;

	cd->gains[gain_idx] = (int32_t)(gain >> (att + 1));
}

static void aria_algo_get_data(struct processing_module *mod,
			       struct cir_buf_sink *sink, size_t frames)
{
	struct aria_data *cd = module_get_private_data(mod);
	int32_t step;
	int32_t gain_state_add_2 = cd->gain_state + 2;
	int32_t gain_state_add_3 = cd->gain_state + 3;
	int32_t gain_begin = cd->gains[sof_aria_index_tab[gain_state_add_2]];
	int32_t gain_end = cd->gains[sof_aria_index_tab[gain_state_add_3]];
	size_t m, n, i;
	unsigned int ch;
	int idx;
	size_t samples = frames * cd->chan_cnt;
	int32_t *out = sink->ptr;
	const int32_t *in = cd->data_ptr;
	int32_t gain;
	const unsigned int ch_n = cd->chan_cnt;
	const int shift = 31 - cd->att;
	const int64_t rnd = 1LL << (shift - 1);

	for (idx = 1; idx < ARIA_MAX_GAIN_STATES - 1; idx++) {
		if (cd->gains[sof_aria_index_tab[gain_state_add_2 + idx]] < gain_begin)
			gain_begin = cd->gains[sof_aria_index_tab[gain_state_add_2 + idx]];
		if (cd->gains[sof_aria_index_tab[gain_state_add_3 + idx]] < gain_end)
			gain_end = cd->gains[sof_aria_index_tab[gain_state_add_3 + idx]];
	}
	step = (gain_end - gain_begin) / (int32_t)frames;
	gain = gain_begin;

	while (samples) {
		m = cir_buf_samples_without_wrap_s32(out, sink->buf_end);
		n = MIN(m, samples);
		m = cir_buf_samples_without_wrap_s32(in, cd->data_end);
		n = MIN(m, n);
		i = 0;

		if (ch_n == 1) {
			for (; i + 4 <= n; i += 4) {
				out[i + 0] = aria_rv_scale_s24(in[i + 0], gain, shift, rnd);
				gain += step;
				out[i + 1] = aria_rv_scale_s24(in[i + 1], gain, shift, rnd);
				gain += step;
				out[i + 2] = aria_rv_scale_s24(in[i + 2], gain, shift, rnd);
				gain += step;
				out[i + 3] = aria_rv_scale_s24(in[i + 3], gain, shift, rnd);
				gain += step;
			}
			for (; i < n; i++) {
				out[i] = aria_rv_scale_s24(in[i], gain, shift, rnd);
				gain += step;
			}
		} else if (ch_n == 2) {
			for (; i + 4 <= n; i += 4) {
				int32_t g1 = gain + step;

				out[i + 0] = aria_rv_scale_s24(in[i + 0], gain, shift, rnd);
				out[i + 1] = aria_rv_scale_s24(in[i + 1], gain, shift, rnd);
				out[i + 2] = aria_rv_scale_s24(in[i + 2], g1, shift, rnd);
				out[i + 3] = aria_rv_scale_s24(in[i + 3], g1, shift, rnd);
				gain = g1 + step;
			}
			for (; i < n; i += 2) {
				out[i + 0] = aria_rv_scale_s24(in[i + 0], gain, shift, rnd);
				out[i + 1] = aria_rv_scale_s24(in[i + 1], gain, shift, rnd);
				gain += step;
			}
		} else if (ch_n == 4) {
			for (; i < n; i += 4) {
				out[i + 0] = aria_rv_scale_s24(in[i + 0], gain, shift, rnd);
				out[i + 1] = aria_rv_scale_s24(in[i + 1], gain, shift, rnd);
				out[i + 2] = aria_rv_scale_s24(in[i + 2], gain, shift, rnd);
				out[i + 3] = aria_rv_scale_s24(in[i + 3], gain, shift, rnd);
				gain += step;
			}
		} else {
			for (; i < n; i += ch_n) {
				for (ch = 0; ch < ch_n; ch++)
					out[i + ch] = aria_rv_scale_s24(in[i + ch], gain,
									shift, rnd);
				gain += step;
			}
		}

		samples -= n;
		in = source_cir_buf_wrap(in + n, cd->data_addr, cd->data_end);
		out = cir_buf_wrap(out + n, sink->buf_start, sink->buf_end);
	}
	cd->gain_state = sof_aria_index_tab[cd->gain_state + 1];
}

aria_get_data_func aria_algo_get_data_func(struct processing_module *mod)
{
	(void)mod;
	return aria_algo_get_data;
}

#endif /* SOF_USE_RISCV_SIMD(ARIA) */
