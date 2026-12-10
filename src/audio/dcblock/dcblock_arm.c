// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <stdint.h>
#include <string.h>
#include <sof/audio/component.h>
#include <sof/audio/format.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/arm_simd.h>

#include "dcblock.h"

#if SOF_USE_ARM_SIMD(DCBLOCK)

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

LOG_MODULE_DECLARE(dcblock, CONFIG_SOF_LOG_LEVEL);

static inline int32_t dcblock_s16_to_q31(int16_t s)
{
	return (int32_t)((uint32_t)(uint16_t)s << 16);
}

static inline int32_t dcblock_s24_to_q31(int32_t s)
{
	return (int32_t)((uint32_t)s << 8);
}

static inline int32_t dcblock_arm_step(int32_t *x_prev, int32_t *y_prev,
				       int64_t R, int32_t x)
{
	/*
	 * R: Q2.30, y_prev: Q1.31 -> R * y_prev: Q3.61
	 * Round and shift right by 30 bits to Q1.31, bit-exact with Q_SHIFT_RND.
	 */
	int64_t prod = R * (*y_prev);
	int64_t out = (int64_t)x - *x_prev + ((prod + (1LL << 29)) >> 30);
	int32_t y = arm_sat_q31(out);

	*y_prev = y;
	*x_prev = x;

	return y;
}

static inline int32_t dcblock_arm_process(struct dcblock_state *state,
					  int64_t R, int32_t x)
{
	return dcblock_arm_step(&state->x_prev, &state->y_prev, R, x);
}

#if CONFIG_FORMAT_S16LE
static int dcblock_s16_arm(struct comp_data *cd,
			   struct cir_buf_source *source,
			   struct cir_buf_sink *sink,
			   size_t frames)
{
	const int16_t *x = source->ptr;
	int16_t *y = sink->ptr;
	size_t samples_without_wrap;
	unsigned int nch = cd->channels;
	size_t remaining_samples = frames * nch;
	unsigned int ch = 0;
	size_t i;

	while (remaining_samples) {
		samples_without_wrap = cir_buf_samples_without_wrap_s16(x, source->buf_end);
		samples_without_wrap = MIN(samples_without_wrap,
					   cir_buf_samples_without_wrap_s16(y, sink->buf_end));
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);
		i = 0;

		if (nch == 1) {
			int32_t xp = cd->state[0].x_prev;
			int32_t yp = cd->state[0].y_prev;
			int64_t R = cd->R_coeffs[0];

			for (; i < samples_without_wrap; i++) {
				int32_t tmp = dcblock_arm_step(&xp, &yp, R,
							       dcblock_s16_to_q31(x[i]));

				y[i] = arm_sat_s16(Q_SHIFT_RND(tmp, 31, 15));
			}
			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
#if defined(__ARM_NEON) || defined(__aarch64__)
			int32_t xp_arr[2] = { cd->state[0].x_prev, cd->state[1].x_prev };
			int32_t yp_arr[2] = { cd->state[0].y_prev, cd->state[1].y_prev };
			int32_t r_arr[2] = { cd->R_coeffs[0], cd->R_coeffs[1] };
			int32x2_t vxp = vld1_s32(xp_arr);
			int32x2_t vyp = vld1_s32(yp_arr);
			int32x2_t vR = vld1_s32(r_arr);

			for (; i < n2; i += 2) {
				int32_t in_arr[2] = {
					dcblock_s16_to_q31(x[i + 0]),
					dcblock_s16_to_q31(x[i + 1])
				};
				int32x2_t vx = vld1_s32(in_arr);
				int64x2_t ry = vrshrq_n_s64(vmull_s32(vR, vyp), 30);
				int64x2_t out = vaddq_s64(vsubl_s32(vx, vxp), ry);
				int16x4_t res16;
				uint32_t packed;

				vyp = vqmovn_s64(out);
				vxp = vx;
				res16 = vqrshrn_n_s32(vcombine_s32(vyp, vyp), 16);
				packed = vget_lane_u32(vreinterpret_u32_s16(res16), 0);
				memcpy(y + i, &packed, sizeof(packed));
			}
			vst1_s32(xp_arr, vxp);
			vst1_s32(yp_arr, vyp);
			cd->state[0].x_prev = xp_arr[0];
			cd->state[1].x_prev = xp_arr[1];
			cd->state[0].y_prev = yp_arr[0];
			cd->state[1].y_prev = yp_arr[1];
#else
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				int32_t t0 = dcblock_arm_step(&xp0, &yp0, R0,
							      dcblock_s16_to_q31(x[i + 0]));
				int32_t t1 = dcblock_arm_step(&xp1, &yp1, R1,
							      dcblock_s16_to_q31(x[i + 1]));

				y[i + 0] = arm_sat_s16(Q_SHIFT_RND(t0, 31, 15));
				y[i + 1] = arm_sat_s16(Q_SHIFT_RND(t1, 31, 15));
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
#endif
		}
#if defined(__ARM_NEON) || defined(__aarch64__)
		else if (nch == 4 && ch == 0 && samples_without_wrap >= 4) {
			size_t n4 = samples_without_wrap & ~3U;
			int32_t xp_arr[4] = {
				cd->state[0].x_prev, cd->state[1].x_prev,
				cd->state[2].x_prev, cd->state[3].x_prev
			};
			int32_t yp_arr[4] = {
				cd->state[0].y_prev, cd->state[1].y_prev,
				cd->state[2].y_prev, cd->state[3].y_prev
			};
			int32x4_t vxp = vld1q_s32(xp_arr);
			int32x4_t vyp = vld1q_s32(yp_arr);
			int32x4_t vR = vld1q_s32(cd->R_coeffs);

			for (; i < n4; i += 4) {
				int32x4_t vx = vshlq_n_s32(vmovl_s16(vld1_s16(x + i)), 16);
				int64x2_t ryl = vrshrq_n_s64(vmull_s32(vget_low_s32(vR),
								       vget_low_s32(vyp)), 30);
				int64x2_t ryh = vrshrq_n_s64(vmull_s32(vget_high_s32(vR),
								       vget_high_s32(vyp)), 30);
				int64x2_t ol = vaddq_s64(vsubl_s32(vget_low_s32(vx),
								   vget_low_s32(vxp)), ryl);
				int64x2_t oh = vaddq_s64(vsubl_s32(vget_high_s32(vx),
								   vget_high_s32(vxp)), ryh);

				vyp = vcombine_s32(vqmovn_s64(ol), vqmovn_s64(oh));
				vxp = vx;
				vst1_s16(y + i, vqrshrn_n_s32(vyp, 16));
			}
			vst1q_s32(xp_arr, vxp);
			vst1q_s32(yp_arr, vyp);
			for (unsigned int c = 0; c < 4; c++) {
				cd->state[c].x_prev = xp_arr[c];
				cd->state[c].y_prev = yp_arr[c];
			}
		}
#endif

		for (; i < samples_without_wrap; i++) {
			int32_t tmp = dcblock_arm_process(&cd->state[ch], cd->R_coeffs[ch],
							  dcblock_s16_to_q31(x[i]));

			y[i] = arm_sat_s16(Q_SHIFT_RND(tmp, 31, 15));
			if (++ch == nch)
				ch = 0;
		}
		x = source_cir_buf_wrap(x + samples_without_wrap, source->buf_start,
					source->buf_end);
		y = cir_buf_wrap(y + samples_without_wrap, sink->buf_start, sink->buf_end);
		remaining_samples -= samples_without_wrap;
	}

	return 0;
}
#endif /* CONFIG_FORMAT_S16LE */

#if CONFIG_FORMAT_S24LE
static int dcblock_s24_arm(struct comp_data *cd,
			   struct cir_buf_source *source,
			   struct cir_buf_sink *sink,
			   size_t frames)
{
	const int32_t *x = source->ptr;
	int32_t *y = sink->ptr;
	size_t samples_without_wrap;
	unsigned int nch = cd->channels;
	size_t remaining_samples = frames * nch;
	unsigned int ch = 0;
	size_t i;

	while (remaining_samples) {
		samples_without_wrap = cir_buf_samples_without_wrap_s32(x, source->buf_end);
		samples_without_wrap = MIN(samples_without_wrap,
					   cir_buf_samples_without_wrap_s32(y, sink->buf_end));
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);
		i = 0;

		if (nch == 1) {
			int32_t xp = cd->state[0].x_prev;
			int32_t yp = cd->state[0].y_prev;
			int64_t R = cd->R_coeffs[0];

			for (; i < samples_without_wrap; i++) {
				int32_t tmp = dcblock_arm_step(&xp, &yp, R,
							       dcblock_s24_to_q31(x[i]));

				y[i] = arm_sat_s24(Q_SHIFT_RND(tmp, 31, 23));
			}
			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
#if defined(__ARM_NEON) || defined(__aarch64__)
			int32_t xp_arr[2] = { cd->state[0].x_prev, cd->state[1].x_prev };
			int32_t yp_arr[2] = { cd->state[0].y_prev, cd->state[1].y_prev };
			int32_t r_arr[2] = { cd->R_coeffs[0], cd->R_coeffs[1] };
			int32x2_t vxp = vld1_s32(xp_arr);
			int32x2_t vyp = vld1_s32(yp_arr);
			int32x2_t vR = vld1_s32(r_arr);
			const int32x2_t vmin24 = vdup_n_s32(INT24_MINVALUE);
			const int32x2_t vmax24 = vdup_n_s32(INT24_MAXVALUE);

			for (; i < n2; i += 2) {
				int32x2_t vx = vshl_n_s32(vld1_s32(x + i), 8);
				int64x2_t ry = vrshrq_n_s64(vmull_s32(vR, vyp), 30);
				int64x2_t out = vaddq_s64(vsubl_s32(vx, vxp), ry);
				int32x2_t res;

				vyp = vqmovn_s64(out);
				vxp = vx;
				res = vrshr_n_s32(vyp, 8);
				vst1_s32(y + i, vmin_s32(vmax_s32(res, vmin24), vmax24));
			}
			vst1_s32(xp_arr, vxp);
			vst1_s32(yp_arr, vyp);
			cd->state[0].x_prev = xp_arr[0];
			cd->state[1].x_prev = xp_arr[1];
			cd->state[0].y_prev = yp_arr[0];
			cd->state[1].y_prev = yp_arr[1];
#else
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				int32_t t0 = dcblock_arm_step(&xp0, &yp0, R0,
							      dcblock_s24_to_q31(x[i + 0]));
				int32_t t1 = dcblock_arm_step(&xp1, &yp1, R1,
							      dcblock_s24_to_q31(x[i + 1]));

				y[i + 0] = arm_sat_s24(Q_SHIFT_RND(t0, 31, 23));
				y[i + 1] = arm_sat_s24(Q_SHIFT_RND(t1, 31, 23));
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
#endif
		}
#if defined(__ARM_NEON) || defined(__aarch64__)
		else if (nch == 4 && ch == 0 && samples_without_wrap >= 4) {
			size_t n4 = samples_without_wrap & ~3U;
			int32_t xp_arr[4] = {
				cd->state[0].x_prev, cd->state[1].x_prev,
				cd->state[2].x_prev, cd->state[3].x_prev
			};
			int32_t yp_arr[4] = {
				cd->state[0].y_prev, cd->state[1].y_prev,
				cd->state[2].y_prev, cd->state[3].y_prev
			};
			int32x4_t vxp = vld1q_s32(xp_arr);
			int32x4_t vyp = vld1q_s32(yp_arr);
			int32x4_t vR = vld1q_s32(cd->R_coeffs);
			const int32x4_t vmin24 = vdupq_n_s32(INT24_MINVALUE);
			const int32x4_t vmax24 = vdupq_n_s32(INT24_MAXVALUE);

			for (; i < n4; i += 4) {
				int32x4_t vx = vshlq_n_s32(vld1q_s32(x + i), 8);
				int64x2_t ryl = vrshrq_n_s64(vmull_s32(vget_low_s32(vR),
								       vget_low_s32(vyp)), 30);
				int64x2_t ryh = vrshrq_n_s64(vmull_s32(vget_high_s32(vR),
								       vget_high_s32(vyp)), 30);
				int64x2_t ol = vaddq_s64(vsubl_s32(vget_low_s32(vx),
								   vget_low_s32(vxp)), ryl);
				int64x2_t oh = vaddq_s64(vsubl_s32(vget_high_s32(vx),
								   vget_high_s32(vxp)), ryh);
				int32x4_t res;

				vyp = vcombine_s32(vqmovn_s64(ol), vqmovn_s64(oh));
				vxp = vx;
				res = vrshrq_n_s32(vyp, 8);
				vst1q_s32(y + i, vminq_s32(vmaxq_s32(res, vmin24), vmax24));
			}
			vst1q_s32(xp_arr, vxp);
			vst1q_s32(yp_arr, vyp);
			for (unsigned int c = 0; c < 4; c++) {
				cd->state[c].x_prev = xp_arr[c];
				cd->state[c].y_prev = yp_arr[c];
			}
		}
#endif

		for (; i < samples_without_wrap; i++) {
			int32_t tmp = dcblock_arm_process(&cd->state[ch], cd->R_coeffs[ch],
							  dcblock_s24_to_q31(x[i]));

			y[i] = arm_sat_s24(Q_SHIFT_RND(tmp, 31, 23));
			if (++ch == nch)
				ch = 0;
		}
		x = source_cir_buf_wrap(x + samples_without_wrap, source->buf_start,
					source->buf_end);
		y = cir_buf_wrap(y + samples_without_wrap, sink->buf_start, sink->buf_end);
		remaining_samples -= samples_without_wrap;
	}

	return 0;
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S32LE
static int dcblock_s32_arm(struct comp_data *cd,
			   struct cir_buf_source *source,
			   struct cir_buf_sink *sink,
			   size_t frames)
{
	const int32_t *x = source->ptr;
	int32_t *y = sink->ptr;
	size_t samples_without_wrap;
	unsigned int nch = cd->channels;
	size_t remaining_samples = frames * nch;
	unsigned int ch = 0;
	size_t i;

	while (remaining_samples) {
		samples_without_wrap = cir_buf_samples_without_wrap_s32(x, source->buf_end);
		samples_without_wrap = MIN(samples_without_wrap,
					   cir_buf_samples_without_wrap_s32(y, sink->buf_end));
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);
		i = 0;

		if (nch == 1) {
			int32_t xp = cd->state[0].x_prev;
			int32_t yp = cd->state[0].y_prev;
			int64_t R = cd->R_coeffs[0];

			for (; i < samples_without_wrap; i++)
				y[i] = dcblock_arm_step(&xp, &yp, R, x[i]);

			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
#if defined(__ARM_NEON) || defined(__aarch64__)
			int32_t xp_arr[2] = { cd->state[0].x_prev, cd->state[1].x_prev };
			int32_t yp_arr[2] = { cd->state[0].y_prev, cd->state[1].y_prev };
			int32_t r_arr[2] = { cd->R_coeffs[0], cd->R_coeffs[1] };
			int32x2_t vxp = vld1_s32(xp_arr);
			int32x2_t vyp = vld1_s32(yp_arr);
			int32x2_t vR = vld1_s32(r_arr);

			for (; i < n2; i += 2) {
				int32x2_t vx = vld1_s32(x + i);
				int64x2_t ry = vrshrq_n_s64(vmull_s32(vR, vyp), 30);
				int64x2_t out = vaddq_s64(vsubl_s32(vx, vxp), ry);

				vyp = vqmovn_s64(out);
				vxp = vx;
				vst1_s32(y + i, vyp);
			}
			vst1_s32(xp_arr, vxp);
			vst1_s32(yp_arr, vyp);
			cd->state[0].x_prev = xp_arr[0];
			cd->state[1].x_prev = xp_arr[1];
			cd->state[0].y_prev = yp_arr[0];
			cd->state[1].y_prev = yp_arr[1];
#else
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				y[i + 0] = dcblock_arm_step(&xp0, &yp0, R0, x[i + 0]);
				y[i + 1] = dcblock_arm_step(&xp1, &yp1, R1, x[i + 1]);
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
#endif
		}
#if defined(__ARM_NEON) || defined(__aarch64__)
		else if (nch == 4 && ch == 0 && samples_without_wrap >= 4) {
			size_t n4 = samples_without_wrap & ~3U;
			int32_t xp_arr[4] = {
				cd->state[0].x_prev, cd->state[1].x_prev,
				cd->state[2].x_prev, cd->state[3].x_prev
			};
			int32_t yp_arr[4] = {
				cd->state[0].y_prev, cd->state[1].y_prev,
				cd->state[2].y_prev, cd->state[3].y_prev
			};
			int32x4_t vxp = vld1q_s32(xp_arr);
			int32x4_t vyp = vld1q_s32(yp_arr);
			int32x4_t vR = vld1q_s32(cd->R_coeffs);

			for (; i < n4; i += 4) {
				int32x4_t vx = vld1q_s32(x + i);
				int64x2_t ryl = vrshrq_n_s64(vmull_s32(vget_low_s32(vR),
								       vget_low_s32(vyp)), 30);
				int64x2_t ryh = vrshrq_n_s64(vmull_s32(vget_high_s32(vR),
								       vget_high_s32(vyp)), 30);
				int64x2_t ol = vaddq_s64(vsubl_s32(vget_low_s32(vx),
								   vget_low_s32(vxp)), ryl);
				int64x2_t oh = vaddq_s64(vsubl_s32(vget_high_s32(vx),
								   vget_high_s32(vxp)), ryh);

				vyp = vcombine_s32(vqmovn_s64(ol), vqmovn_s64(oh));
				vxp = vx;
				vst1q_s32(y + i, vyp);
			}
			vst1q_s32(xp_arr, vxp);
			vst1q_s32(yp_arr, vyp);
			for (unsigned int c = 0; c < 4; c++) {
				cd->state[c].x_prev = xp_arr[c];
				cd->state[c].y_prev = yp_arr[c];
			}
		}
#endif

		for (; i < samples_without_wrap; i++) {
			y[i] = dcblock_arm_process(&cd->state[ch], cd->R_coeffs[ch], x[i]);
			if (++ch == nch)
				ch = 0;
		}
		x = source_cir_buf_wrap(x + samples_without_wrap, source->buf_start,
					source->buf_end);
		y = cir_buf_wrap(y + samples_without_wrap, sink->buf_start, sink->buf_end);
		remaining_samples -= samples_without_wrap;
	}

	return 0;
}
#endif /* CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_FLOAT
static inline float dcblock_arm_step_float(float *x_prev, float *y_prev,
					   float R, float x)
{
	float out = (x - *x_prev) + (R * (*y_prev));

	*y_prev = out;
	*x_prev = x;

	return out;
}

static int dcblock_float_arm(struct comp_data *cd,
			     struct cir_buf_source *source,
			     struct cir_buf_sink *sink,
			     size_t frames)
{
	const float *x = source->ptr;
	float *y = sink->ptr;
	size_t samples_without_wrap;
	unsigned int nch = cd->channels;
	size_t remaining_samples = frames * nch;
	unsigned int ch = 0;
	size_t i;

	while (remaining_samples) {
		samples_without_wrap = cir_buf_samples_without_wrap_s32(x, source->buf_end);
		samples_without_wrap = MIN(samples_without_wrap,
					   cir_buf_samples_without_wrap_s32(y, sink->buf_end));
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);
		i = 0;

		if (nch == 1) {
			float xp = cd->state[0].x_prev_f;
			float yp = cd->state[0].y_prev_f;
			float R = cd->R_coeffs_f[0];

			for (; i < samples_without_wrap; i++)
				y[i] = dcblock_arm_step_float(&xp, &yp, R, x[i]);

			cd->state[0].x_prev_f = xp;
			cd->state[0].y_prev_f = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
#if defined(__ARM_NEON) || defined(__aarch64__)
			float xp_arr[2] = { cd->state[0].x_prev_f, cd->state[1].x_prev_f };
			float yp_arr[2] = { cd->state[0].y_prev_f, cd->state[1].y_prev_f };
			float r_arr[2] = { cd->R_coeffs_f[0], cd->R_coeffs_f[1] };
			float32x2_t vxp = vld1_f32(xp_arr);
			float32x2_t vyp = vld1_f32(yp_arr);
			float32x2_t vR = vld1_f32(r_arr);

			for (; i < n2; i += 2) {
				float32x2_t vx = vld1_f32(x + i);

				vyp = vadd_f32(vsub_f32(vx, vxp), vmul_f32(vR, vyp));
				vxp = vx;
				vst1_f32(y + i, vyp);
			}
			vst1_f32(xp_arr, vxp);
			vst1_f32(yp_arr, vyp);
			cd->state[0].x_prev_f = xp_arr[0];
			cd->state[1].x_prev_f = xp_arr[1];
			cd->state[0].y_prev_f = yp_arr[0];
			cd->state[1].y_prev_f = yp_arr[1];
#else
			float xp0 = cd->state[0].x_prev_f;
			float yp0 = cd->state[0].y_prev_f;
			float xp1 = cd->state[1].x_prev_f;
			float yp1 = cd->state[1].y_prev_f;
			float R0 = cd->R_coeffs_f[0];
			float R1 = cd->R_coeffs_f[1];

			for (; i < n2; i += 2) {
				y[i + 0] = dcblock_arm_step_float(&xp0, &yp0, R0, x[i + 0]);
				y[i + 1] = dcblock_arm_step_float(&xp1, &yp1, R1, x[i + 1]);
			}
			cd->state[0].x_prev_f = xp0;
			cd->state[0].y_prev_f = yp0;
			cd->state[1].x_prev_f = xp1;
			cd->state[1].y_prev_f = yp1;
#endif
		}
#if defined(__ARM_NEON) || defined(__aarch64__)
		else if (nch == 4 && ch == 0 && samples_without_wrap >= 4) {
			size_t n4 = samples_without_wrap & ~3U;
			float xp_arr[4] = {
				cd->state[0].x_prev_f, cd->state[1].x_prev_f,
				cd->state[2].x_prev_f, cd->state[3].x_prev_f
			};
			float yp_arr[4] = {
				cd->state[0].y_prev_f, cd->state[1].y_prev_f,
				cd->state[2].y_prev_f, cd->state[3].y_prev_f
			};
			float32x4_t vxp = vld1q_f32(xp_arr);
			float32x4_t vyp = vld1q_f32(yp_arr);
			float32x4_t vR = vld1q_f32(cd->R_coeffs_f);

			for (; i < n4; i += 4) {
				float32x4_t vx = vld1q_f32(x + i);

				vyp = vaddq_f32(vsubq_f32(vx, vxp), vmulq_f32(vR, vyp));
				vxp = vx;
				vst1q_f32(y + i, vyp);
			}
			vst1q_f32(xp_arr, vxp);
			vst1q_f32(yp_arr, vyp);
			for (unsigned int c = 0; c < 4; c++) {
				cd->state[c].x_prev_f = xp_arr[c];
				cd->state[c].y_prev_f = yp_arr[c];
			}
		}
#endif

		for (; i < samples_without_wrap; i++) {
			y[i] = dcblock_arm_step_float(&cd->state[ch].x_prev_f,
						      &cd->state[ch].y_prev_f,
						      cd->R_coeffs_f[ch], x[i]);
			if (++ch == nch)
				ch = 0;
		}
		x = source_cir_buf_wrap(x + samples_without_wrap, source->buf_start,
					source->buf_end);
		y = cir_buf_wrap(y + samples_without_wrap, sink->buf_start, sink->buf_end);
		remaining_samples -= samples_without_wrap;
	}

	return 0;
}
#endif /* CONFIG_FORMAT_FLOAT */

const struct dcblock_func_map dcblock_fnmap[] = {
#if CONFIG_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, dcblock_s16_arm },
#endif
#if CONFIG_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, dcblock_s24_arm },
#endif
#if CONFIG_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, dcblock_s32_arm },
#endif
#if CONFIG_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, dcblock_float_arm },
#endif
};

const size_t dcblock_fncount = ARRAY_SIZE(dcblock_fnmap);

#endif /* SOF_USE_ARM_SIMD(DCBLOCK) */
