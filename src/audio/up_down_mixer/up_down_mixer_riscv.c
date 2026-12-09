// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * RISC-V SIMD and DSP mix kernel of the up/down mixer.
 *
 * Targets RV32IM / RV64IM dual-issue pipelines (such as ESP32-P4 and ESP32-C6)
 * with 2-frame unrolled 64-bit MAC loops, specialized 1..4 term rows,
 * branchless Q1.62/Q1.46 half-away-from-zero rounding, and ESP32-P4 PIE
 * 128-bit vector SIMD paths when CONFIG_ESP32P4_PIE_SIMD is enabled.
 *
 * Every code path is bit-exact with the generic C kernel in
 * up_down_mixer_generic.c, including saturation, rounding ties and
 * (-1) x (-1) products.
 */

#include "up_down_mixer.h"

#if SOF_USE_RISCV_SIMD(UP_DOWN_MIXER)

#include <stdbool.h>
#include <stdint.h>

#if defined(__riscv) && defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define UDM_USE_ESP32P4_PIE 1
#else
#define UDM_USE_ESP32P4_PIE 0
#endif

/*
 * Determine whether a matrix row is guaranteed never to saturate during
 * 64-bit Q1.63 accumulation or 32-bit output rounding, for all possible
 * input samples x in [-2^31, 2^31 - 1].
 *
 * See up_down_mixer_arm.c for the full range proof. All 44 default
 * conversions satisfy this invariant.
 */
static inline bool udm_row_no_sat(const struct up_down_mixer_row *row)
{
	uint64_t sum = 0;
	bool all_nonneg = true;
	int t;

	for (t = 0; t < row->num_terms; t++) {
		const int32_t c = row->coef[t];

		if (c < 0) {
			all_nonneg = false;
			sum += (uint64_t)(-(int64_t)c);
		} else {
			sum += (uint64_t)c;
		}
	}

	return sum < 0x80000000ULL || (all_nonneg && sum == 0x80000000ULL);
}

static inline bool udm_is_identity_copy(const struct up_down_mixer_matrix *m)
{
	uint32_t r;

	if (m->in_channels != m->out_channels) {
		return false;
	}

	for (r = 0; r < m->out_channels; r++) {
		if (!m->rows[r].copy || m->rows[r].in_slot[0] != r) {
			return false;
		}
	}

	return true;
}

static inline bool udm_is_mono_to_stereo_copy(const struct up_down_mixer_matrix *m)
{
	return m->in_channels == 1 && m->out_channels == 2 &&
	       m->rows[0].copy && m->rows[0].in_slot[0] == 0 &&
	       m->rows[1].copy && m->rows[1].in_slot[0] == 0;
}

static inline bool udm_is_stereo_to_mono_half(const struct up_down_mixer_matrix *m)
{
	const struct up_down_mixer_row *row = &m->rows[0];

	if (m->in_channels != 2 || m->out_channels != 1 || row->copy || row->num_terms != 2) {
		return false;
	}

	if (row->coef[0] != 0x40000000 || row->coef[1] != 0x40000000) {
		return false;
	}

	return (row->in_slot[0] == 0 && row->in_slot[1] == 1) ||
	       (row->in_slot[0] == 1 && row->in_slot[1] == 0);
}

/* 32-bit container sample to Q1.31 (shift = 0 for s32, 8 for s24) */
static inline int32_t udm_load32(int32_t x, const int shift)
{
	return (int32_t)((uint32_t)x << shift);
}

/* 16-bit sample to Q1.31 */
static inline int32_t udm_widen16(int16_t x)
{
	return (int32_t)((uint32_t)(uint16_t)x << 16);
}

static inline bool udm_is_pure_copy_or_zero(const struct up_down_mixer_matrix *m)
{
	uint32_t r;

	for (r = 0; r < m->out_channels; r++) {
		if (!m->rows[r].copy && m->rows[r].num_terms != 0) {
			return false;
		}
	}

	return true;
}

static inline __attribute__((always_inline))
void udm_route32_fast(const struct up_down_mixer_matrix *m, const int32_t *in,
		      int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint8_t dst[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t src[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t zro[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t n_copy = 0, n_zero = 0, r, n;
	const int32_t *x = in;
	int32_t *o = out;

	for (r = 0; r < out_ch; r++) {
		if (m->rows[r].copy) {
			dst[n_copy] = (uint8_t)r;
			src[n_copy] = m->rows[r].in_slot[0];
			n_copy++;
		} else {
			zro[n_zero++] = (uint8_t)r;
		}
	}

	if (n_copy == 4 && n_zero == 2) {
		const uint32_t d0 = dst[0], d1 = dst[1], d2 = dst[2], d3 = dst[3];
		const uint32_t s0 = src[0], s1 = src[1], s2 = src[2], s3 = src[3];
		const uint32_t z0 = zro[0], z1 = zro[1];

		for (n = 0; n < frames; n++) {
			o[d0] = udm_load32(x[s0], shift);
			o[d1] = udm_load32(x[s1], shift);
			o[d2] = udm_load32(x[s2], shift);
			o[d3] = udm_load32(x[s3], shift);
			o[z0] = 0;
			o[z1] = 0;
			x += in_ch;
			o += out_ch;
		}
		return;
	}

	if (n_copy == 6 && n_zero == 2) {
		const uint32_t d0 = dst[0], d1 = dst[1], d2 = dst[2];
		const uint32_t d3 = dst[3], d4 = dst[4], d5 = dst[5];
		const uint32_t s0 = src[0], s1 = src[1], s2 = src[2];
		const uint32_t s3 = src[3], s4 = src[4], s5 = src[5];
		const uint32_t z0 = zro[0], z1 = zro[1];

		for (n = 0; n < frames; n++) {
			o[d0] = udm_load32(x[s0], shift);
			o[d1] = udm_load32(x[s1], shift);
			o[d2] = udm_load32(x[s2], shift);
			o[d3] = udm_load32(x[s3], shift);
			o[d4] = udm_load32(x[s4], shift);
			o[d5] = udm_load32(x[s5], shift);
			o[z0] = 0;
			o[z1] = 0;
			x += in_ch;
			o += out_ch;
		}
		return;
	}

	for (n = 0; n < frames; n++) {
		for (r = 0; r < n_copy; r++) {
			o[dst[r]] = udm_load32(x[src[r]], shift);
		}
		for (r = 0; r < n_zero; r++) {
			o[zro[r]] = 0;
		}
		x += in_ch;
		o += out_ch;
	}
}

static inline void udm_route16_fast(const struct up_down_mixer_matrix *m, const int16_t *in,
				    int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint8_t dst[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t src[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t zro[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t n_copy = 0, n_zero = 0, r, n;
	const int16_t *x = in;
	int32_t *o = out;

	for (r = 0; r < out_ch; r++) {
		if (m->rows[r].copy) {
			dst[n_copy] = (uint8_t)r;
			src[n_copy] = m->rows[r].in_slot[0];
			n_copy++;
		} else {
			zro[n_zero++] = (uint8_t)r;
		}
	}

	if (n_copy == 4 && n_zero == 2) {
		const uint32_t d0 = dst[0], d1 = dst[1], d2 = dst[2], d3 = dst[3];
		const uint32_t s0 = src[0], s1 = src[1], s2 = src[2], s3 = src[3];
		const uint32_t z0 = zro[0], z1 = zro[1];

		for (n = 0; n < frames; n++) {
			o[d0] = udm_widen16(x[s0]);
			o[d1] = udm_widen16(x[s1]);
			o[d2] = udm_widen16(x[s2]);
			o[d3] = udm_widen16(x[s3]);
			o[z0] = 0;
			o[z1] = 0;
			x += in_ch;
			o += out_ch;
		}
		return;
	}

	if (n_copy == 6 && n_zero == 2) {
		const uint32_t d0 = dst[0], d1 = dst[1], d2 = dst[2];
		const uint32_t d3 = dst[3], d4 = dst[4], d5 = dst[5];
		const uint32_t s0 = src[0], s1 = src[1], s2 = src[2];
		const uint32_t s3 = src[3], s4 = src[4], s5 = src[5];
		const uint32_t z0 = zro[0], z1 = zro[1];

		for (n = 0; n < frames; n++) {
			o[d0] = udm_widen16(x[s0]);
			o[d1] = udm_widen16(x[s1]);
			o[d2] = udm_widen16(x[s2]);
			o[d3] = udm_widen16(x[s3]);
			o[d4] = udm_widen16(x[s4]);
			o[d5] = udm_widen16(x[s5]);
			o[z0] = 0;
			o[z1] = 0;
			x += in_ch;
			o += out_ch;
		}
		return;
	}

	for (n = 0; n < frames; n++) {
		for (r = 0; r < n_copy; r++) {
			o[dst[r]] = udm_widen16(x[src[r]]);
		}
		for (r = 0; r < n_zero; r++) {
			o[zro[r]] = 0;
		}
		x += in_ch;
		o += out_ch;
	}
}

/*
 * Exact branchless half-away-from-zero rounding from Q1.62 (acc = sum(x * c))
 * to Q1.31. Written in 32-bit halves on RV32 so the compiler emits 8 inline
 * ALU instructions and never calls __ashrdi3 even under -Os.
 */
static inline int32_t riscv_round_q62(int64_t acc)
{
#if defined(__riscv_xlen) && (__riscv_xlen == 64)
	const int64_t bias = INT64_C(0x40000000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 31);
#else
	const uint32_t lo = (uint32_t)acc;
	const int32_t hi = (int32_t)((uint64_t)acc >> 32);
	const uint32_t bias = 0x40000000U + (uint32_t)(hi >> 31);
	const uint32_t lo_r = lo + bias;
	const int32_t hi_r = hi + (lo_r < lo ? 1 : 0);

	return (int32_t)(((uint32_t)hi_r << 1) | (lo_r >> 31));
#endif
}

/*
 * Exact branchless half-away-from-zero rounding from Q1.46 (s16 input without
 * pre-shifting: acc = sum(x16 * c)) to Q1.31.
 */
static inline int32_t riscv_round_q46(int64_t acc)
{
#if defined(__riscv_xlen) && (__riscv_xlen == 64)
	const int64_t bias = INT64_C(0x4000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 15);
#else
	const uint32_t lo = (uint32_t)acc;
	const int32_t hi = (int32_t)((uint64_t)acc >> 32);
	const uint32_t bias = 0x4000U + (uint32_t)(hi >> 31);
	const uint32_t lo_r = lo + bias;
	const int32_t hi_r = hi + (lo_r < lo ? 1 : 0);

	return (int32_t)(((uint32_t)hi_r << 17) | (lo_r >> 15));
#endif
}

/* Exact Q1.63 saturating MAC matching AE_MULAF32S / up_down_mixer_generic.c */
static inline int64_t udm_mac_sat(int64_t acc, int32_t x, int32_t c)
{
	int64_t p;

	if (x == INT32_MIN && c == INT32_MIN) {
		if (acc >= 0) {
			return INT64_MAX;
		}
		return acc + INT64_MAX + 1;
	}

	p = (int64_t)x * c * 2;

	if (p > 0 && acc > INT64_MAX - p) {
		return INT64_MAX;
	}
	if (p < 0 && acc < INT64_MIN - p) {
		return INT64_MIN;
	}

	return acc + p;
}

/* Exact Q1.63 to Q1.31 rounding half away from zero with saturation */
static inline int32_t udm_round_sat(int64_t q)
{
	if (q >= 0) {
		if (q >= INT64_C(0x7fffffff80000000)) {
			return INT32_MAX;
		}
		return (int32_t)((q + INT64_C(0x80000000)) >> 32);
	}

	if (q <= -INT64_C(0x7fffffff80000000)) {
		return INT32_MIN;
	}

	return -(int32_t)((-q + INT64_C(0x80000000)) >> 32);
}

/*
 * ESP32-P4 PIE 128-bit Vector SIMD Helpers (noinline to keep a0/a1 pinned)
 */
#if UDM_USE_ESP32P4_PIE

static __attribute__((noinline))
void pie_copy_s32(const int32_t *in, int32_t *out, uint32_t total)
{
	register const int32_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 8 <= total; n += 8) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n + 4 <= total; n += 4) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VST_128_IP_Q0_A1();
	}
	for (; n < total; n++) {
		out[n] = in[n];
	}
}

static __attribute__((noinline))
void pie_copy_s24_body(const int32_t *in, int32_t *out, uint32_t total)
{
	register const int32_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 8 <= total; n += 8) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_VSL_32_Q1_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n + 4 <= total; n += 4) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_VST_128_IP_Q0_A1();
	}
	for (; n < total; n++) {
		out[n] = udm_load32(in[n], 8);
	}
}

static void pie_copy_s24(const int32_t *in, int32_t *out, uint32_t total)
{
	esp_pie_set_sar(8);
	pie_copy_s24_body(in, out, total);
}

static __attribute__((noinline))
void pie_copy_s16(const int16_t *in, int32_t *out, uint32_t total)
{
	register const int16_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 8 <= total; n += 8) {
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_ZERO_Q0();
		ESP_PIE_VZIP_16_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n < total; n++) {
		out[n] = udm_widen16(in[n]);
	}
}

static __attribute__((noinline))
void pie_mono_to_stereo_s32(const int32_t *in, int32_t *out, uint32_t frames)
{
	register const int32_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 4 <= frames; n += 4) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_ORQ_Q1_Q0_Q0();
		ESP_PIE_VZIP_32_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n < frames; n++) {
		const int32_t v = in[n];

		out[2 * n + 0] = v;
		out[2 * n + 1] = v;
	}
}

static __attribute__((noinline))
void pie_mono_to_stereo_s24_body(const int32_t *in, int32_t *out, uint32_t frames)
{
	register const int32_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 4 <= frames; n += 4) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VSL_32_Q0_Q0();
		ESP_PIE_ORQ_Q1_Q0_Q0();
		ESP_PIE_VZIP_32_Q0_Q1();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n < frames; n++) {
		const int32_t v = udm_load32(in[n], 8);

		out[2 * n + 0] = v;
		out[2 * n + 1] = v;
	}
}

static void pie_mono_to_stereo_s24(const int32_t *in, int32_t *out, uint32_t frames)
{
	esp_pie_set_sar(8);
	pie_mono_to_stereo_s24_body(in, out, frames);
}

static __attribute__((noinline))
void pie_mono_to_stereo_s16(const int16_t *in, int32_t *out, uint32_t frames)
{
	register const int16_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 8 <= frames; n += 8) {
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_ZERO_Q0();
		ESP_PIE_VZIP_16_Q0_Q1();
		/* q0 = [m0..m3]<<16, q1 = [m4..m7]<<16 */
		ESP_PIE_ORQ_Q2_Q1_Q1();
		ESP_PIE_ORQ_Q3_Q1_Q1();
		ESP_PIE_ORQ_Q1_Q0_Q0();
		ESP_PIE_VZIP_32_Q0_Q1();
		ESP_PIE_VZIP_32_Q2_Q3();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
		ESP_PIE_VST_128_IP_Q2_A1();
		ESP_PIE_VST_128_IP_Q3_A1();
	}
	for (; n < frames; n++) {
		const int32_t v = udm_widen16(in[n]);

		out[2 * n + 0] = v;
		out[2 * n + 1] = v;
	}
}

/*
 * Bit-exact 16-bit stereo-to-mono downmix with 0.5/0.5 weights:
 *   out = ((int32_t)L + (int32_t)R) << 15 = ((L << 16) >> 1) + ((R << 16) >> 1)
 * Because L<<16 and R<<16 are even, shifting right by 1 is exact and the
 * sum lies in [-2^31, 2^31 - 65536] without overflow.
 */
static __attribute__((noinline))
void pie_stereo_to_mono_half_s16_body(const int16_t *in, int32_t *out, uint32_t frames)
{
	register const int16_t *src_a0 asm("a0") = in;
	register int32_t *dst_a1 asm("a1") = out;
	uint32_t n = 0;

	for (; n + 8 <= frames; n += 8) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VUNZIP_16_Q0_Q1();
		/* q0 = [L0..L7], q1 = [R0..R7] */
		ESP_PIE_ORQ_Q3_Q1_Q1();
		ESP_PIE_ORQ_Q1_Q0_Q0();
		ESP_PIE_ZERO_Q0();
		ESP_PIE_VZIP_16_Q0_Q1();
		ESP_PIE_ZERO_Q2();
		ESP_PIE_VZIP_16_Q2_Q3();
		/* q0,q1 = L<<16; q2,q3 = R<<16; SAR=1 shifts right by 1 -> <<15 */
		ESP_PIE_VSR_S32_Q0_Q0();
		ESP_PIE_VSR_S32_Q1_Q1();
		ESP_PIE_VSR_S32_Q2_Q2();
		ESP_PIE_VSR_S32_Q3_Q3();
		ESP_PIE_VADD_S32_Q0_Q0_Q2();
		ESP_PIE_VADD_S32_Q1_Q1_Q3();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
	for (; n < frames; n++) {
		out[n] = (int32_t)((uint32_t)((int32_t)in[2 * n] + (int32_t)in[2 * n + 1]) << 15);
	}
}

static void pie_stereo_to_mono_half_s16(const int16_t *in, int32_t *out, uint32_t frames)
{
	esp_pie_set_sar(1);
	pie_stereo_to_mono_half_s16_body(in, out, frames);
}

#endif /* UDM_USE_ESP32P4_PIE */

/*
 * 2-Frame Unrolled Saturation-Free Row Kernels (RV32IM / RV64IM)
 */
static inline __attribute__((always_inline))
void riscv_mix32_row_fast(const struct up_down_mixer_row *row, const int32_t *in,
			  int32_t *out, uint32_t frames, uint32_t in_ch,
			  uint32_t out_ch, const int shift)
{
	const uint32_t num_terms = row->num_terms;
	const int32_t *x = in;
	int32_t *o = out;
	uint32_t n;

	switch (num_terms) {
	case 1: {
		const uint32_t s0 = row->in_slot[0];
		const int32_t c0 = row->coef[0];

		for (n = 0; n + 1 < frames; n += 2) {
			const int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;
			const int64_t acc1 = (int64_t)udm_load32(x[in_ch + s0], shift) * c0;

			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			o[0] = riscv_round_q62((int64_t)udm_load32(x[s0], shift) * c0);
		}
		return;
	}
	case 2: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];

		for (n = 0; n + 1 < frames; n += 2) {
			const int32_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;
			int64_t acc1 = (int64_t)udm_load32(x1[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc1 += (int64_t)udm_load32(x1[s1], shift) * c1;
			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			o[0] = riscv_round_q62(acc0);
		}
		return;
	}
	case 3: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];

		for (n = 0; n + 1 < frames; n += 2) {
			const int32_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;
			int64_t acc1 = (int64_t)udm_load32(x1[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc1 += (int64_t)udm_load32(x1[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			acc1 += (int64_t)udm_load32(x1[s2], shift) * c2;
			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			o[0] = riscv_round_q62(acc0);
		}
		return;
	}
	case 4: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const uint32_t s3 = row->in_slot[3];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];
		const int32_t c3 = row->coef[3];

		for (n = 0; n + 1 < frames; n += 2) {
			const int32_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;
			int64_t acc1 = (int64_t)udm_load32(x1[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc1 += (int64_t)udm_load32(x1[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			acc1 += (int64_t)udm_load32(x1[s2], shift) * c2;
			acc0 += (int64_t)udm_load32(x[s3], shift) * c3;
			acc1 += (int64_t)udm_load32(x1[s3], shift) * c3;
			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			acc0 += (int64_t)udm_load32(x[s3], shift) * c3;
			o[0] = riscv_round_q62(acc0);
		}
		return;
	}
	case 5: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const uint32_t s3 = row->in_slot[3];
		const uint32_t s4 = row->in_slot[4];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];
		const int32_t c3 = row->coef[3];
		const int32_t c4 = row->coef[4];

		for (n = 0; n + 1 < frames; n += 2) {
			const int32_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;
			int64_t acc1 = (int64_t)udm_load32(x1[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc1 += (int64_t)udm_load32(x1[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			acc1 += (int64_t)udm_load32(x1[s2], shift) * c2;
			acc0 += (int64_t)udm_load32(x[s3], shift) * c3;
			acc1 += (int64_t)udm_load32(x1[s3], shift) * c3;
			acc0 += (int64_t)udm_load32(x[s4], shift) * c4;
			acc1 += (int64_t)udm_load32(x1[s4], shift) * c4;
			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)udm_load32(x[s0], shift) * c0;

			acc0 += (int64_t)udm_load32(x[s1], shift) * c1;
			acc0 += (int64_t)udm_load32(x[s2], shift) * c2;
			acc0 += (int64_t)udm_load32(x[s3], shift) * c3;
			acc0 += (int64_t)udm_load32(x[s4], shift) * c4;
			o[0] = riscv_round_q62(acc0);
		}
		return;
	}
	default:
		for (n = 0; n + 1 < frames; n += 2) {
			const int32_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)udm_load32(x[row->in_slot[0]], shift) *
				       row->coef[0];
			int64_t acc1 = (int64_t)udm_load32(x1[row->in_slot[0]], shift) *
				       row->coef[0];
			uint32_t t;

			for (t = 1; t < num_terms; t++) {
				const uint32_t st = row->in_slot[t];
				const int32_t ct = row->coef[t];

				acc0 += (int64_t)udm_load32(x[st], shift) * ct;
				acc1 += (int64_t)udm_load32(x1[st], shift) * ct;
			}
			o[0] = riscv_round_q62(acc0);
			o[out_ch] = riscv_round_q62(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)udm_load32(x[row->in_slot[0]], shift) *
				       row->coef[0];
			uint32_t t;

			for (t = 1; t < num_terms; t++) {
				acc0 += (int64_t)udm_load32(x[row->in_slot[t]], shift) *
					row->coef[t];
			}
			o[0] = riscv_round_q62(acc0);
		}
		return;
	}
}

static inline __attribute__((always_inline))
void udm_mix32_riscv(const struct up_down_mixer_matrix *m, const int32_t *in,
		     int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

#if UDM_USE_ESP32P4_PIE
		/* esp.vld.128.ip / esp.vst.128.ip require 16-byte aligned pointers */
		if ((((uintptr_t)in | (uintptr_t)out) & 15U) == 0U) {
			if (shift) {
				pie_copy_s24(in, out, total);
			} else {
				pie_copy_s32(in, out, total);
			}
			return;
		}
#endif
		for (n = 0; n + 4 <= total; n += 4) {
			out[n + 0] = udm_load32(in[n + 0], shift);
			out[n + 1] = udm_load32(in[n + 1], shift);
			out[n + 2] = udm_load32(in[n + 2], shift);
			out[n + 3] = udm_load32(in[n + 3], shift);
		}
		for (; n < total; n++) {
			out[n] = udm_load32(in[n], shift);
		}
		return;
	}

	if (udm_is_mono_to_stereo_copy(m)) {
#if UDM_USE_ESP32P4_PIE
		if ((((uintptr_t)in | (uintptr_t)out) & 15U) == 0U) {
			if (shift) {
				pie_mono_to_stereo_s24(in, out, frames);
			} else {
				pie_mono_to_stereo_s32(in, out, frames);
			}
			return;
		}
#endif
		for (n = 0; n + 4 <= frames; n += 4) {
			const int32_t v0 = udm_load32(in[n + 0], shift);
			const int32_t v1 = udm_load32(in[n + 1], shift);
			const int32_t v2 = udm_load32(in[n + 2], shift);
			const int32_t v3 = udm_load32(in[n + 3], shift);

			out[2 * n + 0] = v0;
			out[2 * n + 1] = v0;
			out[2 * n + 2] = v1;
			out[2 * n + 3] = v1;
			out[2 * n + 4] = v2;
			out[2 * n + 5] = v2;
			out[2 * n + 6] = v3;
			out[2 * n + 7] = v3;
		}
		for (; n < frames; n++) {
			const int32_t v = udm_load32(in[n], shift);

			out[2 * n + 0] = v;
			out[2 * n + 1] = v;
		}
		return;
	}

	if (udm_is_pure_copy_or_zero(m)) {
		udm_route32_fast(m, in, out, frames, shift);
		return;
	}

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];
		const uint32_t num_terms = row->num_terms;
		int32_t *o = out + r;

		if (row->copy) {
			const int32_t *x = in + row->in_slot[0];

			for (n = 0; n + 4 <= frames; n += 4) {
				o[0] = udm_load32(x[0], shift);
				o[out_ch] = udm_load32(x[in_ch], shift);
				o[2 * out_ch] = udm_load32(x[2 * in_ch], shift);
				o[3 * out_ch] = udm_load32(x[3 * in_ch], shift);
				x += 4 * in_ch;
				o += 4 * out_ch;
			}
			for (; n < frames; n++) {
				*o = udm_load32(*x, shift);
				x += in_ch;
				o += out_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n + 4 <= frames; n += 4) {
				o[0] = 0;
				o[out_ch] = 0;
				o[2 * out_ch] = 0;
				o[3 * out_ch] = 0;
				o += 4 * out_ch;
			}
			for (; n < frames; n++) {
				*o = 0;
				o += out_ch;
			}
		} else if (udm_row_no_sat(row)) {
			riscv_mix32_row_fast(row, in, o, frames, in_ch, out_ch, shift);
		} else {
			const int32_t *x = in;

			for (n = 0; n < frames; n++) {
				int64_t acc = 0;

				for (t = 0; t < num_terms; t++) {
					acc = udm_mac_sat(acc,
							  udm_load32(x[row->in_slot[t]], shift),
							  row->coef[t]);
				}
				*o = udm_round_sat(acc);
				x += in_ch;
				o += out_ch;
			}
		}
	}
}

void up_down_mixer_mix_s32(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32_riscv(m, in, out, frames, 0);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32_riscv(m, in, out, frames, 8);
}

static void riscv_mix16_row_fast(const struct up_down_mixer_row *row, const int16_t *in,
				 int32_t *out, uint32_t frames, uint32_t in_ch, uint32_t out_ch)
{
	const uint32_t num_terms = row->num_terms;
	const int16_t *x = in;
	int32_t *o = out;
	uint32_t n;

	switch (num_terms) {
	case 1: {
		const uint32_t s0 = row->in_slot[0];
		const int32_t c0 = row->coef[0];

		for (n = 0; n + 1 < frames; n += 2) {
			const int64_t acc0 = (int64_t)x[s0] * c0;
			const int64_t acc1 = (int64_t)x[in_ch + s0] * c0;

			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			o[0] = riscv_round_q46((int64_t)x[s0] * c0);
		}
		return;
	}
	case 2: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];

		for (n = 0; n + 1 < frames; n += 2) {
			const int16_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)x[s0] * c0;
			int64_t acc1 = (int64_t)x1[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc1 += (int64_t)x1[s1] * c1;
			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)x[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			o[0] = riscv_round_q46(acc0);
		}
		return;
	}
	case 3: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];

		for (n = 0; n + 1 < frames; n += 2) {
			const int16_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)x[s0] * c0;
			int64_t acc1 = (int64_t)x1[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc1 += (int64_t)x1[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			acc1 += (int64_t)x1[s2] * c2;
			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)x[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			o[0] = riscv_round_q46(acc0);
		}
		return;
	}
	case 4: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const uint32_t s3 = row->in_slot[3];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];
		const int32_t c3 = row->coef[3];

		for (n = 0; n + 1 < frames; n += 2) {
			const int16_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)x[s0] * c0;
			int64_t acc1 = (int64_t)x1[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc1 += (int64_t)x1[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			acc1 += (int64_t)x1[s2] * c2;
			acc0 += (int64_t)x[s3] * c3;
			acc1 += (int64_t)x1[s3] * c3;
			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)x[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			acc0 += (int64_t)x[s3] * c3;
			o[0] = riscv_round_q46(acc0);
		}
		return;
	}
	case 5: {
		const uint32_t s0 = row->in_slot[0];
		const uint32_t s1 = row->in_slot[1];
		const uint32_t s2 = row->in_slot[2];
		const uint32_t s3 = row->in_slot[3];
		const uint32_t s4 = row->in_slot[4];
		const int32_t c0 = row->coef[0];
		const int32_t c1 = row->coef[1];
		const int32_t c2 = row->coef[2];
		const int32_t c3 = row->coef[3];
		const int32_t c4 = row->coef[4];

		for (n = 0; n + 1 < frames; n += 2) {
			const int16_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)x[s0] * c0;
			int64_t acc1 = (int64_t)x1[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc1 += (int64_t)x1[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			acc1 += (int64_t)x1[s2] * c2;
			acc0 += (int64_t)x[s3] * c3;
			acc1 += (int64_t)x1[s3] * c3;
			acc0 += (int64_t)x[s4] * c4;
			acc1 += (int64_t)x1[s4] * c4;
			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)x[s0] * c0;

			acc0 += (int64_t)x[s1] * c1;
			acc0 += (int64_t)x[s2] * c2;
			acc0 += (int64_t)x[s3] * c3;
			acc0 += (int64_t)x[s4] * c4;
			o[0] = riscv_round_q46(acc0);
		}
		return;
	}
	default:
		for (n = 0; n + 1 < frames; n += 2) {
			const int16_t *x1 = x + in_ch;
			int64_t acc0 = (int64_t)x[row->in_slot[0]] * row->coef[0];
			int64_t acc1 = (int64_t)x1[row->in_slot[0]] * row->coef[0];
			uint32_t t;

			for (t = 1; t < num_terms; t++) {
				const uint32_t st = row->in_slot[t];
				const int32_t ct = row->coef[t];

				acc0 += (int64_t)x[st] * ct;
				acc1 += (int64_t)x1[st] * ct;
			}
			o[0] = riscv_round_q46(acc0);
			o[out_ch] = riscv_round_q46(acc1);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			int64_t acc0 = (int64_t)x[row->in_slot[0]] * row->coef[0];
			uint32_t t;

			for (t = 1; t < num_terms; t++) {
				acc0 += (int64_t)x[row->in_slot[t]] * row->coef[t];
			}
			o[0] = riscv_round_q46(acc0);
		}
		return;
	}
}

void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

#if UDM_USE_ESP32P4_PIE
		if ((((uintptr_t)in | (uintptr_t)out) & 15U) == 0U) {
			pie_copy_s16(in, out, total);
			return;
		}
#endif
		n = 0;
		if (((uintptr_t)in & 3U) == 0U) {
			for (; n + 4 <= total; n += 4) {
				const uint32_t p0 = *(const uint32_t *)(in + n);
				const uint32_t p1 = *(const uint32_t *)(in + n + 2);

				out[n + 0] = (int32_t)(p0 << 16);
				out[n + 1] = (int32_t)(p0 & 0xffff0000U);
				out[n + 2] = (int32_t)(p1 << 16);
				out[n + 3] = (int32_t)(p1 & 0xffff0000U);
			}
		}
		for (; n < total; n++) {
			out[n] = udm_widen16(in[n]);
		}
		return;
	}

	if (udm_is_mono_to_stereo_copy(m)) {
#if UDM_USE_ESP32P4_PIE
		if ((((uintptr_t)in | (uintptr_t)out) & 15U) == 0U) {
			pie_mono_to_stereo_s16(in, out, frames);
			return;
		}
#endif
		n = 0;
		if (((uintptr_t)in & 3U) == 0U) {
			for (; n + 4 <= frames; n += 4) {
				const uint32_t p0 = *(const uint32_t *)(in + n);
				const uint32_t p1 = *(const uint32_t *)(in + n + 2);
				const int32_t v0 = (int32_t)(p0 << 16);
				const int32_t v1 = (int32_t)(p0 & 0xffff0000U);
				const int32_t v2 = (int32_t)(p1 << 16);
				const int32_t v3 = (int32_t)(p1 & 0xffff0000U);

				out[2 * n + 0] = v0;
				out[2 * n + 1] = v0;
				out[2 * n + 2] = v1;
				out[2 * n + 3] = v1;
				out[2 * n + 4] = v2;
				out[2 * n + 5] = v2;
				out[2 * n + 6] = v3;
				out[2 * n + 7] = v3;
			}
		}
		for (; n < frames; n++) {
			const int32_t v = udm_widen16(in[n]);

			out[2 * n + 0] = v;
			out[2 * n + 1] = v;
		}
		return;
	}

	if (udm_is_stereo_to_mono_half(m)) {
#if UDM_USE_ESP32P4_PIE
		if ((((uintptr_t)in | (uintptr_t)out) & 15U) == 0U) {
			pie_stereo_to_mono_half_s16(in, out, frames);
			return;
		}
#endif
		for (n = 0; n + 2 <= frames; n += 2) {
			out[n + 0] = (int32_t)((uint32_t)((int32_t)in[2 * n + 0] +
							  (int32_t)in[2 * n + 1]) << 15);
			out[n + 1] = (int32_t)((uint32_t)((int32_t)in[2 * n + 2] +
							  (int32_t)in[2 * n + 3]) << 15);
		}
		for (; n < frames; n++) {
			out[n] = (int32_t)((uint32_t)((int32_t)in[2 * n] +
						      (int32_t)in[2 * n + 1]) << 15);
		}
		return;
	}

	if (udm_is_pure_copy_or_zero(m)) {
		udm_route16_fast(m, in, out, frames);
		return;
	}

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];
		const uint32_t num_terms = row->num_terms;
		int32_t *o = out + r;

		if (row->copy) {
			const int16_t *x = in + row->in_slot[0];

			for (n = 0; n + 4 <= frames; n += 4) {
				o[0] = udm_widen16(x[0]);
				o[out_ch] = udm_widen16(x[in_ch]);
				o[2 * out_ch] = udm_widen16(x[2 * in_ch]);
				o[3 * out_ch] = udm_widen16(x[3 * in_ch]);
				x += 4 * in_ch;
				o += 4 * out_ch;
			}
			for (; n < frames; n++) {
				*o = udm_widen16(*x);
				x += in_ch;
				o += out_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n + 4 <= frames; n += 4) {
				o[0] = 0;
				o[out_ch] = 0;
				o[2 * out_ch] = 0;
				o[3 * out_ch] = 0;
				o += 4 * out_ch;
			}
			for (; n < frames; n++) {
				*o = 0;
				o += out_ch;
			}
		} else if (udm_row_no_sat(row)) {
			riscv_mix16_row_fast(row, in, o, frames, in_ch, out_ch);
		} else {
			const int16_t *x = in;

			for (n = 0; n < frames; n++) {
				int64_t acc = 0;

				for (t = 0; t < num_terms; t++) {
					acc = udm_mac_sat(acc, udm_widen16(x[row->in_slot[t]]),
							  row->coef[t]);
				}
				*o = udm_round_sat(acc);
				x += in_ch;
				o += out_ch;
			}
		}
	}
}

#endif /* SOF_USE_RISCV_SIMD(UP_DOWN_MIXER) */
