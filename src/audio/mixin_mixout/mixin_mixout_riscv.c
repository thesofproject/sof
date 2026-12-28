// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <sof/common.h>
#include <sof/lib/string.h>
#include <zephyr/sys/__assert.h>

#include "mixin_mixout.h"

#if SOF_USE_RISCV_SIMD(MIXIN_MIXOUT)

#if defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define MIXIN_USE_ESP32P4_PIE 1
#endif

static inline int16_t mixin_rv_sat_s16(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 32768U) <= 65535U, 1))
		return (int16_t)x;
	return (x > INT16_MAX) ? INT16_MAX : INT16_MIN;
}

static inline int32_t mixin_rv_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

static inline int32_t mixin_rv_sat_s24(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 0x800000U) <= 0xffffffU, 1))
		return x;
	return (x > INT24_MAXVALUE) ? INT24_MAXVALUE : INT24_MINVALUE;
}

static inline int32_t mixin_rv_qadd32(int32_t a, int32_t b)
{
	int32_t res = (int32_t)((uint32_t)a + (uint32_t)b);

	if (__builtin_expect(((a ^ res) & (b ^ res)) < 0, 0))
		return (a < 0) ? INT32_MIN : INT32_MAX;
	return res;
}

static inline int32_t mixin_rv_sat_s32(int64_t x)
{
	if (__builtin_expect(x >= INT32_MIN && x <= INT32_MAX, 1))
		return (int32_t)x;
	return (x > INT32_MAX) ? INT32_MAX : INT32_MIN;
}

#if CONFIG_FORMAT_S16LE
#ifdef MIXIN_USE_ESP32P4_PIE
static inline void pie_mixin_s16(int16_t *dst, const int16_t *src, int32_t n8)
{
	int32_t k;

	for (k = 0; k < n8; k += 8) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dst + k;

		src_a0 = dst + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		src_a0 = src + k;
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VADD_S16_Q0_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
	}
}
#endif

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
#ifdef MIXIN_USE_ESP32P4_PIE
		if (n >= 8 && (((uintptr_t)dst | (uintptr_t)src) & 15U) == 0U) {
			int32_t n8 = n & ~7;

			pie_mixin_s16(dst, src, n8);
			i = n8;
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = mixin_rv_sat_s16((int32_t)dst[i + 0] + (int32_t)src[i + 0]);
			dst[i + 1] = mixin_rv_sat_s16((int32_t)dst[i + 1] + (int32_t)src[i + 1]);
			dst[i + 2] = mixin_rv_sat_s16((int32_t)dst[i + 2] + (int32_t)src[i + 2]);
			dst[i + 3] = mixin_rv_sat_s16((int32_t)dst[i + 3] + (int32_t)src[i + 3]);
		}
		for (; i < n; i++)
			dst[i] = mixin_rv_sat_s16((int32_t)dst[i] + (int32_t)src[i]);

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
		for (; i + 4 <= n; i += 4) {
			int32_t g0 = ((int32_t)src[i + 0] * g32) >> IPC4_MIXIN_GAIN_SHIFT;
			int32_t g1 = ((int32_t)src[i + 1] * g32) >> IPC4_MIXIN_GAIN_SHIFT;
			int32_t g2 = ((int32_t)src[i + 2] * g32) >> IPC4_MIXIN_GAIN_SHIFT;
			int32_t g3 = ((int32_t)src[i + 3] * g32) >> IPC4_MIXIN_GAIN_SHIFT;

			dst[i + 0] = mixin_rv_sat_s16((int32_t)dst[i + 0] + g0);
			dst[i + 1] = mixin_rv_sat_s16((int32_t)dst[i + 1] + g1);
			dst[i + 2] = mixin_rv_sat_s16((int32_t)dst[i + 2] + g2);
			dst[i + 3] = mixin_rv_sat_s16((int32_t)dst[i + 3] + g3);
		}
		for (; i < n; i++) {
			int32_t g = ((int32_t)src[i] * g32) >> IPC4_MIXIN_GAIN_SHIFT;

			dst[i] = mixin_rv_sat_s16((int32_t)dst[i] + g);
		}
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
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = mixin_rv_sat_s16(((int32_t)src[i + 0] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 1] = mixin_rv_sat_s16(((int32_t)src[i + 1] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 2] = mixin_rv_sat_s16(((int32_t)src[i + 2] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 3] = mixin_rv_sat_s16(((int32_t)src[i + 3] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);
		}
		for (; i < n; i++)
			dst[i] = mixin_rv_sat_s16(((int32_t)src[i] * g32) >>
						  IPC4_MIXIN_GAIN_SHIFT);

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_S16LE */

#if CONFIG_FORMAT_S24LE
#ifdef MIXIN_USE_ESP32P4_PIE
static inline void pie_mixin_s24(int32_t *dst, const int32_t *src, int32_t n4)
{
	int32_t k;

	ESP_PIE_SET_SAR(8);
	for (k = 0; k < n4; k += 4) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dst + k;

		src_a0 = dst + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		src_a0 = src + k;
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_VSL_32_Q1_Q1();
		ESP_PIE_ORQ_Q2_Q1_Q1();
		ESP_PIE_VADD_S32_Q0_Q0_Q2();
		ESP_PIE_VSR_S32_Q0_Q0();
		ESP_PIE_VST_128_IP_Q0_A1();
	}
}
#endif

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
#ifdef MIXIN_USE_ESP32P4_PIE
		if (n >= 4 && (((uintptr_t)dst | (uintptr_t)src) & 15U) == 0U) {
			int32_t n4 = n & ~3;

			pie_mixin_s24(dst, src, n4);
			i = n4;
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 0]) +
						      mixin_rv_sext24(src[i + 0]));
			dst[i + 1] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 1]) +
						      mixin_rv_sext24(src[i + 1]));
			dst[i + 2] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 2]) +
						      mixin_rv_sext24(src[i + 2]));
			dst[i + 3] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 3]) +
						      mixin_rv_sext24(src[i + 3]));
		}
		for (; i < n; i++)
			dst[i] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i]) +
						  mixin_rv_sext24(src[i]));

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
		for (; i + 4 <= n; i += 4) {
			int32_t g0 = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 0]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g1 = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 1]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g2 = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 2]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			int32_t g3 = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 3]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);

			dst[i + 0] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 0]) + g0);
			dst[i + 1] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 1]) + g1);
			dst[i + 2] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 2]) + g2);
			dst[i + 3] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i + 3]) + g3);
		}
		for (; i < n; i++) {
			int32_t g = (int32_t)(((int64_t)mixin_rv_sext24(src[i]) * g32) >>
					      IPC4_MIXIN_GAIN_SHIFT);

			dst[i] = mixin_rv_sat_s24(mixin_rv_sext24(dst[i]) + g);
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
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 0]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 1] = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 1]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 2] = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 2]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
			dst[i + 3] = (int32_t)(((int64_t)mixin_rv_sext24(src[i + 3]) * g32) >>
					       IPC4_MIXIN_GAIN_SHIFT);
		}
		for (; i < n; i++)
			dst[i] = (int32_t)(((int64_t)mixin_rv_sext24(src[i]) * g32) >>
					   IPC4_MIXIN_GAIN_SHIFT);

		dst += n;
		src += n;
	}
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S32LE
#ifdef MIXIN_USE_ESP32P4_PIE
static inline void pie_mixin_s32(int32_t *dst, const int32_t *src, int32_t n8)
{
	int32_t k;

	for (k = 0; k < n8; k += 8) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dst + k;

		src_a0 = dst + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		src_a0 = src + k;
		ESP_PIE_VLD_128_IP_Q2_A0();
		ESP_PIE_VLD_128_IP_Q3_A0();
		ESP_PIE_VADD_S32_Q0_Q0_Q2();
		ESP_PIE_VADD_S32_Q1_Q1_Q3();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
}
#endif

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
#ifdef MIXIN_USE_ESP32P4_PIE
		if (n >= 8 && (((uintptr_t)dst | (uintptr_t)src) & 15U) == 0U) {
			int32_t n8 = n & ~7;

			pie_mixin_s32(dst, src, n8);
			i = n8;
		}
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = mixin_rv_qadd32(dst[i + 0], src[i + 0]);
			dst[i + 1] = mixin_rv_qadd32(dst[i + 1], src[i + 1]);
			dst[i + 2] = mixin_rv_qadd32(dst[i + 2], src[i + 2]);
			dst[i + 3] = mixin_rv_qadd32(dst[i + 3], src[i + 3]);
		}
		for (; i < n; i++)
			dst[i] = mixin_rv_qadd32(dst[i], src[i]);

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

				dst[i + 0] = mixin_rv_qadd32(dst[i + 0], g0);
				dst[i + 1] = mixin_rv_qadd32(dst[i + 1], g1);
				dst[i + 2] = mixin_rv_qadd32(dst[i + 2], g2);
				dst[i + 3] = mixin_rv_qadd32(dst[i + 3], g3);
			}
			for (; i < n; i++) {
				int32_t g = (int32_t)(((int64_t)src[i] * g32) >>
						      IPC4_MIXIN_GAIN_SHIFT);

				dst[i] = mixin_rv_qadd32(dst[i], g);
			}
		} else {
			for (; i < n; i++)
				dst[i] = mixin_rv_sat_s32((int64_t)dst[i] +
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

#endif /* SOF_USE_RISCV_SIMD(MIXIN_MIXOUT) */
