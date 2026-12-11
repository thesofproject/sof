// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include "aria.h"

#if SOF_USE_ARM_SIMD(ARIA)

#include <sof/audio/arm_simd.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

extern const int32_t sof_aria_index_tab[];

static inline int32_t aria_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

static inline int32_t aria_abs_s24(int32_t x)
{
	int32_t s = aria_sext24(x);
	int32_t m = s >> 31;

	return (s ^ m) - m;
}

static inline int32_t aria_scale_s24(int32_t x, int32_t gain, int shift, int64_t rnd)
{
	int64_t prod = ((int64_t)aria_sext24(x) * gain + rnd) >> shift;

	return arm_sat_s24((int32_t)prod);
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
		n = cir_buf_samples_without_wrap_s32(src, source->buf_end);
		n = MIN(samples, n);
		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		int32x4_t vmax0 = vdupq_n_s32(max_data);
		int32x4_t vmax1 = vdupq_n_s32(0);

		for (; i + 8 <= n; i += 8) {
			int32x4_t v0 = vshrq_n_s32(vshlq_n_s32(vld1q_s32(src + i), 8), 8);
			int32x4_t v1 = vshrq_n_s32(vshlq_n_s32(vld1q_s32(src + i + 4), 8), 8);

			vmax0 = vmaxq_s32(vmax0, vabsq_s32(v0));
			vmax1 = vmaxq_s32(vmax1, vabsq_s32(v1));
		}
		vmax0 = vmaxq_s32(vmax0, vmax1);
		if (i + 4 <= n) {
			int32x4_t v0 = vshrq_n_s32(vshlq_n_s32(vld1q_s32(src + i), 8), 8);

			vmax0 = vmaxq_s32(vmax0, vabsq_s32(v0));
			i += 4;
		}
#if defined(__aarch64__)
		max_data = vmaxvq_s32(vmax0);
#else
		{
			int32_t tmp[4];

			vst1q_s32(tmp, vmax0);
			max_data = MAX(MAX(tmp[0], tmp[1]), MAX(tmp[2], tmp[3]));
		}
#endif
#else
		{
			int32_t m0 = max_data;
			int32_t m1 = 0;

			for (; i + 4 <= n; i += 4) {
				int32_t a0 = aria_abs_s24(src[i + 0]);
				int32_t a1 = aria_abs_s24(src[i + 1]);
				int32_t a2 = aria_abs_s24(src[i + 2]);
				int32_t a3 = aria_abs_s24(src[i + 3]);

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
		}
#endif
		for (; i < n; i++) {
			int32_t a = aria_abs_s24(src[i]);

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

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline int32x4_t aria_neon_scale4(int32x4_t vx_raw, int32x4_t vg,
					 int64x2_t vneg_shift,
					 int32x4_t vmin24, int32x4_t vmax24)
{
	int32x4_t vx = vshrq_n_s32(vshlq_n_s32(vx_raw, 8), 8);
	int64x2_t pl = vrshlq_s64(vmull_s32(vget_low_s32(vx), vget_low_s32(vg)), vneg_shift);
	int64x2_t ph = vrshlq_s64(vmull_s32(vget_high_s32(vx), vget_high_s32(vg)), vneg_shift);
	int32x4_t res = vcombine_s32(vqmovn_s64(pl), vqmovn_s64(ph));

	return vminq_s32(vmaxq_s32(res, vmin24), vmax24);
}
#endif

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
#if defined(__ARM_NEON) || defined(__aarch64__)
	const int64x2_t vneg_shift = vdupq_n_s64(-(int64_t)shift);
	const int32x4_t vmin24 = vdupq_n_s32(INT24_MINVALUE);
	const int32x4_t vmax24 = vdupq_n_s32(INT24_MAXVALUE);
#endif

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
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int32_t g_arr[4] = {
					gain,
					(int32_t)((uint32_t)gain + (uint32_t)step),
					(int32_t)((uint32_t)gain + 2U * (uint32_t)step),
					(int32_t)((uint32_t)gain + 3U * (uint32_t)step)
				};
				int32x4_t vg = vld1q_s32(g_arr);

				vst1q_s32(out + i, aria_neon_scale4(vld1q_s32(in + i), vg,
								    vneg_shift, vmin24, vmax24));
				gain = (int32_t)((uint32_t)gain + 4U * (uint32_t)step);
			}
#else
			for (; i + 4 <= n; i += 4) {
				out[i + 0] = aria_scale_s24(in[i + 0], gain, shift, rnd);
				gain += step;
				out[i + 1] = aria_scale_s24(in[i + 1], gain, shift, rnd);
				gain += step;
				out[i + 2] = aria_scale_s24(in[i + 2], gain, shift, rnd);
				gain += step;
				out[i + 3] = aria_scale_s24(in[i + 3], gain, shift, rnd);
				gain += step;
			}
#endif
			for (; i < n; i++) {
				out[i] = aria_scale_s24(in[i], gain, shift, rnd);
				gain += step;
			}
		} else if (ch_n == 2) {
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int32_t g1 = (int32_t)((uint32_t)gain + (uint32_t)step);
				int32_t g_arr[4] = { gain, gain, g1, g1 };
				int32x4_t vg = vld1q_s32(g_arr);

				vst1q_s32(out + i, aria_neon_scale4(vld1q_s32(in + i), vg,
								    vneg_shift, vmin24, vmax24));
				gain = (int32_t)((uint32_t)gain + 2U * (uint32_t)step);
			}
#endif
			for (; i < n; i += 2) {
				out[i + 0] = aria_scale_s24(in[i + 0], gain, shift, rnd);
				out[i + 1] = aria_scale_s24(in[i + 1], gain, shift, rnd);
				gain += step;
			}
		} else {
			for (; i < n; i += ch_n) {
				ch = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
				if (ch_n >= 4) {
					int32x4_t vg = vdupq_n_s32(gain);

					for (; ch + 4 <= ch_n; ch += 4)
						vst1q_s32(out + i + ch,
							  aria_neon_scale4(vld1q_s32(in + i + ch),
									   vg, vneg_shift,
									   vmin24, vmax24));
				}
#endif
				for (; ch < ch_n; ch++)
					out[i + ch] = aria_scale_s24(in[i + ch], gain, shift, rnd);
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

#endif /* SOF_USE_ARM_SIMD(ARIA) */
