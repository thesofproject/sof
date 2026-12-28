// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <sof/common.h>
#include <sof/audio/arm_simd.h>
#include <sof/lib/string.h>
#include <zephyr/sys/__assert.h>

#include "mixin_mixout.h"

#if SOF_USE_ARM_SIMD(MIXIN_MIXOUT)

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static inline int32_t mixin_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

#if CONFIG_FORMAT_S16LE
static void mix_s16(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
		    const struct cir_buf_ptr *source,
		    int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	int16_t *dst = (int16_t *)sink->ptr + start_sample;
	const int16_t *src = source->ptr;

	(void)gain;
	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int16_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int16_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		for (; i + 8 <= n; i += 8) {
			int16x8_t vd = vld1q_s16(dst + i);
			int16x8_t vs = vld1q_s16(src + i);

			vst1q_s16(dst + i, vqaddq_s16(vd, vs));
		}
		if (i + 4 <= n) {
			int16x4_t vd = vld1_s16(dst + i);
			int16x4_t vs = vld1_s16(src + i);

			vst1_s16(dst + i, vqadd_s16(vd, vs));
			i += 4;
		}
#elif defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
		if (n > 0 &&
		    (((uintptr_t)dst & 3U) == 2U) &&
		    (((uintptr_t)src & 3U) == 2U)) {
			dst[0] = arm_sat_s16((int32_t)dst[0] + (int32_t)src[0]);
			i = 1;
		}
		if ((((uintptr_t)(dst + i) | (uintptr_t)(src + i)) & 3U) == 0U) {
			for (; i + 4 <= n; i += 4) {
				uint32_t d01 = *(uint32_t *)(dst + i);
				uint32_t s01 = *(const uint32_t *)(src + i);
				uint32_t d23 = *(uint32_t *)(dst + i + 2);
				uint32_t s23 = *(const uint32_t *)(src + i + 2);

				*(uint32_t *)(dst + i) = arm_qadd16(d01, s01);
				*(uint32_t *)(dst + i + 2) = arm_qadd16(d23, s23);
			}
			if (i + 2 <= n) {
				uint32_t d01 = *(uint32_t *)(dst + i);
				uint32_t s01 = *(const uint32_t *)(src + i);

				*(uint32_t *)(dst + i) = arm_qadd16(d01, s01);
				i += 2;
			}
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = arm_sat_s16((int32_t)dst[i + 0] + (int32_t)src[i + 0]);
			dst[i + 1] = arm_sat_s16((int32_t)dst[i + 1] + (int32_t)src[i + 1]);
			dst[i + 2] = arm_sat_s16((int32_t)dst[i + 2] + (int32_t)src[i + 2]);
			dst[i + 3] = arm_sat_s16((int32_t)dst[i + 3] + (int32_t)src[i + 3]);
		}
		for (; i < n; i++)
			dst[i] = arm_sat_s16((int32_t)dst[i] + (int32_t)src[i]);

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int16_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int16_t *)sink->buf_end - dst;
		n = MIN(n, nmax);
		memcpy_s(dst, n * sizeof(int16_t), src, n * sizeof(int16_t));
		dst += n;
		src += n;
	}
}

static inline int32_t mixin_s16_mul_gain(int16_t s, int32_t gain)
{
#if defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
	if (__builtin_expect(gain <= INT16_MAX, 1))
		return arm_smulbb(s, gain) >> IPC4_MIXIN_GAIN_SHIFT;
#endif
	return ((int32_t)s * gain) >> IPC4_MIXIN_GAIN_SHIFT;
}

static void mix_s16_gain(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
			 const struct cir_buf_ptr *source,
			 int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	const int32_t g32 = gain;
	int16_t *dst = (int16_t *)sink->ptr + start_sample;
	const int16_t *src = source->ptr;

	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int16_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int16_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x4_t vgain = vdupq_n_s32(g32);

		for (; i + 8 <= n; i += 8) {
			int16x8_t vs = vld1q_s16(src + i);
			int16x8_t vd = vld1q_s16(dst + i);
			int32x4_t gl = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_low_s16(vs)), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int32x4_t gh = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_high_s16(vs)), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int16x4_t rl = vqmovn_s32(vaddq_s32(vmovl_s16(vget_low_s16(vd)), gl));
			int16x4_t rh = vqmovn_s32(vaddq_s32(vmovl_s16(vget_high_s16(vd)), gh));

			vst1q_s16(dst + i, vcombine_s16(rl, rh));
		}
		if (i + 4 <= n) {
			int32x4_t g = vshrq_n_s32(vmulq_s32(vmovl_s16(vld1_s16(src + i)), vgain),
						  IPC4_MIXIN_GAIN_SHIFT);
			int32x4_t d = vmovl_s16(vld1_s16(dst + i));

			vst1_s16(dst + i, vqmovn_s32(vaddq_s32(d, g)));
			i += 4;
		}
#endif
		for (; i + 4 <= n; i += 4) {
			int32_t g0 = mixin_s16_mul_gain(src[i + 0], g32);
			int32_t g1 = mixin_s16_mul_gain(src[i + 1], g32);
			int32_t g2 = mixin_s16_mul_gain(src[i + 2], g32);
			int32_t g3 = mixin_s16_mul_gain(src[i + 3], g32);

			dst[i + 0] = arm_sat_s16((int32_t)dst[i + 0] + g0);
			dst[i + 1] = arm_sat_s16((int32_t)dst[i + 1] + g1);
			dst[i + 2] = arm_sat_s16((int32_t)dst[i + 2] + g2);
			dst[i + 3] = arm_sat_s16((int32_t)dst[i + 3] + g3);
		}
		for (; i < n; i++)
			dst[i] = arm_sat_s16((int32_t)dst[i] + mixin_s16_mul_gain(src[i], g32));

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int16_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int16_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x4_t vgain = vdupq_n_s32(g32);

		for (; i + 8 <= n; i += 8) {
			int16x8_t vs = vld1q_s16(src + i);
			int32x4_t gl = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_low_s16(vs)), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int32x4_t gh = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_high_s16(vs)), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);

			vst1q_s16(dst + i, vcombine_s16(vqmovn_s32(gl), vqmovn_s32(gh)));
		}
		if (i + 4 <= n) {
			int32x4_t g = vshrq_n_s32(vmulq_s32(vmovl_s16(vld1_s16(src + i)), vgain),
						  IPC4_MIXIN_GAIN_SHIFT);

			vst1_s16(dst + i, vqmovn_s32(g));
			i += 4;
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = arm_sat_s16(mixin_s16_mul_gain(src[i + 0], g32));
			dst[i + 1] = arm_sat_s16(mixin_s16_mul_gain(src[i + 1], g32));
			dst[i + 2] = arm_sat_s16(mixin_s16_mul_gain(src[i + 2], g32));
			dst[i + 3] = arm_sat_s16(mixin_s16_mul_gain(src[i + 3], g32));
		}
		for (; i < n; i++)
			dst[i] = arm_sat_s16(mixin_s16_mul_gain(src[i], g32));

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_S16LE */

#if CONFIG_FORMAT_S24LE
static void mix_s24(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
		    const struct cir_buf_ptr *source,
		    int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	int32_t *dst = (int32_t *)sink->ptr + start_sample;
	const int32_t *src = source->ptr;

	(void)gain;
	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		for (; i + 4 <= n; i += 4) {
			int32x4_t vd = vshlq_n_s32(vld1q_s32(dst + i), 8);
			int32x4_t vs = vshlq_n_s32(vld1q_s32(src + i), 8);

			vst1q_s32(dst + i, vshrq_n_s32(vqaddq_s32(vd, vs), 8));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = arm_sat_s24(mixin_sext24(dst[i + 0]) +
						 mixin_sext24(src[i + 0]));
			dst[i + 1] = arm_sat_s24(mixin_sext24(dst[i + 1]) +
						 mixin_sext24(src[i + 1]));
			dst[i + 2] = arm_sat_s24(mixin_sext24(dst[i + 2]) +
						 mixin_sext24(src[i + 2]));
			dst[i + 3] = arm_sat_s24(mixin_sext24(dst[i + 3]) +
						 mixin_sext24(src[i + 3]));
		}
		for (; i < n; i++)
			dst[i] = arm_sat_s24(mixin_sext24(dst[i]) + mixin_sext24(src[i]));

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);
		memcpy_s(dst, n * sizeof(int32_t), src, n * sizeof(int32_t));
		dst += n;
		src += n;
	}
}

static void mix_s24_gain(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
			 const struct cir_buf_ptr *source,
			 int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	const int32_t g32 = gain;
	int32_t *dst = (int32_t *)sink->ptr + start_sample;
	const int32_t *src = source->ptr;

	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(g32);
		const int32x4_t vmin24 = vdupq_n_s32(INT24_MINVALUE);
		const int32x4_t vmax24 = vdupq_n_s32(INT24_MAXVALUE);

		for (; i + 4 <= n; i += 4) {
			int32x4_t vs = vshrq_n_s32(vshlq_n_s32(vld1q_s32(src + i), 8), 8);
			int32x4_t vd = vshrq_n_s32(vshlq_n_s32(vld1q_s32(dst + i), 8), 8);
			int64x2_t pl = vshrq_n_s64(vmull_s32(vget_low_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int64x2_t ph = vshrq_n_s64(vmull_s32(vget_high_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int32x4_t vg = vcombine_s32(vmovn_s64(pl), vmovn_s64(ph));
			int32x4_t sum = vaddq_s32(vd, vg);

			vst1q_s32(dst + i, vminq_s32(vmaxq_s32(sum, vmin24), vmax24));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			int32_t g0 = (int32_t)(((int64_t)mixin_sext24(src[i + 0]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g1 = (int32_t)(((int64_t)mixin_sext24(src[i + 1]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g2 = (int32_t)(((int64_t)mixin_sext24(src[i + 2]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g3 = (int32_t)(((int64_t)mixin_sext24(src[i + 3]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);

			dst[i + 0] = arm_sat_s24(mixin_sext24(dst[i + 0]) + g0);
			dst[i + 1] = arm_sat_s24(mixin_sext24(dst[i + 1]) + g1);
			dst[i + 2] = arm_sat_s24(mixin_sext24(dst[i + 2]) + g2);
			dst[i + 3] = arm_sat_s24(mixin_sext24(dst[i + 3]) + g3);
		}
		for (; i < n; i++) {
			int32_t g = (int32_t)(((int64_t)mixin_sext24(src[i]) * g32) >>
					      IPC4_MIXIN_GAIN_SHIFT);

			dst[i] = arm_sat_s24(mixin_sext24(dst[i]) + g);
		}
		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(g32);

		for (; i + 4 <= n; i += 4) {
			int32x4_t vs = vshrq_n_s32(vshlq_n_s32(vld1q_s32(src + i), 8), 8);
			int64x2_t pl = vshrq_n_s64(vmull_s32(vget_low_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int64x2_t ph = vshrq_n_s64(vmull_s32(vget_high_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);

			vst1q_s32(dst + i, vcombine_s32(vmovn_s64(pl), vmovn_s64(ph)));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = (int32_t)(((int64_t)mixin_sext24(src[i + 0]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 1] = (int32_t)(((int64_t)mixin_sext24(src[i + 1]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 2] = (int32_t)(((int64_t)mixin_sext24(src[i + 2]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 3] = (int32_t)(((int64_t)mixin_sext24(src[i + 3]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
		}
		for (; i < n; i++)
			dst[i] = (int32_t)(((int64_t)mixin_sext24(src[i]) * g32) >>
					   IPC4_MIXIN_GAIN_SHIFT);

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S32LE
static void mix_s32(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
		    const struct cir_buf_ptr *source,
		    int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	int32_t *dst = (int32_t *)sink->ptr + start_sample;
	const int32_t *src = source->ptr;

	(void)gain;
	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		for (; i + 4 <= n; i += 4) {
			int32x4_t vd = vld1q_s32(dst + i);
			int32x4_t vs = vld1q_s32(src + i);

			vst1q_s32(dst + i, vqaddq_s32(vd, vs));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = arm_qadd(dst[i + 0], src[i + 0]);
			dst[i + 1] = arm_qadd(dst[i + 1], src[i + 1]);
			dst[i + 2] = arm_qadd(dst[i + 2], src[i + 2]);
			dst[i + 3] = arm_qadd(dst[i + 3], src[i + 3]);
		}
		for (; i < n; i++)
			dst[i] = arm_qadd(dst[i], src[i]);

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);
		memcpy_s(dst, n * sizeof(int32_t), src, n * sizeof(int32_t));
		dst += n;
		src += n;
	}
}

static void mix_s32_gain(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
			 const struct cir_buf_ptr *source,
			 int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	const int32_t g32 = gain;
	int32_t *dst = (int32_t *)sink->ptr + start_sample;
	const int32_t *src = source->ptr;

	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);

		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(g32);

		for (; i + 4 <= n; i += 4) {
			int32x4_t vs = vld1q_s32(src + i);
			int32x4_t vd = vld1q_s32(dst + i);
			int64x2_t pl = vshrq_n_s64(vmull_s32(vget_low_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int64x2_t ph = vshrq_n_s64(vmull_s32(vget_high_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int64x2_t sl = vaddw_s32(pl, vget_low_s32(vd));
			int64x2_t sh = vaddw_s32(ph, vget_high_s32(vd));

			vst1q_s32(dst + i, vcombine_s32(vqmovn_s64(sl), vqmovn_s64(sh)));
		}
#endif
		if (__builtin_expect(gain <= IPC4_MIXIN_UNITY_GAIN, 1)) {
			for (; i + 4 <= n; i += 4) {
				int32_t g0 = (int32_t)(((int64_t)src[i + 0] * g32) >>
						       IPC4_MIXIN_GAIN_SHIFT);
				int32_t g1 = (int32_t)(((int64_t)src[i + 1] * g32) >>
						       IPC4_MIXIN_GAIN_SHIFT);
				int32_t g2 = (int32_t)(((int64_t)src[i + 2] * g32) >>
						       IPC4_MIXIN_GAIN_SHIFT);
				int32_t g3 = (int32_t)(((int64_t)src[i + 3] * g32) >>
						       IPC4_MIXIN_GAIN_SHIFT);

				dst[i + 0] = arm_qadd(dst[i + 0], g0);
				dst[i + 1] = arm_qadd(dst[i + 1], g1);
				dst[i + 2] = arm_qadd(dst[i + 2], g2);
				dst[i + 3] = arm_qadd(dst[i + 3], g3);
			}
			for (; i < n; i++) {
				int32_t g = (int32_t)(((int64_t)src[i] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);

				dst[i] = arm_qadd(dst[i], g);
			}
		} else {
			for (; i < n; i++)
				dst[i] = arm_sat_q31((int64_t)dst[i] +
						     (((int64_t)src[i] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT));
		}
		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const int32_t *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (int32_t *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const int32x2_t vgain = vdup_n_s32(g32);

		for (; i + 4 <= n; i += 4) {
			int32x4_t vs = vld1q_s32(src + i);
			int64x2_t pl = vshrq_n_s64(vmull_s32(vget_low_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);
			int64x2_t ph = vshrq_n_s64(vmull_s32(vget_high_s32(vs), vgain),
						   IPC4_MIXIN_GAIN_SHIFT);

			vst1q_s32(dst + i, vcombine_s32(vmovn_s64(pl), vmovn_s64(ph)));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = (int32_t)(((int64_t)src[i + 0] * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 1] = (int32_t)(((int64_t)src[i + 1] * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 2] = (int32_t)(((int64_t)src[i + 2] * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 3] = (int32_t)(((int64_t)src[i + 3] * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
		}
		for (; i < n; i++)
			dst[i] = (int32_t)(((int64_t)src[i] * g32) >> IPC4_MIXIN_GAIN_SHIFT);

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_FLOAT
static void mix_float(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
		      const struct cir_buf_ptr *source,
		      int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	float *dst = (float *)sink->ptr + start_sample;
	const float *src = (const float *)source->ptr;

	(void)gain;
	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const float *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (float *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		for (; i + 4 <= n; i += 4) {
			float32x4_t vd = vld1q_f32(dst + i);
			float32x4_t vs = vld1q_f32(src + i);

			vst1q_f32(dst + i, vaddq_f32(vd, vs));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] += src[i + 0];
			dst[i + 1] += src[i + 1];
			dst[i + 2] += src[i + 2];
			dst[i + 3] += src[i + 3];
		}
		for (; i < n; i++)
			dst[i] += src[i];

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const float *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (float *)sink->buf_end - dst;
		n = MIN(n, nmax);
		memcpy_s(dst, n * sizeof(float), src, n * sizeof(float));
		dst += n;
		src += n;
	}
}

static void mix_float_gain(struct cir_buf_ptr *sink, int32_t start_sample, int32_t mixed_samples,
			   const struct cir_buf_ptr *source,
			   int32_t sample_count, uint16_t gain)
{
	int32_t samples_to_mix, samples_to_copy, left_samples;
	int32_t n, nmax, i;
	float *dst = (float *)sink->ptr + start_sample;
	const float *src = (const float *)source->ptr;
	const float gain_f = (float)gain * (1.0f / (float)IPC4_MIXIN_UNITY_GAIN);

	__ASSERT_NO_MSG(mixed_samples >= start_sample);
	samples_to_mix = mixed_samples - start_sample;
	samples_to_mix = MIN(samples_to_mix, sample_count);
	samples_to_copy = sample_count - samples_to_mix;

	for (left_samples = samples_to_mix; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const float *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (float *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const float32x4_t vg = vdupq_n_f32(gain_f);

		for (; i + 4 <= n; i += 4) {
			float32x4_t vd = vld1q_f32(dst + i);
			float32x4_t vs = vld1q_f32(src + i);

			vst1q_f32(dst + i, vaddq_f32(vd, vmulq_f32(vs, vg)));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] += src[i + 0] * gain_f;
			dst[i + 1] += src[i + 1] * gain_f;
			dst[i + 2] += src[i + 2] * gain_f;
			dst[i + 3] += src[i + 3] * gain_f;
		}
		for (; i < n; i++)
			dst[i] += src[i] * gain_f;

		dst += n;
		src += n;
	}

	for (left_samples = samples_to_copy; left_samples > 0; left_samples -= n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		nmax = (const float *)source->buf_end - src;
		n = MIN(left_samples, nmax);
		nmax = (float *)sink->buf_end - dst;
		n = MIN(n, nmax);

		i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
		const float32x4_t vg = vdupq_n_f32(gain_f);

		for (; i + 4 <= n; i += 4) {
			float32x4_t vs = vld1q_f32(src + i);

			vst1q_f32(dst + i, vmulq_f32(vs, vg));
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = src[i + 0] * gain_f;
			dst[i + 1] = src[i + 1] * gain_f;
			dst[i + 2] = src[i + 2] * gain_f;
			dst[i + 3] = src[i + 3] * gain_f;
		}
		for (; i < n; i++)
			dst[i] = src[i] * gain_f;

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_FLOAT */

__cold_rodata const struct mix_func_map mix_func_map[] = {
#if CONFIG_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, mix_s16, mix_s16_gain },
#endif
#if CONFIG_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, mix_s24, mix_s24_gain },
#endif
#if CONFIG_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, mix_s32, mix_s32_gain },
#endif
#if CONFIG_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, mix_float, mix_float_gain },
#endif
};

const size_t mix_count = ARRAY_SIZE(mix_func_map);

#endif /* SOF_USE_ARM_SIMD(MIXIN_MIXOUT) */
