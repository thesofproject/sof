// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <ipc4/base-config.h>
#include <sof/audio/component.h>
#include <sof/lib/cold.h>
#include <module/module/base.h>
#include <sof/common.h>
#include <ipc/dai.h>
#include "copier.h"

#if SOF_USE_ARM_SIMD(COPIER)

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/pipeline.h>
#include <sof/ipc/common.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "copier_gain.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define COPIER_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define COPIER_ARM_DSP 1
#endif

LOG_MODULE_DECLARE(copier, CONFIG_SOF_LOG_LEVEL);

static inline void copier_attenuate_s32(int32_t *dst, int n, uint32_t att)
{
	int i = 0;

	if (!att)
		return;

#if defined(COPIER_ARM_NEON)
	int32x4_t vshift = vdupq_n_s32(-(int32_t)att);

	for (; i + 8 <= n; i += 8) {
		int32x4_t v0 = vld1q_s32(dst + i);
		int32x4_t v1 = vld1q_s32(dst + i + 4);

		v0 = vshlq_s32(v0, vshift);
		v1 = vshlq_s32(v1, vshift);
		vst1q_s32(dst + i, v0);
		vst1q_s32(dst + i + 4, v1);
	}
	if (i + 4 <= n) {
		int32x4_t v0 = vld1q_s32(dst + i);

		vst1q_s32(dst + i, vshlq_s32(v0, vshift));
		i += 4;
	}
#else
	for (; i + 4 <= n; i += 4) {
		dst[i] >>= att;
		dst[i + 1] >>= att;
		dst[i + 2] >>= att;
		dst[i + 3] >>= att;
	}
#endif
	for (; i < n; i++)
		dst[i] >>= att;
}

int apply_attenuation(struct comp_dev *dev, struct copier_data *cd,
		      struct comp_buffer *sink, int frame)
{
	int n;
	int nmax;
	int remaining_samples = frame * audio_stream_get_channels(&sink->stream);
	uint32_t bytes = frame * audio_stream_frame_bytes(&sink->stream);
	int32_t *dst = audio_stream_rewind_wptr_by_bytes(&sink->stream, bytes);

	/* only support attenuation in format of 32bit */
	switch (audio_stream_get_frm_fmt(&sink->stream)) {
	case SOF_IPC_FRAME_S16_LE:
		comp_err(dev, "16bit sample isn't supported by attenuation");
		return -EINVAL;
	case SOF_IPC_FRAME_S24_4LE:
	case SOF_IPC_FRAME_S32_LE:
		while (remaining_samples) {
			nmax = audio_stream_samples_without_wrap_s32(&sink->stream, dst);
			n = MIN(remaining_samples, nmax);
			copier_attenuate_s32(dst, n, cd->attenuation);
			remaining_samples -= n;
			dst = audio_stream_wrap(&sink->stream, dst + n);
		}
		return 0;
	default:
		comp_err(dev, "unsupported format %d for attenuation",
			 audio_stream_get_frm_fmt(&sink->stream));
		return -EINVAL;
	}
}

__cold void copier_gain_set_basic_params(struct comp_dev *dev,
					 struct copier_gain_params *gain_params,
					 struct ipc4_base_module_cfg *ipc4_cfg)
{
	assert_can_be_cold();

	gain_params->channels_count = ipc4_cfg->audio_fmt.channels_count;

	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++)
		gain_params->gain_coeffs[i] = UNITY_GAIN_GENERIC;
}

__cold int copier_gain_set_fade_params(struct comp_dev *dev,
				       struct copier_gain_params *gain_params,
				       struct ipc4_base_module_cfg *ipc4_cfg,
				       uint32_t fade_period, uint32_t frames)
{
	uint16_t step_i64_to_i16;

	assert_can_be_cold();

	if (fade_period == GAIN_ZERO_TRANS_MS) {
		gain_params->fade_sg_length = 0;
		return 0;
	}

	if (fade_period == GAIN_DEFAULT_FADE_PERIOD) {
		if (ipc4_cfg->audio_fmt.sampling_frequency > IPC4_FS_16000HZ)
			gain_params->fade_sg_length = frames * GAIN_DEFAULT_HQ_TRANS_MS;
		else
			gain_params->fade_sg_length = frames * GAIN_DEFAULT_LQ_TRANS_MS;
	} else {
		gain_params->fade_sg_length = frames * fade_period;
	}

	if (!gain_params->fade_sg_length)
		return 0;

	gain_params->step_i64 = INT64_MAX / gain_params->fade_sg_length;
	step_i64_to_i16 = gain_params->step_i64 >> I64_TO_I16_SHIFT;

	gain_params->step_f16 = (MAX_GAIN_COEFFS_CNT / gain_params->channels_count) *
				step_i64_to_i16;

	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++) {
		gain_params->init_gain[i] = (i / gain_params->channels_count) *
					    step_i64_to_i16;
	}

	return 0;
}

#if defined(COPIER_ARM_NEON)

static inline int16x8_t neon_scale_q10_s16x8(int16x8_t x, int16x8_t g)
{
	int32x4_t lo = vmull_s16(vget_low_s16(x), vget_low_s16(g));
	int32x4_t hi = vmull_high_s16(x, g);

	return vcombine_s16(vqrshrn_n_s32(lo, GAIN_Q10_INT_SHIFT),
			    vqrshrn_n_s32(hi, GAIN_Q10_INT_SHIFT));
}

static inline int32x4_t neon_scale_q10_s32x4(int32x4_t x, int32x4_t g)
{
	int64x2_t lo = vmull_s32(vget_low_s32(x), vget_low_s32(g));
	int64x2_t hi = vmull_high_s32(x, g);

	return vcombine_s32(vqrshrn_n_s64(lo, GAIN_Q10_INT_SHIFT),
			    vqrshrn_n_s64(hi, GAIN_Q10_INT_SHIFT));
}

static void copier_scale16_chunk(int16_t *dst, int nmax, const int16_t *gain, int nch)
{
	int i = 0;

	if (nch == 1) {
		int16_t g0 = gain[0];
		int16x8_t vg = vdupq_n_s16(g0);

		for (; i + 16 <= nmax; i += 16) {
			int16x8_t v0 = vld1q_s16(dst + i);
			int16x8_t v1 = vld1q_s16(dst + i + 8);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
			vst1q_s16(dst + i + 8, neon_scale_q10_s16x8(v1, vg));
		}
		for (; i + 8 <= nmax; i += 8) {
			int16x8_t v0 = vld1q_s16(dst + i);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
		}
		if (i + 4 <= nmax) {
			int16x4_t v0 = vld1_s16(dst + i);
			int32x4_t p0 = vmull_s16(v0, vget_low_s16(vg));

			vst1_s16(dst + i, vqrshrn_n_s32(p0, GAIN_Q10_INT_SHIFT));
			i += 4;
		}
		for (; i < nmax; i++)
			dst[i] = q_multsr_sat_16x16(dst[i], g0, GAIN_Q10_INT_SHIFT);
	} else if (nch == 2) {
		int16_t g0 = gain[0];
		int16_t g1 = gain[1];
		uint32_t gpair = ((uint32_t)(uint16_t)g1 << 16) | (uint16_t)g0;
		int16x8_t vg = vreinterpretq_s16_u32(vdupq_n_u32(gpair));

		for (; i + 16 <= nmax; i += 16) {
			int16x8_t v0 = vld1q_s16(dst + i);
			int16x8_t v1 = vld1q_s16(dst + i + 8);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
			vst1q_s16(dst + i + 8, neon_scale_q10_s16x8(v1, vg));
		}
		for (; i + 8 <= nmax; i += 8) {
			int16x8_t v0 = vld1q_s16(dst + i);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
		}
		if (i + 4 <= nmax) {
			int16x4_t v0 = vld1_s16(dst + i);
			int32x4_t p0 = vmull_s16(v0, vget_low_s16(vg));

			vst1_s16(dst + i, vqrshrn_n_s32(p0, GAIN_Q10_INT_SHIFT));
			i += 4;
		}
		for (; i + 2 <= nmax; i += 2) {
			dst[i] = q_multsr_sat_16x16(dst[i], g0, GAIN_Q10_INT_SHIFT);
			dst[i + 1] = q_multsr_sat_16x16(dst[i + 1], g1, GAIN_Q10_INT_SHIFT);
		}
		if (i < nmax)
			dst[i] = q_multsr_sat_16x16(dst[i], g0, GAIN_Q10_INT_SHIFT);
	} else if (nch == 4) {
		int16x4_t vg4 = vld1_s16(gain);
		int16x8_t vg = vcombine_s16(vg4, vg4);

		for (; i + 16 <= nmax; i += 16) {
			int16x8_t v0 = vld1q_s16(dst + i);
			int16x8_t v1 = vld1q_s16(dst + i + 8);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
			vst1q_s16(dst + i + 8, neon_scale_q10_s16x8(v1, vg));
		}
		for (; i + 8 <= nmax; i += 8) {
			int16x8_t v0 = vld1q_s16(dst + i);

			vst1q_s16(dst + i, neon_scale_q10_s16x8(v0, vg));
		}
		if (i + 4 <= nmax) {
			int16x4_t v0 = vld1_s16(dst + i);
			int32x4_t p0 = vmull_s16(v0, vg4);

			vst1_s16(dst + i, vqrshrn_n_s32(p0, GAIN_Q10_INT_SHIFT));
			i += 4;
		}
		for (int k = 0; i < nmax; i++, k++)
			dst[i] = q_multsr_sat_16x16(dst[i], gain[k], GAIN_Q10_INT_SHIFT);
	} else if (nch == 3) {
		int16x8_t vg0 = vdupq_n_s16(gain[0]);
		int16x8_t vg1 = vdupq_n_s16(gain[1]);
		int16x8_t vg2 = vdupq_n_s16(gain[2]);

		for (; i + 24 <= nmax; i += 24) {
			int16x8x3_t v = vld3q_s16(dst + i);

			v.val[0] = neon_scale_q10_s16x8(v.val[0], vg0);
			v.val[1] = neon_scale_q10_s16x8(v.val[1], vg1);
			v.val[2] = neon_scale_q10_s16x8(v.val[2], vg2);
			vst3q_s16(dst + i, v);
		}
		for (; i + 3 <= nmax; i += 3) {
			dst[i] = q_multsr_sat_16x16(dst[i], gain[0], GAIN_Q10_INT_SHIFT);
			dst[i + 1] = q_multsr_sat_16x16(dst[i + 1], gain[1], GAIN_Q10_INT_SHIFT);
			dst[i + 2] = q_multsr_sat_16x16(dst[i + 2], gain[2], GAIN_Q10_INT_SHIFT);
		}
		for (int k = 0; i < nmax; i++, k++)
			dst[i] = q_multsr_sat_16x16(dst[i], gain[k], GAIN_Q10_INT_SHIFT);
	} else {
		for (int j = 0; j < nch; j++) {
			int16_t g = gain[j];

			for (i = j; i < nmax; i += nch)
				dst[i] = q_multsr_sat_16x16(dst[i], g, GAIN_Q10_INT_SHIFT);
		}
	}
}

static void copier_scale32_chunk(int32_t *dst, int nmax, const int16_t *gain, int nch)
{
	int i = 0;

	if (nch == 1) {
		int32_t g0 = gain[0];
		int32x4_t vg = vdupq_n_s32(g0);

		for (; i + 8 <= nmax; i += 8) {
			int32x4_t v0 = vld1q_s32(dst + i);
			int32x4_t v1 = vld1q_s32(dst + i + 4);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			vst1q_s32(dst + i + 4, neon_scale_q10_s32x4(v1, vg));
		}
		if (i + 4 <= nmax) {
			int32x4_t v0 = vld1q_s32(dst + i);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			i += 4;
		}
		for (; i < nmax; i++)
			dst[i] = q_multsr_sat_32x32(dst[i], g0, GAIN_Q10_INT_SHIFT);
	} else if (nch == 2) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
		int32_t gp[4] = { g0, g1, g0, g1 };
		int32x4_t vg = vld1q_s32(gp);

		for (; i + 8 <= nmax; i += 8) {
			int32x4_t v0 = vld1q_s32(dst + i);
			int32x4_t v1 = vld1q_s32(dst + i + 4);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			vst1q_s32(dst + i + 4, neon_scale_q10_s32x4(v1, vg));
		}
		if (i + 4 <= nmax) {
			int32x4_t v0 = vld1q_s32(dst + i);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			i += 4;
		}
		for (; i + 2 <= nmax; i += 2) {
			dst[i] = q_multsr_sat_32x32(dst[i], g0, GAIN_Q10_INT_SHIFT);
			dst[i + 1] = q_multsr_sat_32x32(dst[i + 1], g1, GAIN_Q10_INT_SHIFT);
		}
		if (i < nmax)
			dst[i] = q_multsr_sat_32x32(dst[i], g0, GAIN_Q10_INT_SHIFT);
	} else if (nch == 4) {
		int32_t gp[4] = { gain[0], gain[1], gain[2], gain[3] };
		int32x4_t vg = vld1q_s32(gp);

		for (; i + 8 <= nmax; i += 8) {
			int32x4_t v0 = vld1q_s32(dst + i);
			int32x4_t v1 = vld1q_s32(dst + i + 4);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			vst1q_s32(dst + i + 4, neon_scale_q10_s32x4(v1, vg));
		}
		if (i + 4 <= nmax) {
			int32x4_t v0 = vld1q_s32(dst + i);

			vst1q_s32(dst + i, neon_scale_q10_s32x4(v0, vg));
			i += 4;
		}
		for (int k = 0; i < nmax; i++, k++)
			dst[i] = q_multsr_sat_32x32(dst[i], gain[k], GAIN_Q10_INT_SHIFT);
	} else if (nch == 3) {
		int32x4_t vg0 = vdupq_n_s32(gain[0]);
		int32x4_t vg1 = vdupq_n_s32(gain[1]);
		int32x4_t vg2 = vdupq_n_s32(gain[2]);

		for (; i + 12 <= nmax; i += 12) {
			int32x4x3_t v = vld3q_s32(dst + i);

			v.val[0] = neon_scale_q10_s32x4(v.val[0], vg0);
			v.val[1] = neon_scale_q10_s32x4(v.val[1], vg1);
			v.val[2] = neon_scale_q10_s32x4(v.val[2], vg2);
			vst3q_s32(dst + i, v);
		}
		for (; i + 3 <= nmax; i += 3) {
			dst[i] = q_multsr_sat_32x32(dst[i], gain[0], GAIN_Q10_INT_SHIFT);
			dst[i + 1] = q_multsr_sat_32x32(dst[i + 1], gain[1], GAIN_Q10_INT_SHIFT);
			dst[i + 2] = q_multsr_sat_32x32(dst[i + 2], gain[2], GAIN_Q10_INT_SHIFT);
		}
		for (int k = 0; i < nmax; i++, k++)
			dst[i] = q_multsr_sat_32x32(dst[i], gain[k], GAIN_Q10_INT_SHIFT);
	} else {
		for (int j = 0; j < nch; j++) {
			int32_t g = gain[j];

			for (i = j; i < nmax; i += nch)
				dst[i] = q_multsr_sat_32x32(dst[i], g, GAIN_Q10_INT_SHIFT);
		}
	}
}

#else /* ARMv7E-M / ARMv8-M DSP and ARM32 fallback */

static inline bool copier_gains_non_sat(const int16_t *gain, int nch)
{
	for (int j = 0; j < nch; j++) {
		if ((uint32_t)(int32_t)gain[j] > UNITY_GAIN_GENERIC)
			return false;
	}
	return true;
}

static __always_inline int16_t copier_scale16_sat(int16_t x, int16_t g)
{
	int32_t p = ((int32_t)x * g + (1 << (GAIN_Q10_INT_SHIFT - 1))) >> GAIN_Q10_INT_SHIFT;

#if defined(COPIER_ARM_DSP)
	return arm_sat_s16(p);
#else
	return sat_int16(p);
#endif
}

static __always_inline int32_t copier_scale32_sat(int32_t x, int32_t g)
{
	int64_t p = ((int64_t)x * g + (1 << (GAIN_Q10_INT_SHIFT - 1))) >> GAIN_Q10_INT_SHIFT;
	int32_t lo = (int32_t)p;
	int32_t hi = (int32_t)(p >> 32);

	if (hi != (lo >> 31))
		return (int32_t)(0x7fffffffU ^ (uint32_t)(hi >> 31));
	return lo;
}

#if defined(COPIER_ARM_DSP)
static __always_inline uint32_t dsp_scale16_pair_nosat(uint32_t s, uint32_t gpair)
{
	int32_t p0 = (arm_smulbb((int32_t)s, (int32_t)gpair) + 512) >> GAIN_Q10_INT_SHIFT;
	int32_t p1 = (arm_smultt((int32_t)s, (int32_t)gpair) + 512) >> GAIN_Q10_INT_SHIFT;

	return arm_pkhbt((uint32_t)p0, (uint32_t)p1, 16);
}

static __always_inline uint32_t dsp_scale16_pair_sat(uint32_t s, uint32_t gpair)
{
	int16_t p0 = arm_sat_s16((arm_smulbb((int32_t)s, (int32_t)gpair) + 512) >>
				 GAIN_Q10_INT_SHIFT);
	int16_t p1 = arm_sat_s16((arm_smultt((int32_t)s, (int32_t)gpair) + 512) >>
				 GAIN_Q10_INT_SHIFT);

	return arm_pkhbt((uint32_t)(uint16_t)p0, (uint32_t)(uint16_t)p1, 16);
}
#endif

static void copier_scale16_chunk(int16_t *dst, int nmax, const int16_t *gain, int nch)
{
	bool non_sat = copier_gains_non_sat(gain, nch);
	int i = 0;

	if (nch == 1) {
		int32_t g0 = gain[0];
#if defined(COPIER_ARM_DSP)
		uint32_t gp = ((uint32_t)(uint16_t)g0 << 16) | (uint16_t)g0;

		if ((((uintptr_t)dst & 3U) == 0) && nmax >= 2) {
			if (__builtin_expect(non_sat, 1)) {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_nosat(s0, gp);
					s1 = dsp_scale16_pair_nosat(s1, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
				if (i + 2 <= nmax) {
					uint32_t s0;

					memcpy(&s0, dst + i, sizeof(s0));
					s0 = dsp_scale16_pair_nosat(s0, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					i += 2;
				}
			} else {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_sat(s0, gp);
					s1 = dsp_scale16_pair_sat(s1, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
				if (i + 2 <= nmax) {
					uint32_t s0;

					memcpy(&s0, dst + i, sizeof(s0));
					s0 = dsp_scale16_pair_sat(s0, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					i += 2;
				}
			}
		}
#endif
		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int16_t)((dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int16_t)((dst[i + 3] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i < nmax; i++)
				dst[i] = copier_scale16_sat(dst[i], (int16_t)g0);
		}
	} else if (nch == 2) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
#if defined(COPIER_ARM_DSP)
		uint32_t gp = ((uint32_t)(uint16_t)g1 << 16) | (uint16_t)g0;

		if ((((uintptr_t)dst & 3U) == 0) && nmax >= 2) {
			if (__builtin_expect(non_sat, 1)) {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_nosat(s0, gp);
					s1 = dsp_scale16_pair_nosat(s1, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
				if (i + 2 <= nmax) {
					uint32_t s0;

					memcpy(&s0, dst + i, sizeof(s0));
					s0 = dsp_scale16_pair_nosat(s0, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					i += 2;
				}
			} else {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_sat(s0, gp);
					s1 = dsp_scale16_pair_sat(s1, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
				if (i + 2 <= nmax) {
					uint32_t s0;

					memcpy(&s0, dst + i, sizeof(s0));
					s0 = dsp_scale16_pair_sat(s0, gp);
					memcpy(dst + i, &s0, sizeof(s0));
					i += 2;
				}
			}
		}
#endif
		if (__builtin_expect(non_sat, 1)) {
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = copier_scale16_sat(dst[i], (int16_t)g0);
				dst[i + 1] = copier_scale16_sat(dst[i + 1], (int16_t)g1);
			}
			if (i < nmax)
				dst[i] = copier_scale16_sat(dst[i], (int16_t)g0);
		}
	} else if (nch == 4) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
		int32_t g2 = gain[2];
		int32_t g3 = gain[3];
#if defined(COPIER_ARM_DSP)
		uint32_t gp01 = ((uint32_t)(uint16_t)g1 << 16) | (uint16_t)g0;
		uint32_t gp23 = ((uint32_t)(uint16_t)g3 << 16) | (uint16_t)g2;

		if ((((uintptr_t)dst & 3U) == 0) && nmax >= 4) {
			if (__builtin_expect(non_sat, 1)) {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_nosat(s0, gp01);
					s1 = dsp_scale16_pair_nosat(s1, gp23);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
			} else {
				for (; i + 4 <= nmax; i += 4) {
					uint32_t s0, s1;

					memcpy(&s0, dst + i, sizeof(s0));
					memcpy(&s1, dst + i + 2, sizeof(s1));
					s0 = dsp_scale16_pair_sat(s0, gp01);
					s1 = dsp_scale16_pair_sat(s1, gp23);
					memcpy(dst + i, &s0, sizeof(s0));
					memcpy(dst + i + 2, &s1, sizeof(s1));
				}
			}
		}
#endif
		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int16_t)((dst[i + 2] * g2 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int16_t)((dst[i + 3] * g3 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = (int16_t)((dst[i] * gain[k] + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = copier_scale16_sat(dst[i], (int16_t)g0);
				dst[i + 1] = copier_scale16_sat(dst[i + 1], (int16_t)g1);
				dst[i + 2] = copier_scale16_sat(dst[i + 2], (int16_t)g2);
				dst[i + 3] = copier_scale16_sat(dst[i + 3], (int16_t)g3);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = copier_scale16_sat(dst[i], gain[k]);
		}
	} else {
		for (int j = 0; j < nch; j++) {
			int16_t g = gain[j];

			if ((uint32_t)(int32_t)g <= UNITY_GAIN_GENERIC) {
				for (i = j; i < nmax; i += nch)
					dst[i] = (int16_t)(((int32_t)dst[i] * g + 512) >>
							   GAIN_Q10_INT_SHIFT);
			} else {
				for (i = j; i < nmax; i += nch)
					dst[i] = copier_scale16_sat(dst[i], g);
			}
		}
	}
}

static void copier_scale32_chunk(int32_t *dst, int nmax, const int16_t *gain, int nch)
{
	bool non_sat = copier_gains_non_sat(gain, nch);
	int i = 0;

	if (nch == 1) {
		int32_t g0 = gain[0];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = copier_scale32_sat(dst[i], g0);
				dst[i + 1] = copier_scale32_sat(dst[i + 1], g0);
				dst[i + 2] = copier_scale32_sat(dst[i + 2], g0);
				dst[i + 3] = copier_scale32_sat(dst[i + 3], g0);
			}
			for (; i < nmax; i++)
				dst[i] = copier_scale32_sat(dst[i], g0);
		}
	} else if (nch == 2) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = copier_scale32_sat(dst[i], g0);
				dst[i + 1] = copier_scale32_sat(dst[i + 1], g1);
				dst[i + 2] = copier_scale32_sat(dst[i + 2], g0);
				dst[i + 3] = copier_scale32_sat(dst[i + 3], g1);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = copier_scale32_sat(dst[i], g0);
				dst[i + 1] = copier_scale32_sat(dst[i + 1], g1);
			}
			if (i < nmax)
				dst[i] = copier_scale32_sat(dst[i], g0);
		}
	} else if (nch == 4) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
		int32_t g2 = gain[2];
		int32_t g3 = gain[3];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g2 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g3 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = (int32_t)(((int64_t)dst[i] * gain[k] + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = copier_scale32_sat(dst[i], g0);
				dst[i + 1] = copier_scale32_sat(dst[i + 1], g1);
				dst[i + 2] = copier_scale32_sat(dst[i + 2], g2);
				dst[i + 3] = copier_scale32_sat(dst[i + 3], g3);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = copier_scale32_sat(dst[i], gain[k]);
		}
	} else {
		for (int j = 0; j < nch; j++) {
			int32_t g = gain[j];

			if ((uint32_t)g <= UNITY_GAIN_GENERIC) {
				for (i = j; i < nmax; i += nch)
					dst[i] = (int32_t)(((int64_t)dst[i] * g + 512) >>
							   GAIN_Q10_INT_SHIFT);
			} else {
				for (i = j; i < nmax; i += nch)
					dst[i] = copier_scale32_sat(dst[i], g);
			}
		}
	}
}

#endif /* COPIER_ARM_NEON */

static inline void copier_calc_trans_gains(const struct copier_gain_params *gain_params,
					   int nch, int16_t *eff_gain)
{
	int16_t gain_env_i16 = gain_params->gain_env >> I64_TO_I16_SHIFT;

	for (int j = 0; j < nch; j++) {
		int16_t env = gain_env_i16 + gain_params->init_gain[j];
		int16_t env_sq = q_multsr_16x16(env, env, 15);

		eff_gain[j] = q_multsr_16x16(gain_params->gain_coeffs[j], env_sq, 15);
	}
}

int copier_gain_input16(struct comp_buffer *buff, enum copier_gain_state state,
			enum copier_gain_envelope_dir dir,
			struct copier_gain_params *gain_params, uint32_t frames)
{
	int16_t *dst = audio_stream_get_rptr(&buff->stream);
	const int nch = audio_stream_get_channels(&buff->stream);
	int samples = frames * nch;
	int16_t eff_gain[MAX_GAIN_COEFFS_CNT];
	int nmax;

	if (nch <= 0 || nch > MAX_GAIN_COEFFS_CNT)
		return -EINVAL;

	switch (state) {
	case STATIC_GAIN:
		if (gain_params->unity_gain)
			return 0;

		while (samples) {
			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale16_chunk(dst, nmax, gain_params->gain_coeffs, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case MUTE:
		while (samples) {
			size_t zeroed_bytes;

			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			zeroed_bytes = nmax * sizeof(int16_t);
			memset_s(dst, zeroed_bytes, 0, zeroed_bytes);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case TRANS_GAIN:
		copier_calc_trans_gains(gain_params, nch, eff_gain);
		while (samples) {
			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale16_chunk(dst, nmax, eff_gain, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	}

	if (state == MUTE) {
		gain_params->silence_sg_count += frames;
	} else if (state == TRANS_GAIN) {
		gain_params->fade_in_sg_count += frames;
		if (dir == GAIN_ADD)
			gain_params->gain_env += gain_params->step_i64 * frames;
		else
			gain_params->gain_env -= gain_params->step_i64 * frames;
	}

	return 0;
}

int copier_gain_input32(struct comp_buffer *buff, enum copier_gain_state state,
			enum copier_gain_envelope_dir dir,
			struct copier_gain_params *gain_params, uint32_t frames)
{
	int32_t *dst = audio_stream_get_rptr(&buff->stream);
	const int nch = audio_stream_get_channels(&buff->stream);
	int samples = frames * nch;
	int16_t eff_gain[MAX_GAIN_COEFFS_CNT];
	int nmax;

	if (nch <= 0 || nch > MAX_GAIN_COEFFS_CNT)
		return -EINVAL;

	switch (state) {
	case STATIC_GAIN:
		if (gain_params->unity_gain)
			return 0;

		while (samples) {
			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale32_chunk(dst, nmax, gain_params->gain_coeffs, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case MUTE:
		while (samples) {
			size_t zeroed_bytes;

			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			zeroed_bytes = nmax * sizeof(int32_t);
			memset_s(dst, zeroed_bytes, 0, zeroed_bytes);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case TRANS_GAIN:
		copier_calc_trans_gains(gain_params, nch, eff_gain);
		while (samples) {
			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale32_chunk(dst, nmax, eff_gain, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	}

	if (state == MUTE) {
		gain_params->silence_sg_count += frames;
	} else if (state == TRANS_GAIN) {
		gain_params->fade_in_sg_count += frames;
		if (dir == GAIN_ADD)
			gain_params->gain_env += gain_params->step_i64 * frames;
		else
			gain_params->gain_env -= gain_params->step_i64 * frames;
	}

	return 0;
}

bool copier_is_unity_gain(struct copier_gain_params *gain_params)
{
	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++) {
		if (gain_params->gain_coeffs[i] != UNITY_GAIN_GENERIC)
			return false;
	}
	return true;
}

#endif /* SOF_USE_ARM_SIMD(COPIER) */
