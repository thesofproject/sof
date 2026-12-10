// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <sof/common.h>
#include <sof/audio/arm_simd.h>
#include "mixer.h"

#ifdef CONFIG_MIXER_ARM_SIMD

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static inline int32_t mixer_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

#if CONFIG_FORMAT_S16LE
/* Mix n 16 bit PCM source streams to one sink stream with ARM SIMD */
static void mix_n_s16(struct cir_buf_sink *sink, struct cir_buf_source *sources,
		      int num_sources, size_t samples)
{
	const int16_t *src[CONFIG_PLATFORM_MAX_CHANNELS];
	int16_t *dest = sink->ptr;
	int32_t val;
	size_t nmax, ns, n, i;
	size_t processed = 0;
	int j;

	for (j = 0; j < num_sources; j++)
		src[j] = sources[j].ptr;

	while (processed < samples) {
		nmax = samples - processed;
		n = cir_buf_samples_without_wrap_s16(dest, sink->buf_end);
		n = MIN(n, nmax);
		for (j = 0; j < num_sources; j++) {
			ns = cir_buf_samples_without_wrap_s16(src[j], sources[j].buf_end);
			n = MIN(n, ns);
		}

		if (num_sources == 2) {
			const int16_t *s0 = src[0];
			const int16_t *s1 = src[1];

			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 8 <= n; i += 8) {
				int16x8_t v0 = vld1q_s16(s0 + i);
				int16x8_t v1 = vld1q_s16(s1 + i);

				vst1q_s16(dest + i, vqaddq_s16(v0, v1));
			}
			if (i + 4 <= n) {
				int16x4_t v0 = vld1_s16(s0 + i);
				int16x4_t v1 = vld1_s16(s1 + i);

				vst1_s16(dest + i, vqadd_s16(v0, v1));
				i += 4;
			}
#elif defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
			/* Peel 1 sample if all pointers share a 2-byte misalignment */
			if (n > 0 &&
			    (((uintptr_t)s0 & 3U) == 2U) &&
			    (((uintptr_t)s1 & 3U) == 2U) &&
			    (((uintptr_t)dest & 3U) == 2U)) {
				dest[0] = arm_sat_s16((int32_t)s0[0] + (int32_t)s1[0]);
				i = 1;
			}

			if ((((uintptr_t)(s0 + i) | (uintptr_t)(s1 + i) |
			      (uintptr_t)(dest + i)) & 3U) == 0U) {
				for (; i + 4 <= n; i += 4) {
					uint32_t p0_01 = *(const uint32_t *)(s0 + i);
					uint32_t p1_01 = *(const uint32_t *)(s1 + i);
					uint32_t p0_23 = *(const uint32_t *)(s0 + i + 2);
					uint32_t p1_23 = *(const uint32_t *)(s1 + i + 2);

					*(uint32_t *)(dest + i) = arm_qadd16(p0_01, p1_01);
					*(uint32_t *)(dest + i + 2) = arm_qadd16(p0_23, p1_23);
				}
				if (i + 2 <= n) {
					uint32_t p0 = *(const uint32_t *)(s0 + i);
					uint32_t p1 = *(const uint32_t *)(s1 + i);

					*(uint32_t *)(dest + i) = arm_qadd16(p0, p1);
					i += 2;
				}
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = arm_sat_s16((int32_t)s0[i + 0] + (int32_t)s1[i + 0]);
				dest[i + 1] = arm_sat_s16((int32_t)s0[i + 1] + (int32_t)s1[i + 1]);
				dest[i + 2] = arm_sat_s16((int32_t)s0[i + 2] + (int32_t)s1[i + 2]);
				dest[i + 3] = arm_sat_s16((int32_t)s0[i + 3] + (int32_t)s1[i + 3]);
			}
			for (; i < n; i++)
				dest[i] = arm_sat_s16((int32_t)s0[i] + (int32_t)s1[i]);

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int32x4_t acc = vdupq_n_s32(0);

				for (j = 0; j < num_sources; j++)
					acc = vaddw_s16(acc, vld1_s16(src[j] + i));

				vst1_s16(dest + i, vqmovn_s32(acc));
			}
#endif
			for (; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += src[j][i];
				dest[i] = arm_sat_s16(val);
			}
			for (j = 0; j < num_sources; j++)
				src[j] += n;
			dest += n;
		}

		processed += n;
		dest = cir_buf_wrap(dest, sink->buf_start, sink->buf_end);
		for (j = 0; j < num_sources; j++)
			src[j] = source_cir_buf_wrap(src[j], sources[j].buf_start,
						     sources[j].buf_end);
	}
}
#endif /* CONFIG_FORMAT_S16LE */

#if CONFIG_FORMAT_S24LE
/* Mix n 24 bit PCM source streams to one sink stream */
static void mix_n_s24(struct cir_buf_sink *sink, struct cir_buf_source *sources,
		      int num_sources, size_t samples)
{
	const int32_t *src[CONFIG_PLATFORM_MAX_CHANNELS];
	int32_t *dest = sink->ptr;
	int32_t val;
	size_t nmax, ns, n, i;
	size_t processed = 0;
	int j;

	for (j = 0; j < num_sources; j++)
		src[j] = sources[j].ptr;

	while (processed < samples) {
		nmax = samples - processed;
		n = cir_buf_samples_without_wrap_s32(dest, sink->buf_end);
		n = MIN(n, nmax);
		for (j = 0; j < num_sources; j++) {
			ns = cir_buf_samples_without_wrap_s32(src[j], sources[j].buf_end);
			n = MIN(n, ns);
		}

		if (num_sources == 2) {
			const int32_t *s0 = src[0];
			const int32_t *s1 = src[1];

			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int32x4_t v0 = vshlq_n_s32(vld1q_s32(s0 + i), 8);
				int32x4_t v1 = vshlq_n_s32(vld1q_s32(s1 + i), 8);

				vst1q_s32(dest + i, vshrq_n_s32(vqaddq_s32(v0, v1), 8));
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = arm_sat_s24(mixer_sext24(s0[i + 0]) +
							  mixer_sext24(s1[i + 0]));
				dest[i + 1] = arm_sat_s24(mixer_sext24(s0[i + 1]) +
							  mixer_sext24(s1[i + 1]));
				dest[i + 2] = arm_sat_s24(mixer_sext24(s0[i + 2]) +
							  mixer_sext24(s1[i + 2]));
				dest[i + 3] = arm_sat_s24(mixer_sext24(s0[i + 3]) +
							  mixer_sext24(s1[i + 3]));
			}
			for (; i < n; i++)
				dest[i] = arm_sat_s24(mixer_sext24(s0[i]) + mixer_sext24(s1[i]));

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			const int32x4_t vmin24 = vdupq_n_s32(INT24_MINVALUE);
			const int32x4_t vmax24 = vdupq_n_s32(INT24_MAXVALUE);

			for (; i + 4 <= n; i += 4) {
				int32x4_t acc = vdupq_n_s32(0);

				for (j = 0; j < num_sources; j++) {
					int32x4_t v = vshlq_n_s32(vld1q_s32(src[j] + i), 8);

					acc = vaddq_s32(acc, vshrq_n_s32(v, 8));
				}
				vst1q_s32(dest + i,
					  vminq_s32(vmaxq_s32(acc, vmin24), vmax24));
			}
#endif
			for (; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += mixer_sext24(src[j][i]);
				dest[i] = arm_sat_s24(val);
			}
			for (j = 0; j < num_sources; j++)
				src[j] += n;
			dest += n;
		}

		processed += n;
		dest = cir_buf_wrap(dest, sink->buf_start, sink->buf_end);
		for (j = 0; j < num_sources; j++)
			src[j] = source_cir_buf_wrap(src[j], sources[j].buf_start,
						     sources[j].buf_end);
	}
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S32LE
/* Mix n 32 bit PCM source streams to one sink stream with ARM SIMD */
static void mix_n_s32(struct cir_buf_sink *sink, struct cir_buf_source *sources,
		      int num_sources, size_t samples)
{
	const int32_t *src[CONFIG_PLATFORM_MAX_CHANNELS];
	int32_t *dest = sink->ptr;
	int64_t val;
	size_t nmax, ns, n, i;
	size_t processed = 0;
	int j;

	for (j = 0; j < num_sources; j++)
		src[j] = sources[j].ptr;

	while (processed < samples) {
		nmax = samples - processed;
		n = cir_buf_samples_without_wrap_s32(dest, sink->buf_end);
		n = MIN(n, nmax);
		for (j = 0; j < num_sources; j++) {
			ns = cir_buf_samples_without_wrap_s32(src[j], sources[j].buf_end);
			n = MIN(n, ns);
		}

		if (num_sources == 2) {
			const int32_t *s0 = src[0];
			const int32_t *s1 = src[1];

			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int32x4_t v0 = vld1q_s32(s0 + i);
				int32x4_t v1 = vld1q_s32(s1 + i);

				vst1q_s32(dest + i, vqaddq_s32(v0, v1));
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = arm_qadd(s0[i + 0], s1[i + 0]);
				dest[i + 1] = arm_qadd(s0[i + 1], s1[i + 1]);
				dest[i + 2] = arm_qadd(s0[i + 2], s1[i + 2]);
				dest[i + 3] = arm_qadd(s0[i + 3], s1[i + 3]);
			}
			for (; i < n; i++)
				dest[i] = arm_qadd(s0[i], s1[i]);

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				int64x2_t acc_lo = vdupq_n_s64(0);
				int64x2_t acc_hi = vdupq_n_s64(0);

				for (j = 0; j < num_sources; j++) {
					int32x4_t v = vld1q_s32(src[j] + i);

					acc_lo = vaddw_s32(acc_lo, vget_low_s32(v));
					acc_hi = vaddw_s32(acc_hi, vget_high_s32(v));
				}
				vst1q_s32(dest + i,
					  vcombine_s32(vqmovn_s64(acc_lo),
						       vqmovn_s64(acc_hi)));
			}
#endif
			for (; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += src[j][i];
				dest[i] = arm_sat_q31(val);
			}
			for (j = 0; j < num_sources; j++)
				src[j] += n;
			dest += n;
		}

		processed += n;
		dest = cir_buf_wrap(dest, sink->buf_start, sink->buf_end);
		for (j = 0; j < num_sources; j++)
			src[j] = source_cir_buf_wrap(src[j], sources[j].buf_start,
						     sources[j].buf_end);
	}
}
#endif /* CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_FLOAT
/* Mix n float source streams to one sink stream */
static void mix_n_float(struct cir_buf_sink *sink, struct cir_buf_source *sources,
			int num_sources, size_t samples)
{
	const float *src[CONFIG_PLATFORM_MAX_CHANNELS];
	float *dest = sink->ptr;
	float val;
	size_t nmax, ns, n, i;
	size_t processed = 0;
	int j;

	for (j = 0; j < num_sources; j++)
		src[j] = sources[j].ptr;

	while (processed < samples) {
		nmax = samples - processed;
		n = cir_buf_samples_without_wrap_s32(dest, sink->buf_end);
		n = MIN(n, nmax);
		for (j = 0; j < num_sources; j++) {
			ns = cir_buf_samples_without_wrap_s32(src[j], sources[j].buf_end);
			n = MIN(n, ns);
		}

		if (num_sources == 2) {
			const float *s0 = src[0];
			const float *s1 = src[1];

			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				float32x4_t v0 = vld1q_f32(s0 + i);
				float32x4_t v1 = vld1q_f32(s1 + i);

				vst1q_f32(dest + i, vaddq_f32(v0, v1));
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = s0[i + 0] + s1[i + 0];
				dest[i + 1] = s0[i + 1] + s1[i + 1];
				dest[i + 2] = s0[i + 2] + s1[i + 2];
				dest[i + 3] = s0[i + 3] + s1[i + 3];
			}
			for (; i < n; i++)
				dest[i] = s0[i] + s1[i];

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
			for (; i + 4 <= n; i += 4) {
				float32x4_t acc = vdupq_n_f32(0.0f);

				for (j = 0; j < num_sources; j++)
					acc = vaddq_f32(acc, vld1q_f32(src[j] + i));

				vst1q_f32(dest + i, acc);
			}
#endif
			for (; i < n; i++) {
				val = 0.0f;
				for (j = 0; j < num_sources; j++)
					val += src[j][i];
				dest[i] = val;
			}
			for (j = 0; j < num_sources; j++)
				src[j] += n;
			dest += n;
		}

		processed += n;
		dest = cir_buf_wrap(dest, sink->buf_start, sink->buf_end);
		for (j = 0; j < num_sources; j++)
			src[j] = source_cir_buf_wrap(src[j], sources[j].buf_start,
						     sources[j].buf_end);
	}
}
#endif /* CONFIG_FORMAT_FLOAT */

const struct mixer_func_map mixer_func_map[] = {
#if CONFIG_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, mix_n_s16 },
#endif
#if CONFIG_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, mix_n_s24 },
#endif
#if CONFIG_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, mix_n_s32 },
#endif
#if CONFIG_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, mix_n_float },
#endif
};

const size_t mixer_func_count = ARRAY_SIZE(mixer_func_map);

#endif /* CONFIG_MIXER_ARM_SIMD */
