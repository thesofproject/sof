// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/common.h>
#include <sof/audio/audio_stream.h>
#include <user/fir.h>
#include <stdint.h>
#include <string.h>

#include "tdfb.h"
#include "tdfb_comp.h"

#if TDFB_ARM

#include <sof/math/fir_generic.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define TDFB_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define TDFB_ARM_DSP 1
#endif

static inline int32_t tdfb_sat_s32(int64_t v)
{
	if (__builtin_expect(v >= (int64_t)INT32_MIN && v <= (int64_t)INT32_MAX, 1))
		return (int32_t)v;
	return (v > (int64_t)INT32_MAX) ? INT32_MAX : INT32_MIN;
}

static inline int16_t tdfb_sat_s16(int32_t v)
{
#if defined(TDFB_ARM_DSP)
	return arm_sat_s16(v);
#else
	if (__builtin_expect(((uint32_t)v + 32768U) <= 65535U, 1))
		return (int16_t)v;
	return (v > INT16_MAX) ? INT16_MAX : INT16_MIN;
#endif
}

static inline int32_t tdfb_sat_s24(int32_t v)
{
#if defined(TDFB_ARM_DSP)
	return arm_sat_s24(v);
#else
	if (__builtin_expect(((uint32_t)v + 0x800000U) <= 0xffffffU, 1))
		return v;
	return (v > 8388607) ? 8388607 : -8388608;
#endif
}

static inline int32_t tdfb_shl4_sat(int32_t v)
{
	if (__builtin_expect(((uint32_t)v + 0x08000000U) <= 0x0fffffffU, 1))
		return (int32_t)((uint32_t)v << 4);
	return (v > 0) ? INT32_MAX : INT32_MIN;
}

static inline int32_t tdfb_fir_32x16_1x(struct fir_state_32x16 *fir, int32_t x)
{
	const int length = fir->length;
	const int taps = fir->taps;
	const int shift = 15 + fir->out_shift;
	const int16_t *coef = fir->coef;
	int32_t *data = &fir->delay[fir->rwi];
	int64_t acc = 0;
	int n1, n2, i;

	if (!taps)
		return x;

	*data = x;
	n1 = fir->rwi + 1;
	fir->rwi++;
	if (fir->rwi >= length)
		fir->rwi = 0;

	n1 = MIN(n1, taps);
	n2 = taps - n1;

	for (i = 0; i < n1; i++)
		acc += (int64_t)(*coef++) * (*data--);

	data = &fir->delay[length - 1];
	for (i = 0; i < n2; i++)
		acc += (int64_t)(*coef++) * (*data--);

	return tdfb_sat_s32(acc >> shift);
}

static inline void tdfb_fir_32x16_2x(struct fir_state_32x16 *fir,
				     int32_t x0, int32_t x1,
				     int32_t *y0, int32_t *y1)
{
	const int length = fir->length;
	const int taps = fir->taps;
	const int shift = 15 + fir->out_shift;
	const int16_t *coef = fir->coef;
	int32_t *data = &fir->delay[fir->rwi];
	int64_t a0 = 0;
	int64_t a1 = 0;
	int32_t sample1 = x1;
	int n1, n2, i;

	if (!taps) {
		*y0 = x0;
		*y1 = x1;
		return;
	}

	if (__builtin_expect(fir->rwi + 1 >= length, 0)) {
		*y0 = tdfb_fir_32x16_1x(fir, x0);
		*y1 = tdfb_fir_32x16_1x(fir, x1);
		return;
	}

	data[0] = x0;
	data[1] = x1;

	n1 = fir->rwi + 1;
	fir->rwi += 2;
	if (fir->rwi >= length)
		fir->rwi -= length;

	n1 = MIN(n1, taps);
	n2 = taps - n1;

#if defined(TDFB_ARM_NEON)
	{
		int64x2_t acc0_lo = vdupq_n_s64(0);
		int64x2_t acc0_hi = vdupq_n_s64(0);
		int64x2_t acc1_lo = vdupq_n_s64(0);
		int64x2_t acc1_hi = vdupq_n_s64(0);
		int32x4_t vprev = vdupq_n_s32(sample1);

		/* Part 1: before circular wrap */
		for (i = 0; i + 4 <= n1; i += 4) {
			int32x4_t vc = vmovl_s16(vld1_s16(coef));
			int32x4_t vd = vld1q_s32(data - 3);
			int32x4_t d0 = vcombine_s32(vrev64_s32(vget_high_s32(vd)),
						    vrev64_s32(vget_low_s32(vd)));
			int32x4_t d1 = vextq_s32(vprev, d0, 3);

			acc0_lo = vmlal_s32(acc0_lo, vget_low_s32(vc), vget_low_s32(d0));
			acc0_hi = vmlal_high_s32(acc0_hi, vc, d0);
			acc1_lo = vmlal_s32(acc1_lo, vget_low_s32(vc), vget_low_s32(d1));
			acc1_hi = vmlal_high_s32(acc1_hi, vc, d1);

			vprev = vdupq_laneq_s32(d0, 3);
			coef += 4;
			data -= 4;
		}
		sample1 = vgetq_lane_s32(vprev, 0);
		for (; i < n1; i++) {
			int32_t c = *coef++;
			int32_t d = *data--;

			a1 += (int64_t)c * sample1;
			a0 += (int64_t)c * d;
			sample1 = d;
		}

		/* Part 2: wrapped delay tail */
		data = &fir->delay[length - 1];
		vprev = vdupq_n_s32(sample1);
		for (i = 0; i + 4 <= n2; i += 4) {
			int32x4_t vc = vmovl_s16(vld1_s16(coef));
			int32x4_t vd = vld1q_s32(data - 3);
			int32x4_t d0 = vcombine_s32(vrev64_s32(vget_high_s32(vd)),
						    vrev64_s32(vget_low_s32(vd)));
			int32x4_t d1 = vextq_s32(vprev, d0, 3);

			acc0_lo = vmlal_s32(acc0_lo, vget_low_s32(vc), vget_low_s32(d0));
			acc0_hi = vmlal_high_s32(acc0_hi, vc, d0);
			acc1_lo = vmlal_s32(acc1_lo, vget_low_s32(vc), vget_low_s32(d1));
			acc1_hi = vmlal_high_s32(acc1_hi, vc, d1);

			vprev = vdupq_laneq_s32(d0, 3);
			coef += 4;
			data -= 4;
		}
		sample1 = vgetq_lane_s32(vprev, 0);
		for (; i < n2; i++) {
			int32_t c = *coef++;
			int32_t d = *data--;

			a1 += (int64_t)c * sample1;
			a0 += (int64_t)c * d;
			sample1 = d;
		}

		a0 += vaddvq_s64(vaddq_s64(acc0_lo, acc0_hi));
		a1 += vaddvq_s64(vaddq_s64(acc1_lo, acc1_hi));
	}
#else
	/* Part 1: before circular wrap (4-tap unrolled native SMLAL) */
	for (i = 0; i + 4 <= n1; i += 4) {
		int32_t c0 = coef[0];
		int32_t c1 = coef[1];
		int32_t c2 = coef[2];
		int32_t c3 = coef[3];
		int32_t d0 = data[0];
		int32_t d1 = data[-1];
		int32_t d2 = data[-2];
		int32_t d3 = data[-3];

		a1 += (int64_t)c0 * sample1;
		a0 += (int64_t)c0 * d0;
		a1 += (int64_t)c1 * d0;
		a0 += (int64_t)c1 * d1;
		a1 += (int64_t)c2 * d1;
		a0 += (int64_t)c2 * d2;
		a1 += (int64_t)c3 * d2;
		a0 += (int64_t)c3 * d3;

		sample1 = d3;
		coef += 4;
		data -= 4;
	}
	for (; i < n1; i++) {
		int32_t c = *coef++;
		int32_t d = *data--;

		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;
	}

	/* Part 2: wrapped delay tail */
	data = &fir->delay[length - 1];
	for (i = 0; i + 4 <= n2; i += 4) {
		int32_t c0 = coef[0];
		int32_t c1 = coef[1];
		int32_t c2 = coef[2];
		int32_t c3 = coef[3];
		int32_t d0 = data[0];
		int32_t d1 = data[-1];
		int32_t d2 = data[-2];
		int32_t d3 = data[-3];

		a1 += (int64_t)c0 * sample1;
		a0 += (int64_t)c0 * d0;
		a1 += (int64_t)c1 * d0;
		a0 += (int64_t)c1 * d1;
		a1 += (int64_t)c2 * d1;
		a0 += (int64_t)c2 * d2;
		a1 += (int64_t)c3 * d2;
		a0 += (int64_t)c3 * d3;

		sample1 = d3;
		coef += 4;
		data -= 4;
	}
	for (; i < n2; i++) {
		int32_t c = *coef++;
		int32_t d = *data--;

		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;
	}
#endif

	*y0 = tdfb_sat_s32(a0 >> shift);
	*y1 = tdfb_sat_s32(a1 >> shift);
}

static inline void tdfb_core(struct tdfb_comp_data *cd,
			     unsigned int in_nch, unsigned int out_nch)
{
	const int num_filters = cd->config->num_filters;
	const int16_t *in_sel = cd->input_channel_select;
	const int16_t *out_mix = cd->output_channel_mix;
	const int32_t *in = cd->in;
	int32_t *out = cd->out;
	uint32_t ch_mask = (out_nch < 32U) ? ((1U << out_nch) - 1U) : ~0U;
	int i;

	memset(out, 0, 2U * out_nch * sizeof(int32_t));

	for (i = 0; i < num_filters; i++) {
		int is = in_sel[i];
		uint32_t om = (uint32_t)(uint16_t)out_mix[i] & ch_mask;
		int32_t y0, y1;

		tdfb_fir_32x16_2x(&cd->fir[i], in[is], in[is + (int)in_nch], &y0, &y1);
		y0 >>= 4;
		y1 >>= 4;
		while (om) {
			unsigned int k = (unsigned int)__builtin_ctz(om);

			out[k] += y0;
			out[k + out_nch] += y1;
			om &= om - 1U;
		}
	}
}

static inline void tdfb_core_1x(struct tdfb_comp_data *cd,
				unsigned int out_nch)
{
	const int num_filters = cd->config->num_filters;
	const int16_t *in_sel = cd->input_channel_select;
	const int16_t *out_mix = cd->output_channel_mix;
	const int32_t *in = cd->in;
	int32_t *out = cd->out;
	uint32_t ch_mask = (out_nch < 32U) ? ((1U << out_nch) - 1U) : ~0U;
	int i;

	memset(out, 0, out_nch * sizeof(int32_t));

	for (i = 0; i < num_filters; i++) {
		int is = in_sel[i];
		uint32_t om = (uint32_t)(uint16_t)out_mix[i] & ch_mask;
		int32_t y0 = tdfb_fir_32x16_1x(&cd->fir[i], in[is]) >> 4;

		while (om) {
			unsigned int k = (unsigned int)__builtin_ctz(om);

			out[k] += y0;
			om &= om - 1U;
		}
	}
}

#if CONFIG_FORMAT_S16LE
void tdfb_fir_s16(struct tdfb_comp_data *cd, struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames)
{
	const int16_t *x = source->ptr;
	int16_t *y = sink->ptr;
	unsigned int in_cnt = 2U * in_nch;
	unsigned int out_cnt = 2U * out_nch;
	size_t remaining_frames = frames;
	unsigned int emp_ch = 0;
	bool dir_upd = cd->direction_updates;

	while (remaining_frames) {
		size_t fmax = circ_buf_frames_without_wrap(x, source->buf_end,
							   sizeof(int16_t), in_nch);
		size_t f = MIN(remaining_frames, fmax);
		size_t j;

		fmax = circ_buf_frames_without_wrap(y, sink->buf_end,
						    sizeof(int16_t), out_nch);
		f = MIN(f, fmax);

		for (j = 0; j + 2 <= f; j += 2) {
			unsigned int i = 0;

			if (dir_upd) {
				for (; i < in_cnt; i++) {
					int32_t s = (int32_t)((uint32_t)(int32_t)x[i] << 16);

					cd->in[i] = s;
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
				}
			} else {
#if defined(TDFB_ARM_NEON)
				for (; i + 4U <= in_cnt; i += 4U) {
					int32x4_t v = vshlq_n_s32(vmovl_s16(vld1_s16(&x[i])), 16);

					vst1q_s32(&cd->in[i], v);
				}
#endif
				for (; i < in_cnt; i++)
					cd->in[i] = (int32_t)((uint32_t)(int32_t)x[i] << 16);
			}
			x += in_cnt;

			tdfb_core(cd, in_nch, out_nch);

			i = 0;
#if defined(TDFB_ARM_NEON)
			for (; i + 4U <= out_cnt; i += 4U)
				vst1_s16(&y[i], vqrshrn_n_s32(vld1q_s32(&cd->out[i]), 12));
#endif
			for (; i < out_cnt; i++)
				y[i] = tdfb_sat_s16(((cd->out[i] >> 11) + 1) >> 1);
			y += out_cnt;
		}
		if (j < f) {
			unsigned int i;

			for (i = 0; i < in_nch; i++) {
				int32_t s = (int32_t)((uint32_t)(int32_t)x[i] << 16);

				cd->in[i] = s;
				if (dir_upd)
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
			}
			x += in_nch;

			tdfb_core_1x(cd, out_nch);

			for (i = 0; i < out_nch; i++)
				y[i] = tdfb_sat_s16(((cd->out[i] >> 11) + 1) >> 1);
			y += out_nch;
		}
		remaining_frames -= f;
		x = source_cir_buf_wrap(x, source->buf_start, source->buf_end);
		y = cir_buf_wrap(y, sink->buf_start, sink->buf_end);
	}
}
#endif

#if CONFIG_FORMAT_S24LE
void tdfb_fir_s24(struct tdfb_comp_data *cd, struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames)
{
	const int32_t *x = source->ptr;
	int32_t *y = sink->ptr;
	unsigned int in_cnt = 2U * in_nch;
	unsigned int out_cnt = 2U * out_nch;
	size_t remaining_frames = frames;
	unsigned int emp_ch = 0;
	bool dir_upd = cd->direction_updates;

	while (remaining_frames) {
		size_t fmax = circ_buf_frames_without_wrap(x, source->buf_end,
							   sizeof(int32_t), in_nch);
		size_t f = MIN(remaining_frames, fmax);
		size_t j;

		fmax = circ_buf_frames_without_wrap(y, sink->buf_end,
						    sizeof(int32_t), out_nch);
		f = MIN(f, fmax);

		for (j = 0; j + 2 <= f; j += 2) {
			unsigned int i = 0;

			if (dir_upd) {
				for (; i < in_cnt; i++) {
					int32_t s = (int32_t)((uint32_t)x[i] << 8);

					cd->in[i] = s;
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
				}
			} else {
#if defined(TDFB_ARM_NEON)
				for (; i + 4U <= in_cnt; i += 4U)
					vst1q_s32(&cd->in[i], vshlq_n_s32(vld1q_s32(&x[i]), 8));
#endif
				for (; i < in_cnt; i++)
					cd->in[i] = (int32_t)((uint32_t)x[i] << 8);
			}
			x += in_cnt;

			tdfb_core(cd, in_nch, out_nch);

			i = 0;
#if defined(TDFB_ARM_NEON)
			{
				int32x4_t vmax = vdupq_n_s32(8388607);
				int32x4_t vmin = vdupq_n_s32(-8388608);

				for (; i + 4U <= out_cnt; i += 4U) {
					int32x4_t vr = vrshrq_n_s32(vld1q_s32(&cd->out[i]), 4);

					vst1q_s32(&y[i], vmaxq_s32(vminq_s32(vr, vmax), vmin));
				}
			}
#endif
			for (; i < out_cnt; i++)
				y[i] = tdfb_sat_s24(((cd->out[i] >> 3) + 1) >> 1);
			y += out_cnt;
		}
		if (j < f) {
			unsigned int i;

			for (i = 0; i < in_nch; i++) {
				int32_t s = (int32_t)((uint32_t)x[i] << 8);

				cd->in[i] = s;
				if (dir_upd)
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
			}
			x += in_nch;

			tdfb_core_1x(cd, out_nch);

			for (i = 0; i < out_nch; i++)
				y[i] = tdfb_sat_s24(((cd->out[i] >> 3) + 1) >> 1);
			y += out_nch;
		}
		remaining_frames -= f;
		x = source_cir_buf_wrap(x, source->buf_start, source->buf_end);
		y = cir_buf_wrap(y, sink->buf_start, sink->buf_end);
	}
}
#endif

#if CONFIG_FORMAT_S32LE
void tdfb_fir_s32(struct tdfb_comp_data *cd, struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames)
{
	const int32_t *x = source->ptr;
	int32_t *y = sink->ptr;
	unsigned int in_cnt = 2U * in_nch;
	unsigned int out_cnt = 2U * out_nch;
	size_t remaining_frames = frames;
	unsigned int emp_ch = 0;
	bool dir_upd = cd->direction_updates;

	while (remaining_frames) {
		size_t fmax = circ_buf_frames_without_wrap(x, source->buf_end,
							   sizeof(int32_t), in_nch);
		size_t f = MIN(remaining_frames, fmax);
		size_t j;

		fmax = circ_buf_frames_without_wrap(y, sink->buf_end,
						    sizeof(int32_t), out_nch);
		f = MIN(f, fmax);

		for (j = 0; j + 2 <= f; j += 2) {
			unsigned int i = 0;

			if (dir_upd) {
				for (; i < in_cnt; i++) {
					int32_t s = x[i];

					cd->in[i] = s;
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
				}
			} else {
				memcpy(cd->in, x, (size_t)in_cnt * sizeof(int32_t));
			}
			x += in_cnt;

			tdfb_core(cd, in_nch, out_nch);

			i = 0;
#if defined(TDFB_ARM_NEON)
			for (; i + 4U <= out_cnt; i += 4U)
				vst1q_s32(&y[i], vqshlq_n_s32(vld1q_s32(&cd->out[i]), 4));
#endif
			for (; i < out_cnt; i++)
				y[i] = tdfb_shl4_sat(cd->out[i]);
			y += out_cnt;
		}
		if (j < f) {
			unsigned int i;

			for (i = 0; i < in_nch; i++) {
				int32_t s = x[i];

				cd->in[i] = s;
				if (dir_upd)
					tdfb_direction_copy_emphasis(cd, in_nch, &emp_ch, s);
			}
			x += in_nch;

			tdfb_core_1x(cd, out_nch);

			for (i = 0; i < out_nch; i++)
				y[i] = tdfb_shl4_sat(cd->out[i]);
			y += out_nch;
		}
		remaining_frames -= f;
		x = source_cir_buf_wrap(x, source->buf_start, source->buf_end);
		y = cir_buf_wrap(y, sink->buf_start, sink->buf_end);
	}
}
#endif

#endif /* TDFB_ARM */
