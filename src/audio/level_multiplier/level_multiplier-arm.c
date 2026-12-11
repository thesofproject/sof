// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/component.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/source_api.h>
#include <sof/audio/arm_simd.h>
#include <stdint.h>
#include "level_multiplier.h"

#define LEVEL_MULTIPLIER_S16_SHIFT	Q_SHIFT_BITS_64(15, LEVEL_MULTIPLIER_QXY_Y, 15)
#define LEVEL_MULTIPLIER_S24_SHIFT	Q_SHIFT_BITS_64(23, LEVEL_MULTIPLIER_QXY_Y, 23)
#define LEVEL_MULTIPLIER_S32_SHIFT	Q_SHIFT_BITS_64(31, LEVEL_MULTIPLIER_QXY_Y, 31)
#define LEVEL_MULTIPLIER_RND_BIAS	(1LL << (LEVEL_MULTIPLIER_QXY_Y - 1))

#if SOF_USE_ARM_SIMD(LEVEL_MULTIPLIER)

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static inline int32_t lm_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

static inline int16_t lm_arm_scale_s16(int16_t s, int32_t gain)
{
	int64_t p = ((int64_t)s * gain + LEVEL_MULTIPLIER_RND_BIAS) >> LEVEL_MULTIPLIER_S16_SHIFT;

	return arm_sat_s16((int32_t)p);
}

static inline int32_t lm_arm_scale_s24(int32_t s, int32_t gain)
{
	int64_t p = ((int64_t)lm_sext24(s) * gain + LEVEL_MULTIPLIER_RND_BIAS) >>
		    LEVEL_MULTIPLIER_S24_SHIFT;

	return arm_sat_s24(arm_sat_q31(p));
}

static inline int32_t lm_arm_scale_s32(int32_t s, int32_t gain)
{
	int64_t p = ((int64_t)s * gain + LEVEL_MULTIPLIER_RND_BIAS) >> LEVEL_MULTIPLIER_S32_SHIFT;

	return arm_sat_q31(p);
}

#if CONFIG_FORMAT_S16LE
static int level_multiplier_s16(const struct processing_module *mod,
				struct sof_source *source,
				struct sof_sink *sink,
				uint32_t frames)
{
	struct level_multiplier_comp_data *cd = module_get_private_data(mod);
	int16_t const *x, *x_start, *x_end;
	int16_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	int source_samples_without_wrap;
	int samples_without_wrap;
	int remaining_samples = frames * cd->channels;
	int bytes = frames * cd->frame_bytes;
	const int32_t gain = cd->gain;
	int ret, i;

	ret = source_get_data_s16(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	ret = sink_get_buffer_s16(sink, bytes, &y, &y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	while (remaining_samples) {
		source_samples_without_wrap = x_end - x;
		samples_without_wrap = y_end - y;
		samples_without_wrap = MIN(samples_without_wrap, source_samples_without_wrap);
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(gain);

		for (; i + 4 <= samples_without_wrap; i += 4) {
			int32x4_t vx = vmovl_s16(vld1_s16(x + i));
			int64x2_t pl = vrshrq_n_s64(vmull_s32(vget_low_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S16_SHIFT);
			int64x2_t ph = vrshrq_n_s64(vmull_s32(vget_high_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S16_SHIFT);
			int32x4_t r32 = vcombine_s32(vqmovn_s64(pl), vqmovn_s64(ph));

			vst1_s16(y + i, vqmovn_s32(r32));
		}
#elif defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
		if (samples_without_wrap > 0 &&
		    (((uintptr_t)x & 3U) == 2U) &&
		    (((uintptr_t)y & 3U) == 2U)) {
			y[0] = lm_arm_scale_s16(x[0], gain);
			i = 1;
		}
		if ((((uintptr_t)(x + i) | (uintptr_t)(y + i)) & 3U) == 0U) {
			for (; i + 4 <= samples_without_wrap; i += 4) {
				uint32_t in0 = *(const uint32_t *)(x + i);
				uint32_t in1 = *(const uint32_t *)(x + i + 2);
				int16_t s0 = lm_arm_scale_s16((int16_t)in0, gain);
				int16_t s1 = lm_arm_scale_s16((int16_t)((int32_t)in0 >> 16), gain);
				int16_t s2 = lm_arm_scale_s16((int16_t)in1, gain);
				int16_t s3 = lm_arm_scale_s16((int16_t)((int32_t)in1 >> 16), gain);

				*(uint32_t *)(y + i) = arm_pkhbt((uint16_t)s0, (uint16_t)s1, 16);
				*(uint32_t *)(y + i + 2) =
					arm_pkhbt((uint16_t)s2, (uint16_t)s3, 16);
			}
		}
#endif
		for (; i + 4 <= samples_without_wrap; i += 4) {
			y[i + 0] = lm_arm_scale_s16(x[i + 0], gain);
			y[i + 1] = lm_arm_scale_s16(x[i + 1], gain);
			y[i + 2] = lm_arm_scale_s16(x[i + 2], gain);
			y[i + 3] = lm_arm_scale_s16(x[i + 3], gain);
		}
		for (; i < samples_without_wrap; i++)
			y[i] = lm_arm_scale_s16(x[i], gain);

		remaining_samples -= samples_without_wrap;
		x += samples_without_wrap;
		y += samples_without_wrap;
		x = (x >= x_end) ? x - x_size : x;
		y = (y >= y_end) ? y - y_size : y;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}
#endif /* CONFIG_FORMAT_S16LE */

#if CONFIG_FORMAT_S24LE
static int level_multiplier_s24(const struct processing_module *mod,
				struct sof_source *source,
				struct sof_sink *sink,
				uint32_t frames)
{
	struct level_multiplier_comp_data *cd = module_get_private_data(mod);
	int32_t const *x, *x_start, *x_end;
	int32_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	int source_samples_without_wrap;
	int samples_without_wrap;
	int remaining_samples = frames * cd->channels;
	int bytes = frames * cd->frame_bytes;
	const int32_t gain = cd->gain;
	int ret, i;

	ret = source_get_data_s32(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	while (remaining_samples) {
		source_samples_without_wrap = x_end - x;
		samples_without_wrap = y_end - y;
		samples_without_wrap = MIN(samples_without_wrap, source_samples_without_wrap);
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(gain);
		const int32x4_t vmin24 = vdupq_n_s32(INT24_MINVALUE);
		const int32x4_t vmax24 = vdupq_n_s32(INT24_MAXVALUE);

		for (; i + 4 <= samples_without_wrap; i += 4) {
			int32x4_t vx = vshrq_n_s32(vshlq_n_s32(vld1q_s32(x + i), 8), 8);
			int64x2_t pl = vrshrq_n_s64(vmull_s32(vget_low_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S24_SHIFT);
			int64x2_t ph = vrshrq_n_s64(vmull_s32(vget_high_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S24_SHIFT);
			int32x4_t r32 = vcombine_s32(vqmovn_s64(pl), vqmovn_s64(ph));

			vst1q_s32(y + i, vminq_s32(vmaxq_s32(r32, vmin24), vmax24));
		}
#endif
		for (; i + 4 <= samples_without_wrap; i += 4) {
			y[i + 0] = lm_arm_scale_s24(x[i + 0], gain);
			y[i + 1] = lm_arm_scale_s24(x[i + 1], gain);
			y[i + 2] = lm_arm_scale_s24(x[i + 2], gain);
			y[i + 3] = lm_arm_scale_s24(x[i + 3], gain);
		}
		for (; i < samples_without_wrap; i++)
			y[i] = lm_arm_scale_s24(x[i], gain);

		remaining_samples -= samples_without_wrap;
		x += samples_without_wrap;
		y += samples_without_wrap;
		x = (x >= x_end) ? x - x_size : x;
		y = (y >= y_end) ? y - y_size : y;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S32LE
static int level_multiplier_s32(const struct processing_module *mod,
				struct sof_source *source,
				struct sof_sink *sink,
				uint32_t frames)
{
	struct level_multiplier_comp_data *cd = module_get_private_data(mod);
	int32_t const *x, *x_start, *x_end;
	int32_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	int source_samples_without_wrap;
	int samples_without_wrap;
	int remaining_samples = frames * cd->channels;
	int bytes = frames * cd->frame_bytes;
	const int32_t gain = cd->gain;
	int ret, i;

	ret = source_get_data_s32(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	while (remaining_samples) {
		source_samples_without_wrap = x_end - x;
		samples_without_wrap = y_end - y;
		samples_without_wrap = MIN(samples_without_wrap, source_samples_without_wrap);
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(gain);

		for (; i + 4 <= samples_without_wrap; i += 4) {
			int32x4_t vx = vld1q_s32(x + i);
			int64x2_t pl = vrshrq_n_s64(vmull_s32(vget_low_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S32_SHIFT);
			int64x2_t ph = vrshrq_n_s64(vmull_s32(vget_high_s32(vx), vgain),
						    LEVEL_MULTIPLIER_S32_SHIFT);

			vst1q_s32(y + i, vcombine_s32(vqmovn_s64(pl), vqmovn_s64(ph)));
		}
#endif
		for (; i + 4 <= samples_without_wrap; i += 4) {
			y[i + 0] = lm_arm_scale_s32(x[i + 0], gain);
			y[i + 1] = lm_arm_scale_s32(x[i + 1], gain);
			y[i + 2] = lm_arm_scale_s32(x[i + 2], gain);
			y[i + 3] = lm_arm_scale_s32(x[i + 3], gain);
		}
		for (; i < samples_without_wrap; i++)
			y[i] = lm_arm_scale_s32(x[i], gain);

		remaining_samples -= samples_without_wrap;
		x += samples_without_wrap;
		y += samples_without_wrap;
		x = (x >= x_end) ? x - x_size : x;
		y = (y >= y_end) ? y - y_size : y;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}
#endif /* CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_FLOAT
static int level_multiplier_float(const struct processing_module *mod,
				  struct sof_source *source,
				  struct sof_sink *sink,
				  uint32_t frames)
{
	struct level_multiplier_comp_data *cd = module_get_private_data(mod);
	const float gain = (float)cd->gain * (1.0f / (float)LEVEL_MULTIPLIER_GAIN_ONE);
	void const *x_raw, *x_start_raw;
	void *y_raw, *y_start_raw;
	size_t x_bytes, y_bytes, x_size, y_size;
	int source_samples_without_wrap;
	int samples_without_wrap;
	int remaining_samples = frames * cd->channels;
	int bytes = frames * cd->frame_bytes;
	int ret, i;

	ret = source_get_data(source, bytes, &x_raw, &x_start_raw, &x_bytes);
	if (ret)
		return ret;

	ret = sink_get_buffer(sink, bytes, &y_raw, &y_start_raw, &y_bytes);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_size = x_bytes / sizeof(float);
	y_size = y_bytes / sizeof(float);

	float const *xf = x_raw;
	float const *xf_start = x_start_raw;
	float const *xf_end = xf_start + x_size;
	float *yf = y_raw;
	float *yf_start = y_start_raw;
	float *yf_end = yf_start + y_size;

	while (remaining_samples) {
		source_samples_without_wrap = xf_end - xf;
		samples_without_wrap = yf_end - yf;
		samples_without_wrap = MIN(samples_without_wrap, source_samples_without_wrap);
		samples_without_wrap = MIN(samples_without_wrap, remaining_samples);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const float32x4_t vgain = vdupq_n_f32(gain);

		for (; i + 4 <= samples_without_wrap; i += 4)
			vst1q_f32(yf + i, vmulq_f32(vld1q_f32(xf + i), vgain));
#endif
		for (; i + 4 <= samples_without_wrap; i += 4) {
			yf[i + 0] = xf[i + 0] * gain;
			yf[i + 1] = xf[i + 1] * gain;
			yf[i + 2] = xf[i + 2] * gain;
			yf[i + 3] = xf[i + 3] * gain;
		}
		for (; i < samples_without_wrap; i++)
			yf[i] = xf[i] * gain;

		xf += samples_without_wrap;
		yf += samples_without_wrap;
		xf = (xf >= xf_end) ? xf - x_size : xf;
		yf = (yf >= yf_end) ? yf - y_size : yf;

		remaining_samples -= samples_without_wrap;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}
#endif /* CONFIG_FORMAT_FLOAT */

const struct level_multiplier_proc_fnmap level_multiplier_proc_fnmap[] = {
#if CONFIG_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, level_multiplier_s16 },
#endif
#if CONFIG_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, level_multiplier_s24 },
#endif
#if CONFIG_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, level_multiplier_s32 },
#endif
#if CONFIG_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, level_multiplier_float },
#endif
};

level_multiplier_func level_multiplier_find_proc_func(enum sof_ipc_frame src_fmt)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(level_multiplier_proc_fnmap); i++)
		if (src_fmt == level_multiplier_proc_fnmap[i].frame_fmt)
			return level_multiplier_proc_fnmap[i].level_multiplier_proc_func;

	return NULL;
}

#endif /* SOF_USE_ARM_SIMD(LEVEL_MULTIPLIER) */
