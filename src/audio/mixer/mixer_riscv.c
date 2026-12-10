// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
//
// Author: Liam Girdwood <lgirdwood@gmail.com>

#include <sof/common.h>
#include "mixer.h"

#ifdef CONFIG_MIXER_RISCV_SIMD

#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define MIXER_USE_ESP32P4_PIE 1
#endif

static inline int16_t mixer_rv_sat_s16(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 32768U) <= 65535U, 1))
		return (int16_t)x;
	return (x > INT16_MAX) ? INT16_MAX : INT16_MIN;
}

static inline int32_t mixer_rv_sext24(int32_t x)
{
	return (int32_t)((uint32_t)x << 8) >> 8;
}

static inline int32_t mixer_rv_sat_s24(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 0x800000U) <= 0xffffffU, 1))
		return x;
	return (x > INT24_MAXVALUE) ? INT24_MAXVALUE : INT24_MINVALUE;
}

static inline int32_t mixer_rv_qadd32(int32_t a, int32_t b)
{
	int32_t res = (int32_t)((uint32_t)a + (uint32_t)b);

	if (__builtin_expect(((a ^ res) & (b ^ res)) < 0, 0))
		return (a < 0) ? INT32_MIN : INT32_MAX;
	return res;
}

static inline int32_t mixer_rv_sat_s32(int64_t x)
{
	if (__builtin_expect(x >= INT32_MIN && x <= INT32_MAX, 1))
		return (int32_t)x;
	return (x > INT32_MAX) ? INT32_MAX : INT32_MIN;
}

#if CONFIG_FORMAT_S16LE
#ifdef MIXER_USE_ESP32P4_PIE
static inline void pie_mix2_s16(int16_t *dest, const int16_t *s0,
				const int16_t *s1, size_t n8)
{
	size_t k;

	for (k = 0; k < n8; k += 8) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dest + k;

		src_a0 = s0 + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		src_a0 = s1 + k;
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VADD_S16_Q0_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
	}
}
#endif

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
#ifdef MIXER_USE_ESP32P4_PIE
			if (n >= 8 &&
			    (((uintptr_t)s0 | (uintptr_t)s1 | (uintptr_t)dest) & 15U) == 0U) {
				size_t n8 = n & ~7U;

				pie_mix2_s16(dest, s0, s1, n8);
				i = n8;
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = mixer_rv_sat_s16((int32_t)s0[i + 0] +
							       (int32_t)s1[i + 0]);
				dest[i + 1] = mixer_rv_sat_s16((int32_t)s0[i + 1] +
							       (int32_t)s1[i + 1]);
				dest[i + 2] = mixer_rv_sat_s16((int32_t)s0[i + 2] +
							       (int32_t)s1[i + 2]);
				dest[i + 3] = mixer_rv_sat_s16((int32_t)s0[i + 3] +
							       (int32_t)s1[i + 3]);
			}
			for (; i < n; i++)
				dest[i] = mixer_rv_sat_s16((int32_t)s0[i] + (int32_t)s1[i]);

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			for (i = 0; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += src[j][i];
				dest[i] = mixer_rv_sat_s16(val);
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
#ifdef MIXER_USE_ESP32P4_PIE
static inline void pie_mix2_s24(int32_t *dest, const int32_t *s0,
				const int32_t *s1, size_t n4)
{
	size_t k;

	ESP_PIE_SET_SAR(8);
	for (k = 0; k < n4; k += 4) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dest + k;

		src_a0 = s0 + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		src_a0 = s1 + k;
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
#ifdef MIXER_USE_ESP32P4_PIE
			if (n >= 4 &&
			    (((uintptr_t)s0 | (uintptr_t)s1 | (uintptr_t)dest) & 15U) == 0U) {
				size_t n4 = n & ~3U;

				pie_mix2_s24(dest, s0, s1, n4);
				i = n4;
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = mixer_rv_sat_s24(mixer_rv_sext24(s0[i + 0]) +
							       mixer_rv_sext24(s1[i + 0]));
				dest[i + 1] = mixer_rv_sat_s24(mixer_rv_sext24(s0[i + 1]) +
							       mixer_rv_sext24(s1[i + 1]));
				dest[i + 2] = mixer_rv_sat_s24(mixer_rv_sext24(s0[i + 2]) +
							       mixer_rv_sext24(s1[i + 2]));
				dest[i + 3] = mixer_rv_sat_s24(mixer_rv_sext24(s0[i + 3]) +
							       mixer_rv_sext24(s1[i + 3]));
			}
			for (; i < n; i++)
				dest[i] = mixer_rv_sat_s24(mixer_rv_sext24(s0[i]) +
							   mixer_rv_sext24(s1[i]));

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			for (i = 0; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += mixer_rv_sext24(src[j][i]);
				dest[i] = mixer_rv_sat_s24(val);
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
#ifdef MIXER_USE_ESP32P4_PIE
static inline void pie_mix2_s32(int32_t *dest, const int32_t *s0,
				const int32_t *s1, size_t n8)
{
	size_t k;

	for (k = 0; k < n8; k += 8) {
		register const void *src_a0 asm("a0");
		register void *dst_a1 asm("a1") = dest + k;

		src_a0 = s0 + k;
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		src_a0 = s1 + k;
		ESP_PIE_VLD_128_IP_Q2_A0();
		ESP_PIE_VLD_128_IP_Q3_A0();
		ESP_PIE_VADD_S32_Q0_Q0_Q2();
		ESP_PIE_VADD_S32_Q1_Q1_Q3();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
}
#endif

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
#ifdef MIXER_USE_ESP32P4_PIE
			if (n >= 8 &&
			    (((uintptr_t)s0 | (uintptr_t)s1 | (uintptr_t)dest) & 15U) == 0U) {
				size_t n8 = n & ~7U;

				pie_mix2_s32(dest, s0, s1, n8);
				i = n8;
			}
#endif
			for (; i + 4 <= n; i += 4) {
				dest[i + 0] = mixer_rv_qadd32(s0[i + 0], s1[i + 0]);
				dest[i + 1] = mixer_rv_qadd32(s0[i + 1], s1[i + 1]);
				dest[i + 2] = mixer_rv_qadd32(s0[i + 2], s1[i + 2]);
				dest[i + 3] = mixer_rv_qadd32(s0[i + 3], s1[i + 3]);
			}
			for (; i < n; i++)
				dest[i] = mixer_rv_qadd32(s0[i], s1[i]);

			src[0] = s0 + n;
			src[1] = s1 + n;
			dest += n;
		} else {
			for (i = 0; i < n; i++) {
				val = 0;
				for (j = 0; j < num_sources; j++)
					val += src[j][i];
				dest[i] = mixer_rv_sat_s32(val);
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
			for (i = 0; i < n; i++) {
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

#endif /* CONFIG_MIXER_RISCV_SIMD */
