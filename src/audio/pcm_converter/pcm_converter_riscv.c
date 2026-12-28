// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * RISC-V and ESP32-P4 PIE SIMD PCM format converter.
 *
 * Targets RV32IM / RV64IM pipelines (unrolled 4-sample loops, single-branch
 * saturation, and hardware fcvt.w.s rtz conversion with binary32 rounding bias
 * when FPU is present) and ESP32-P4 PIE 128-bit vector instructions (8 samples
 * per iteration) when CONFIG_ESP32P4_PIE_SIMD is enabled. Matches
 * pcm_converter_generic.c across all integer and floating-point formats.
 */

#include <sof/audio/pcm_converter.h>

#ifdef PCM_CONVERTER_RISCV_SIMD

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/audio_stream.h>
#include <sof/math/a_law.h>
#include <sof/math/mu_law.h>
#include <zephyr/sys/util.h>
#include <sof/common.h>
#include <sof/compiler_attributes.h>
#include <ipc/stream.h>
#include <sof/lib/string.h>

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__riscv) && defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define PCM_RISCV_USE_PIE 1
#else
#define PCM_RISCV_USE_PIE 0
#endif

#if CONFIG_FPU
#include <math.h>
#ifndef isnan
#define isnan(x) __builtin_isnan(x)
#endif
#if defined(__riscv_flen) && (__riscv_flen >= 32)
#define PCM_RISCV_USE_FPU_CVT 1
/*
 * RISC-V FCVT.W.S architecturally saturates >= +2^31 / +inf to INT32_MAX and
 * <= -2^31 / -inf to INT32_MIN; NaN yields INT32_MAX, masked to 0 below.
 */
static inline int32_t rv_fcvt_rnd_s32(float val)
{
	const float biased = val + ((val >= 0.0f) ? 0.5f : -0.5f);
	int32_t res;
	int32_t mask = -(int32_t)(val == val);

	__asm__ ("fcvt.w.s %0, %1, rtz" : "=r" (res) : "f" (biased));
	return res & mask;
}
#else
#define PCM_RISCV_USE_FPU_CVT 0
#endif
#else
#define PCM_RISCV_USE_FPU_CVT 0
#endif

#define BYTES_TO_U8_SAMPLES	0
#define BYTES_TO_S16_SAMPLES	1
#define BYTES_TO_S32_SAMPLES	2

static inline int32_t pcm_shl32(int32_t x, unsigned int shift)
{
	return (int32_t)((uint32_t)x << shift);
}

static inline int32_t pcm_s16_shl(int16_t x, unsigned int shift)
{
	return (int32_t)((uint32_t)(int32_t)x << shift);
}

static inline int16_t pcm_rv_sat_s16(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 32768U) <= 65535U, 1))
		return (int16_t)x;
	return x > INT16_MAX ? INT16_MAX : INT16_MIN;
}

static inline int32_t pcm_rv_sat_s24(int32_t x)
{
	if (__builtin_expect(((uint32_t)x + 0x800000U) <= 0xffffffU, 1))
		return x;
	return x > INT24_MAXVALUE ? INT24_MAXVALUE : INT24_MINVALUE;
}

#if PCM_RISCV_USE_PIE
/*
 * ESP32-P4 PIE 128-bit vector helpers (noinline keeps a0/a1 pinned for
 * esp.vld.128.ip / esp.vst.128.ip; caller verifies 16-byte alignment).
 */
static __noinline
size_t pie_s16_to_s32(const int16_t *src, int32_t *dst, size_t n)
{
	register const int16_t *src_a0 asm("a0") = src;
	register int32_t *dst_a1 asm("a1") = dst;
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_ZERO_Q0();
		ESP_PIE_VZIP_16_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}

	return i;
}

static __noinline
size_t pie_s16_widen_asr_body(const int16_t *src, int32_t *dst, size_t n)
{
	register const int16_t *src_a0 asm("a0") = src;
	register int32_t *dst_a1 asm("a1") = dst;
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_ZERO_Q0();
		ESP_PIE_VZIP_16_Q0_Q1();
		ESP_PIE_VSR_S32_Q0_Q0();
		ESP_PIE_VSR_S32_Q1_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}

	return i;
}

static inline size_t pie_s16_widen_asr(const int16_t *src, int32_t *dst, size_t n, uint32_t sar)
{
	esp_pie_set_sar(sar);
	return pie_s16_widen_asr_body(src, dst, n);
}

static __noinline
size_t pie_s32_shl_body(const int32_t *src, int32_t *dst, size_t n)
{
	register const int32_t *src_a0 asm("a0") = src;
	register int32_t *dst_a1 asm("a1") = dst;
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_VSL_32_Q1_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; i + 4 <= n; i += 4) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_VST_128_IP_Q0_A1();
	}

	return i;
}

static inline size_t pie_s32_shl(const int32_t *src, int32_t *dst, size_t n, uint32_t sar)
{
	esp_pie_set_sar(sar);
	return pie_s32_shl_body(src, dst, n);
}

static __noinline
size_t pie_s32_low16_pack(const int32_t *src, int16_t *dst, size_t n)
{
	register const int32_t *src_a0 asm("a0") = src;
	register int16_t *dst_a1 asm("a1") = dst;
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VUNZIP_16_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
	}

	return i;
}
#endif /* PCM_RISCV_USE_PIE */

#if CONFIG_PCM_CONVERTER_FORMAT_U8 && CONFIG_PCM_CONVERTER_FORMAT_S32LE
static int pcm_convert_u8_to_s32(const struct cir_buf_source *source,
				 uint32_t src_channels, struct cir_buf_sink *sink,
				 uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const uint8_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = pcm_shl32(INT8_MIN + (int32_t)src[i], 24);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_to_u8(const struct cir_buf_source *source,
				 uint32_t src_channels, struct cir_buf_sink *sink,
				 uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	uint8_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = (uint8_t)(sat_int8(Q_SHIFT_RND(src[i], 24, 0)) - INT8_MIN);
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_U8 && CONFIG_PCM_CONVERTER_FORMAT_S32LE */

#if CONFIG_PCM_CONVERTER_FORMAT_A_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE
static int pcm_convert_alaw_to_s32(const struct cir_buf_source *source,
				   uint32_t src_channels, struct cir_buf_sink *sink,
				   uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const uint8_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = pcm_s16_shl(sofm_a_law_decode(src[i]), 16);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_to_alaw(const struct cir_buf_source *source,
				   uint32_t src_channels, struct cir_buf_sink *sink,
				   uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	uint8_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = sofm_a_law_encode(src[i] >> 16);
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_A_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE */

#if CONFIG_PCM_CONVERTER_FORMAT_MU_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE
static int pcm_convert_mulaw_to_s32(const struct cir_buf_source *source,
				    uint32_t src_channels, struct cir_buf_sink *sink,
				    uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const uint8_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = pcm_s16_shl(sofm_mu_law_decode(src[i]), 16);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_to_mulaw(const struct cir_buf_source *source,
				    uint32_t src_channels, struct cir_buf_sink *sink,
				    uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	uint8_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_U8_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++)
			dst[i] = sofm_mu_law_encode(src[i] >> 16);
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_MU_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE */

#if CONFIG_PCM_CONVERTER_FORMAT_S16LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE
static int pcm_convert_s16_to_s24(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int16_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 8 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s16_widen_asr(src, dst, n, 8);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_s16_shl(src[i + 0], 8);
			dst[i + 1] = pcm_s16_shl(src[i + 1], 8);
			dst[i + 2] = pcm_s16_shl(src[i + 2], 8);
			dst[i + 3] = pcm_s16_shl(src[i + 3], 8);
		}
		for (; i < n; i++)
			dst[i] = pcm_s16_shl(src[i], 8);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s24_to_s16(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int16_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);

		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i + 0]),
								23, 15));
			dst[i + 1] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i + 1]),
								23, 15));
			dst[i + 2] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i + 2]),
								23, 15));
			dst[i + 3] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i + 3]),
								23, 15));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i]), 23, 15));
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S16LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE */

#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE
static int pcm_convert_s24_to_s32(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 4 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s32_shl(src, dst, n, 8);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_shl32(src[i + 0], 8);
			dst[i + 1] = pcm_shl32(src[i + 1], 8);
			dst[i + 2] = pcm_shl32(src[i + 2], 8);
			dst[i + 3] = pcm_shl32(src[i + 3], 8);
		}
		for (; i < n; i++)
			dst[i] = pcm_shl32(src[i], 8);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_to_s24(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 0], 31, 23));
			dst[i + 1] = pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 1], 31, 23));
			dst[i + 2] = pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 2], 31, 23));
			dst[i + 3] = pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 3], 31, 23));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s24(Q_SHIFT_RND(src[i], 31, 23));
		src += n;
		dst += n;
	}

	return samples;
}

#if CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB
static int pcm_convert_s32_to_s24_be(const struct cir_buf_source *source,
				     uint32_t src_channels, struct cir_buf_sink *sink,
				     uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_shl32(pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 0], 31, 23)), 8);
			dst[i + 1] = pcm_shl32(pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 1], 31, 23)), 8);
			dst[i + 2] = pcm_shl32(pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 2], 31, 23)), 8);
			dst[i + 3] = pcm_shl32(pcm_rv_sat_s24(Q_SHIFT_RND(src[i + 3], 31, 23)), 8);
		}
		for (; i < n; i++)
			dst[i] = pcm_shl32(pcm_rv_sat_s24(Q_SHIFT_RND(src[i], 31, 23)), 8);
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB */
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE */

#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S16LE
static int pcm_convert_s16_to_s32(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int16_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 8 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s16_to_s32(src, dst, n);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_s16_shl(src[i + 0], 16);
			dst[i + 1] = pcm_s16_shl(src[i + 1], 16);
			dst[i + 2] = pcm_s16_shl(src[i + 2], 16);
			dst[i + 3] = pcm_s16_shl(src[i + 3], 16);
		}
		for (; i < n; i++)
			dst[i] = pcm_s16_shl(src[i], 16);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_to_s16(const struct cir_buf_source *source,
				  uint32_t src_channels, struct cir_buf_sink *sink,
				  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int16_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);

		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 0], 31, 15));
			dst[i + 1] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 1], 31, 15));
			dst[i + 2] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 2], 31, 15));
			dst[i + 3] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 3], 31, 15));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i], 31, 15));
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S16LE */

#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && \
	(CONFIG_PCM_CONVERTER_FORMAT_S16LE || CONFIG_PCM_CONVERTER_FORMAT_S24LE || \
	 CONFIG_PCM_CONVERTER_FORMAT_S32LE)
#if CONFIG_FPU
#if !PCM_RISCV_USE_FPU_CVT
static inline int32_t pcm_float_to_int32_rnd(float val)
{
	return (int32_t)(val >= 0.0f ? (val + 0.5f) : (val - 0.5f));
}
#endif
#else
#define PCM_ABS32(x) (((x) ^ ((int32_t)(x) >> 31)) + ((uint32_t)(x) >> 31))

static inline int32_t pcm_soft_shift(int32_t d, int32_t a)
{
	int64_t dd = d;

	if (a > 32)
		a = 32;
	else if (a < -32)
		a = -32;

	dd = a >= 0 ? dd << a : dd >> -a;
	if (dd > INT32_MAX)
		dd = INT32_MAX;

	return (int32_t)dd;
}

static int32_t pcm_soft_f_to_i(int32_t src, int32_t pow)
{
	int32_t exponent, mantissa, dst;

	exponent = ((src >> 23) & 0xFF) + pow - 127;
	mantissa = BIT(23) | (GENMASK(22, 0) & src);
	dst = pcm_soft_shift(mantissa, exponent - 23);
	if (exponent - 22 < 9 || (src & BIT(31)) == BIT(31))
		dst += pcm_soft_shift(mantissa, exponent - 22) & 1;
	dst = (dst ^ (src >> 31)) + (int32_t)((uint32_t)src >> 31);

	return dst;
}

static int32_t pcm_soft_i_to_f(int32_t src, int32_t pow)
{
	int sign, mantissa, exponent, abs_clz;

	if (src == 0)
		return 0;

	sign = src & BIT(31);
	abs_clz = clz(PCM_ABS32(src));
	exponent = (127 + 31 - abs_clz - pow) & 0xFF;
	mantissa = pcm_soft_shift(PCM_ABS32(src), 23 - 31 + abs_clz) & GENMASK(22, 0);

	return sign | (exponent << 23) | mantissa;
}
#endif /* CONFIG_FPU */
#endif /* CONFIG_PCM_CONVERTER_FORMAT_FLOAT && ... */

#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S16LE
static int pcm_convert_s16_to_f(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int16_t *src = source->ptr;
#if CONFIG_FPU
	float *dst = sink->ptr;
	const float scale = 1.0f / 32768.0f;
#else
	int32_t *dst = sink->ptr;
#endif
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

#if CONFIG_FPU
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = (float)src[i + 0] * scale;
			dst[i + 1] = (float)src[i + 1] * scale;
			dst[i + 2] = (float)src[i + 2] * scale;
			dst[i + 3] = (float)src[i + 3] * scale;
		}
		for (; i < n; i++)
			dst[i] = (float)src[i] * scale;
#else
		for (i = 0; i < n; i++)
			dst[i] = pcm_soft_i_to_f(src[i], 15);
#endif
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_f_to_s16(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
#if CONFIG_FPU
	const float *src = source->ptr;
	const float scale = 32768.0f;
#else
	const int32_t *src = source->ptr;
#endif
	int16_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);

#if PCM_RISCV_USE_FPU_CVT
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s16(rv_fcvt_rnd_s32(src[i + 0] * scale));
			dst[i + 1] = pcm_rv_sat_s16(rv_fcvt_rnd_s32(src[i + 1] * scale));
			dst[i + 2] = pcm_rv_sat_s16(rv_fcvt_rnd_s32(src[i + 2] * scale));
			dst[i + 3] = pcm_rv_sat_s16(rv_fcvt_rnd_s32(src[i + 3] * scale));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s16(rv_fcvt_rnd_s32(src[i] * scale));
#else
		for (i = 0; i < n; i++) {
#if CONFIG_FPU
			const float val = src[i] * scale;

			if (isnan(val))
				dst[i] = 0;
			else if (val >= 32767.0f)
				dst[i] = INT16_MAX;
			else if (val <= -32768.0f)
				dst[i] = INT16_MIN;
			else
				dst[i] = (int16_t)pcm_float_to_int32_rnd(val);
#else
			dst[i] = pcm_rv_sat_s16(pcm_soft_f_to_i(src[i], 15));
#endif
		}
#endif
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S16LE */

#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S24LE
static int pcm_convert_s24_to_f(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
#if CONFIG_FPU
	float *dst = sink->ptr;
	const float scale = 1.0f / 8388608.0f;
#else
	int32_t *dst = sink->ptr;
#endif
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

#if CONFIG_FPU
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = (float)sign_extend_s24(src[i + 0]) * scale;
			dst[i + 1] = (float)sign_extend_s24(src[i + 1]) * scale;
			dst[i + 2] = (float)sign_extend_s24(src[i + 2]) * scale;
			dst[i + 3] = (float)sign_extend_s24(src[i + 3]) * scale;
		}
		for (; i < n; i++)
			dst[i] = (float)sign_extend_s24(src[i]) * scale;
#else
		for (i = 0; i < n; i++)
			dst[i] = pcm_soft_i_to_f(sign_extend_s24(src[i]), 23);
#endif
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_f_to_s24(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
#if CONFIG_FPU
	const float *src = source->ptr;
	const float scale = 8388608.0f;
#else
	const int32_t *src = source->ptr;
#endif
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

#if PCM_RISCV_USE_FPU_CVT
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s24(rv_fcvt_rnd_s32(src[i + 0] * scale));
			dst[i + 1] = pcm_rv_sat_s24(rv_fcvt_rnd_s32(src[i + 1] * scale));
			dst[i + 2] = pcm_rv_sat_s24(rv_fcvt_rnd_s32(src[i + 2] * scale));
			dst[i + 3] = pcm_rv_sat_s24(rv_fcvt_rnd_s32(src[i + 3] * scale));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s24(rv_fcvt_rnd_s32(src[i] * scale));
#else
		for (i = 0; i < n; i++) {
#if CONFIG_FPU
			const float val = src[i] * scale;

			if (isnan(val))
				dst[i] = 0;
			else if (val >= 8388607.0f)
				dst[i] = INT24_MAXVALUE;
			else if (val <= -8388608.0f)
				dst[i] = INT24_MINVALUE;
			else
				dst[i] = pcm_float_to_int32_rnd(val);
#else
			dst[i] = pcm_rv_sat_s24(pcm_soft_f_to_i(src[i], 23));
#endif
		}
#endif
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S24LE */

#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S32LE
static int pcm_convert_s32_to_f(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
#if CONFIG_FPU
	float *dst = sink->ptr;
	const float scale = 1.0f / 2147483648.0f;
#else
	int32_t *dst = sink->ptr;
#endif
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

#if CONFIG_FPU
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = (float)src[i + 0] * scale;
			dst[i + 1] = (float)src[i + 1] * scale;
			dst[i + 2] = (float)src[i + 2] * scale;
			dst[i + 3] = (float)src[i + 3] * scale;
		}
		for (; i < n; i++)
			dst[i] = (float)src[i] * scale;
#else
		for (i = 0; i < n; i++)
			dst[i] = pcm_soft_i_to_f(src[i], 31);
#endif
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_f_to_s32(const struct cir_buf_source *source,
				uint32_t src_channels, struct cir_buf_sink *sink,
				uint32_t sink_channels, size_t samples, uint32_t chmap)
{
#if CONFIG_FPU
	const float *src = source->ptr;
	const float scale = 2147483648.0f;
#else
	const int32_t *src = source->ptr;
#endif
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

#if PCM_RISCV_USE_FPU_CVT
		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = rv_fcvt_rnd_s32(src[i + 0] * scale);
			dst[i + 1] = rv_fcvt_rnd_s32(src[i + 1] * scale);
			dst[i + 2] = rv_fcvt_rnd_s32(src[i + 2] * scale);
			dst[i + 3] = rv_fcvt_rnd_s32(src[i + 3] * scale);
		}
		for (; i < n; i++)
			dst[i] = rv_fcvt_rnd_s32(src[i] * scale);
#else
		for (i = 0; i < n; i++) {
#if CONFIG_FPU
			const float val = src[i] * scale;

			if (isnan(val))
				dst[i] = 0;
			else if (val >= 2147483648.0f)
				dst[i] = INT32_MAX;
			else if (val <= -2147483648.0f)
				dst[i] = INT32_MIN;
			else
				dst[i] = pcm_float_to_int32_rnd(val);
#else
			dst[i] = pcm_soft_f_to_i(src[i], 31);
#endif
		}
#endif
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S32LE */

#if CONFIG_PCM_CONVERTER_FORMAT_S16_C16_AND_S16_C32
static int pcm_convert_s16_c16_to_s16_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int16_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 8 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s16_widen_asr(src, dst, n, 16);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = (int32_t)src[i + 0];
			dst[i + 1] = (int32_t)src[i + 1];
			dst[i + 2] = (int32_t)src[i + 2];
			dst[i + 3] = (int32_t)src[i + 3];
		}
		for (; i < n; i++)
			dst[i] = (int32_t)src[i];
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s16_c32_to_s16_c16(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int16_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S16_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 8 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s32_low16_pack(src, dst, n);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = (int16_t)(src[i + 0] & 0xffff);
			dst[i + 1] = (int16_t)(src[i + 1] & 0xffff);
			dst[i + 2] = (int16_t)(src[i + 2] & 0xffff);
			dst[i + 3] = (int16_t)(src[i + 3] & 0xffff);
		}
		for (; i < n; i++)
			dst[i] = (int16_t)(src[i] & 0xffff);
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S16_C16_AND_S16_C32 */

#if CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S32_C32
static int pcm_convert_s16_c32_to_s32_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 4 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s32_shl(src, dst, n, 16);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_shl32(src[i + 0], 16);
			dst[i + 1] = pcm_shl32(src[i + 1], 16);
			dst[i + 2] = pcm_shl32(src[i + 2], 16);
			dst[i + 3] = pcm_shl32(src[i + 3], 16);
		}
		for (; i < n; i++)
			dst[i] = pcm_shl32(src[i], 16);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s32_c32_to_s16_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, n, i;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		for (i = 0; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 0], 31, 15));
			dst[i + 1] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 1], 31, 15));
			dst[i + 2] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 2], 31, 15));
			dst[i + 3] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i + 3], 31, 15));
		}
		for (; i < n; i++)
			dst[i] = pcm_rv_sat_s16(Q_SHIFT_RND(src[i], 31, 15));
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S32_C32 */

#if CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S24_C32
static int pcm_convert_s16_c32_to_s24_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);

		i = 0;
#if PCM_RISCV_USE_PIE
		if (n >= 4 && (((uintptr_t)src | (uintptr_t)dst) & 15U) == 0U)
			i = pie_s32_shl(src, dst, n, 8);
#endif
		for (; i + 4 <= n; i += 4) {
			dst[i + 0] = pcm_shl32(src[i + 0], 8);
			dst[i + 1] = pcm_shl32(src[i + 1], 8);
			dst[i + 2] = pcm_shl32(src[i + 2], 8);
			dst[i + 3] = pcm_shl32(src[i + 3], 8);
		}
		for (; i < n; i++)
			dst[i] = pcm_shl32(src[i], 8);
		src += n;
		dst += n;
	}

	return samples;
}

static int pcm_convert_s24_c32_to_s16_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++) {
			dst[i] = pcm_rv_sat_s16(Q_SHIFT_RND(sign_extend_s24(src[i] & 0xffffff),
							    23, 15));
		}
		src += n;
		dst += n;
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S24_C32 */

#if CONFIG_PCM_CONVERTER_FORMAT_S24_C24_AND_S24_C32
static int pcm_convert_s24_c24_to_s24_c32(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const uint8_t *src = source->ptr;
	int32_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) / 3;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++) {
			uint32_t u = ((uint32_t)src[2] << 24) | ((uint32_t)src[1] << 16) |
				     ((uint32_t)src[0] << 8);

			*dst++ = (int32_t)u >> 8;
			src += 3;
		}
	}

	return samples;
}

static int pcm_convert_s24_c32_to_s24_c24(const struct cir_buf_source *source,
					  uint32_t src_channels, struct cir_buf_sink *sink,
					  uint32_t sink_channels, size_t samples, uint32_t chmap)
{
	const int32_t *src = source->ptr;
	uint8_t *dst = sink->ptr;
	size_t processed, nmax, i, n;

	for (processed = 0; processed < samples; processed += n) {
		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		n = samples - processed;
		nmax = cir_buf_bytes_without_wrap(src, source->buf_end) >> BYTES_TO_S32_SAMPLES;
		n = MIN(n, nmax);
		nmax = cir_buf_bytes_without_wrap(dst, sink->buf_end) / 3;
		n = MIN(n, nmax);
		for (i = 0; i < n; i++) {
			const uint32_t v = (uint32_t)*src++;

			dst[0] = (uint8_t)(v & 0xFFU);
			dst[1] = (uint8_t)((v >> 8) & 0xFFU);
			dst[2] = (uint8_t)((v >> 16) & 0xFFU);
			dst += 3;
		}
	}

	return samples;
}

static inline void pcm_put_u16_wrap(uint16_t **dstp, uint16_t val, struct cir_buf_sink *sink)
{
	uint16_t *dst = cir_buf_wrap(*dstp, sink->buf_start, sink->buf_end);

	*dst++ = val;
	*dstp = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
}

/* 2x24bit samples are packed into 3x16bit samples for hda link dma */
static int pcm_convert_s24_c32_to_s24_c24_link_gtw(const struct cir_buf_source *source,
						   uint32_t src_channels, struct cir_buf_sink *sink,
						   uint32_t sink_channels, size_t samples,
						   uint32_t chmap)
{
	const int32_t *src = source->ptr;
	uint16_t *dst = sink->ptr;
	size_t processed;

	if (samples & 1U)
		return -EINVAL;

	for (processed = 0; processed < samples; ) {
		size_t pairs, src_pairs, dst_pairs, n_pairs, i;

		src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
		dst = cir_buf_wrap(dst, sink->buf_start, sink->buf_end);
		pairs = (samples - processed) >> 1;
		src_pairs = (cir_buf_bytes_without_wrap(src, source->buf_end) >>
			     BYTES_TO_S32_SAMPLES) >> 1;
		dst_pairs = cir_buf_bytes_without_wrap(dst, sink->buf_end) / 6;
		n_pairs = MIN(pairs, MIN(src_pairs, dst_pairs));
		if (n_pairs > 0) {
			for (i = 0; i < n_pairs; i++) {
				*dst++ = (uint16_t)((src[0] >> 8) & 0xFFFF);
				*dst++ = (uint16_t)(((src[0] & 0xFF) << 8) |
						    ((src[1] >> 16) & 0xFF));
				*dst++ = (uint16_t)(src[1] & 0xFFFF);
				src += 2;
			}
			processed += n_pairs * 2;
		} else {
			int32_t s0, s1;

			s0 = *src++;
			src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
			s1 = *src++;
			src = source_cir_buf_wrap(src, source->buf_start, source->buf_end);
			pcm_put_u16_wrap(&dst, (uint16_t)((s0 >> 8) & 0xFFFF), sink);
			pcm_put_u16_wrap(&dst, (uint16_t)(((s0 & 0xFF) << 8) |
							  ((s1 >> 16) & 0xFF)), sink);
			pcm_put_u16_wrap(&dst, (uint16_t)(s1 & 0xFFFF), sink);
			processed += 2;
		}
	}

	return samples;
}
#endif /* CONFIG_PCM_CONVERTER_FORMAT_S24_C24_AND_S24_C32 */

const struct pcm_func_map pcm_func_map[] = {
#if CONFIG_PCM_CONVERTER_FORMAT_U8
	{ SOF_IPC_FRAME_U8, SOF_IPC_FRAME_U8, just_copy_1b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_U8 && CONFIG_PCM_CONVERTER_FORMAT_S32LE
	{ SOF_IPC_FRAME_U8, SOF_IPC_FRAME_S32_LE, pcm_convert_u8_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_U8, pcm_convert_s32_to_u8 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_A_LAW
	{ SOF_IPC_FRAME_A_LAW, SOF_IPC_FRAME_A_LAW, just_copy_1b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_A_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE
	{ SOF_IPC_FRAME_A_LAW, SOF_IPC_FRAME_S32_LE, pcm_convert_alaw_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_A_LAW, pcm_convert_s32_to_alaw },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_MU_LAW
	{ SOF_IPC_FRAME_MU_LAW, SOF_IPC_FRAME_MU_LAW, just_copy_1b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_MU_LAW && CONFIG_PCM_CONVERTER_FORMAT_S32LE
	{ SOF_IPC_FRAME_MU_LAW, SOF_IPC_FRAME_S32_LE, pcm_convert_mulaw_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_MU_LAW, pcm_convert_s32_to_mulaw },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, just_copy_2b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S24_4LE, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24_3LE
	{ SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_3LE, just_copy_3b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24LE && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S24_4LE, pcm_convert_s16_to_s24 },
	{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S16_LE, pcm_convert_s24_to_s16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, pcm_convert_s16_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, pcm_convert_s32_to_s16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE, pcm_convert_s24_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, pcm_convert_s32_to_s24 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, pcm_convert_s32_to_s24_be },
	{ SOF_IPC_FRAME_S24_4LE_MSB, SOF_IPC_FRAME_S32_LE, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT
	{ SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_FLOAT, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_FLOAT, pcm_convert_s16_to_f },
	{ SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_S16_LE, pcm_convert_f_to_s16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_FLOAT, pcm_convert_s24_to_f },
	{ SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_S24_4LE, pcm_convert_f_to_s24 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S32LE
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_FLOAT, pcm_convert_s32_to_f },
	{ SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_S32_LE, pcm_convert_f_to_s32 },
#endif
};

const size_t pcm_func_count = ARRAY_SIZE(pcm_func_map);

const struct pcm_func_vc_map pcm_func_vc_map[] = {
#if CONFIG_PCM_CONVERTER_FORMAT_S16_C16_AND_S16_C32
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		pcm_convert_s16_c16_to_s16_c32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE,
		pcm_convert_s16_c32_to_s16_c16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S32_C32
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE,
		pcm_convert_s16_c32_to_s32_c32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		pcm_convert_s32_c32_to_s16_c32 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S24_C32
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		pcm_convert_s16_c32_to_s24_c32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		pcm_convert_s24_c32_to_s16_c32 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_U8 && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_U8, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_U8,
		just_copy_2b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		just_copy_4b },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE,
		pcm_convert_s24_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		pcm_convert_s32_to_s24 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24LE && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		pcm_convert_s16_to_s24 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE,
		pcm_convert_s24_to_s16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24_C24_AND_S24_C32
	{ SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		pcm_convert_s24_c24_to_s24_c32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_4LE,
		pcm_convert_s24_c32_to_s24_c24 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_3LE,
		pcm_convert_s24_c32_to_s24_c24_link_gtw },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S16_C32_AND_S16_C32
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB && CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE_MSB, pcm_convert_s24_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE, pcm_convert_s32_to_s24 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE_MSB, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S32LE && CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE_MSB, pcm_convert_s32_to_s24_be },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S32_LE, just_copy_4b },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_S24_4LE_MSB && CONFIG_PCM_CONVERTER_FORMAT_S16LE
	{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE_MSB, pcm_convert_s16_to_s32 },
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, SOF_IPC_FRAME_S16_LE,
		SOF_IPC_FRAME_S16_LE, pcm_convert_s32_to_s16 },
#endif
#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT && CONFIG_PCM_CONVERTER_FORMAT_S24LE
	{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_FLOAT,
		SOF_IPC_FRAME_FLOAT, pcm_convert_s24_to_f },
	{ SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_FLOAT, SOF_IPC_FRAME_S32_LE,
		SOF_IPC_FRAME_S24_4LE, pcm_convert_f_to_s24 },
#endif
};

const size_t pcm_func_vc_count = ARRAY_SIZE(pcm_func_vc_map);

#endif /* PCM_CONVERTER_RISCV_SIMD */
