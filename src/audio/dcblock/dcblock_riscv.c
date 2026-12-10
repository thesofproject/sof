// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <stdint.h>
#include <sof/audio/component.h>
#include <sof/audio/format.h>
#include <sof/audio/audio_stream.h>

#include "dcblock.h"

#if SOF_USE_RISCV_SIMD(DCBLOCK)

LOG_MODULE_DECLARE(dcblock, CONFIG_SOF_LOG_LEVEL);

static inline int32_t dcblock_rv_s16_to_q31(int16_t s)
{
	return (int32_t)((uint32_t)(uint16_t)s << 16);
}

static inline int32_t dcblock_rv_s24_to_q31(int32_t s)
{
	return (int32_t)((uint32_t)s << 8);
}

static inline int16_t dcblock_rv_sat_s16(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 32768U) <= 65535U, 1))
		return (int16_t)x;
	return (x > INT16_MAX) ? INT16_MAX : INT16_MIN;
}

static inline int32_t dcblock_rv_sat_s24(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 0x800000U) <= 0xffffffU, 1))
		return x;
	return (x > INT24_MAXVALUE) ? INT24_MAXVALUE : INT24_MINVALUE;
}

static inline int32_t dcblock_rv_sat_q31(int64_t x)
{
	if (__builtin_expect(x >= INT32_MIN && x <= INT32_MAX, 1))
		return (int32_t)x;
	return (x > INT32_MAX) ? INT32_MAX : INT32_MIN;
}

static inline int32_t dcblock_rv_step(int32_t *x_prev, int32_t *y_prev,
				      int64_t R, int32_t x)
{
	/*
	 * R: Q2.30, y_prev: Q1.31 -> R * y_prev: Q3.61
	 * Round and shift right by 30 bits to Q1.31, bit-exact with Q_SHIFT_RND.
	 */
	int64_t prod = R * (*y_prev);
	int64_t out = (int64_t)x - *x_prev + ((prod + (1LL << 29)) >> 30);
	int32_t y = dcblock_rv_sat_q31(out);

	*y_prev = y;
	*x_prev = x;

	return y;
}

#if CONFIG_FORMAT_S16LE
static int dcblock_s16_riscv(struct comp_data *cd,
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
				int32_t tmp = dcblock_rv_step(&xp, &yp, R,
							      dcblock_rv_s16_to_q31(x[i]));

				y[i] = dcblock_rv_sat_s16(Q_SHIFT_RND(tmp, 31, 15));
			}
			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				int32_t t0 = dcblock_rv_step(&xp0, &yp0, R0,
							     dcblock_rv_s16_to_q31(x[i]));
				int32_t t1 = dcblock_rv_step(&xp1, &yp1, R1,
							     dcblock_rv_s16_to_q31(x[i + 1]));

				y[i + 0] = dcblock_rv_sat_s16(Q_SHIFT_RND(t0, 31, 15));
				y[i + 1] = dcblock_rv_sat_s16(Q_SHIFT_RND(t1, 31, 15));
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
		}

		for (; i < samples_without_wrap; i++) {
			int32_t tmp = dcblock_rv_step(&cd->state[ch].x_prev,
						      &cd->state[ch].y_prev,
						      cd->R_coeffs[ch],
						      dcblock_rv_s16_to_q31(x[i]));

			y[i] = dcblock_rv_sat_s16(Q_SHIFT_RND(tmp, 31, 15));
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
static int dcblock_s24_riscv(struct comp_data *cd,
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
				int32_t tmp = dcblock_rv_step(&xp, &yp, R,
							      dcblock_rv_s24_to_q31(x[i]));

				y[i] = dcblock_rv_sat_s24(Q_SHIFT_RND(tmp, 31, 23));
			}
			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				int32_t t0 = dcblock_rv_step(&xp0, &yp0, R0,
							     dcblock_rv_s24_to_q31(x[i + 0]));
				int32_t t1 = dcblock_rv_step(&xp1, &yp1, R1,
							     dcblock_rv_s24_to_q31(x[i + 1]));

				y[i + 0] = dcblock_rv_sat_s24(Q_SHIFT_RND(t0, 31, 23));
				y[i + 1] = dcblock_rv_sat_s24(Q_SHIFT_RND(t1, 31, 23));
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
		}

		for (; i < samples_without_wrap; i++) {
			int32_t tmp = dcblock_rv_step(&cd->state[ch].x_prev,
						      &cd->state[ch].y_prev,
						      cd->R_coeffs[ch],
						      dcblock_rv_s24_to_q31(x[i]));

			y[i] = dcblock_rv_sat_s24(Q_SHIFT_RND(tmp, 31, 23));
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
static int dcblock_s32_riscv(struct comp_data *cd,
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
				y[i] = dcblock_rv_step(&xp, &yp, R, x[i]);

			cd->state[0].x_prev = xp;
			cd->state[0].y_prev = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
			int32_t xp0 = cd->state[0].x_prev;
			int32_t yp0 = cd->state[0].y_prev;
			int32_t xp1 = cd->state[1].x_prev;
			int32_t yp1 = cd->state[1].y_prev;
			int64_t R0 = cd->R_coeffs[0];
			int64_t R1 = cd->R_coeffs[1];

			for (; i < n2; i += 2) {
				y[i + 0] = dcblock_rv_step(&xp0, &yp0, R0, x[i + 0]);
				y[i + 1] = dcblock_rv_step(&xp1, &yp1, R1, x[i + 1]);
			}
			cd->state[0].x_prev = xp0;
			cd->state[0].y_prev = yp0;
			cd->state[1].x_prev = xp1;
			cd->state[1].y_prev = yp1;
		}

		for (; i < samples_without_wrap; i++) {
			y[i] = dcblock_rv_step(&cd->state[ch].x_prev,
					       &cd->state[ch].y_prev,
					       cd->R_coeffs[ch], x[i]);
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
static inline float dcblock_rv_step_float(float *x_prev, float *y_prev,
					  float R, float x)
{
	float out = (x - *x_prev) + (R * (*y_prev));

	*y_prev = out;
	*x_prev = x;

	return out;
}

static int dcblock_float_riscv(struct comp_data *cd,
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
				y[i] = dcblock_rv_step_float(&xp, &yp, R, x[i]);

			cd->state[0].x_prev_f = xp;
			cd->state[0].y_prev_f = yp;
		} else if (nch == 2 && ch == 0 && samples_without_wrap >= 2) {
			size_t n2 = samples_without_wrap & ~1U;
			float xp0 = cd->state[0].x_prev_f;
			float yp0 = cd->state[0].y_prev_f;
			float xp1 = cd->state[1].x_prev_f;
			float yp1 = cd->state[1].y_prev_f;
			float R0 = cd->R_coeffs_f[0];
			float R1 = cd->R_coeffs_f[1];

			for (; i < n2; i += 2) {
				y[i + 0] = dcblock_rv_step_float(&xp0, &yp0, R0, x[i + 0]);
				y[i + 1] = dcblock_rv_step_float(&xp1, &yp1, R1, x[i + 1]);
			}
			cd->state[0].x_prev_f = xp0;
			cd->state[0].y_prev_f = yp0;
			cd->state[1].x_prev_f = xp1;
			cd->state[1].y_prev_f = yp1;
		}

		for (; i < samples_without_wrap; i++) {
			y[i] = dcblock_rv_step_float(&cd->state[ch].x_prev_f,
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
	{ SOF_IPC_FRAME_S16_LE, dcblock_s16_riscv },
#endif
#if CONFIG_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, dcblock_s24_riscv },
#endif
#if CONFIG_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, dcblock_s32_riscv },
#endif
#if CONFIG_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, dcblock_float_riscv },
#endif
};

const size_t dcblock_fncount = ARRAY_SIZE(dcblock_fnmap);

#endif /* SOF_USE_RISCV_SIMD(DCBLOCK) */
