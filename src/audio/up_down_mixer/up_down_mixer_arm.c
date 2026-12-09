// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * ARM SIMD and DSP mix kernel of the up/down mixer.
 *
 * Targets ARMv7E-M / ARMv8-M DSP (Cortex-M7, Cortex-M33) with SMULL/SMLAL
 * 64-bit MAC instructions and branchless Thumb-2 half-away-from-zero rounding,
 * and AArch64 NEON (Cortex-A55) with 128-bit 4-frame vectorization.
 *
 * Every code path is bit-exact with the generic C kernel in
 * up_down_mixer_generic.c, including saturation, rounding ties and
 * (-1) x (-1) products.
 */

#include "up_down_mixer.h"

#if SOF_USE_ARM_SIMD(UP_DOWN_MIXER)

#include <sof/audio/arm_simd.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/*
 * Determine whether a matrix row is guaranteed never to saturate during
 * 64-bit Q1.63 accumulation or 32-bit output rounding, for all possible
 * input samples x in [-2^31, 2^31 - 1].
 *
 * Each product is P_t = 2 * x_t * c_t with |P_t| <= 2^32 * |c_t|.
 * - If sum(|c_t|) < 2^31: |acc| <= 2^63 - 2^32 at every step, so neither
 *   intermediate accumulation nor rounding can saturate.
 * - If all c_t >= 0 and sum(c_t) == 2^31 (e.g., 0.5 + 0.5 stereo->mono and
 *   7.1->5.1 surround): -2^63 <= acc <= 2^63 - 2^32 at every step, so
 *   accumulation never saturates and (acc/2 + 0x3fffffff) >> 31 maps
 *   [-2^63, -0x7fffffff80000000] directly to INT32_MIN.
 *
 * All 44 default conversions satisfy this invariant, enabling branchless
 * single-cycle SMULL/SMLAL or NEON VMLAL accumulation.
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

#if (defined(__aarch64__) && defined(__ARM_NEON)) || \
	(defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1))

/* Check whether the entire matrix is a 1:1 identity channel copy */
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

/* Check whether the matrix is a mono-to-stereo exact copy */
static inline bool udm_is_mono_to_stereo_copy(const struct up_down_mixer_matrix *m)
{
	return m->in_channels == 1 && m->out_channels == 2 &&
	       m->rows[0].copy && m->rows[0].in_slot[0] == 0 &&
	       m->rows[1].copy && m->rows[1].in_slot[0] == 0;
}

/* Check whether the matrix is a 0.5/0.5 stereo-to-mono downmix */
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

#endif /* (__aarch64__ && __ARM_NEON) || __ARM_FEATURE_DSP */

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

/* Check whether every output row is a pure channel copy or silence (upmix/routing) */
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

/*
 * Contiguous frame-major routing for pure copy/zero upmix matrices
 * (e.g. mono/stereo -> 5.1/7.1, 5.1 -> 7.1). Writes each output channel
 * exactly once per frame in a single pass with zero stack staging array.
 */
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
 * Exact Q1.63 saturating MAC matching AE_MULAF32S / up_down_mixer_generic.c,
 * used only when a custom matrix row can overflow 64-bit accumulation.
 */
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
 * Path 1: AArch64 NEON 128-bit Vector Kernel (4 frames per iteration)
 */
#if defined(__aarch64__) && defined(__ARM_NEON)

/*
 * Exact branchless half-away-from-zero rounding for 4 Q1.62 accumulators
 * (acc = sum(x * c), representing q = 2 * acc in Q1.63):
 *   out = (acc + 0x40000000 + (acc >> 63)) >> 31
 */
static inline int32x4_t neon_round_q62(int64x2_t acc0, int64x2_t acc1)
{
	const int64x2_t half = vdupq_n_s64(INT64_C(0x40000000));
	const int64x2_t b0 = vaddq_s64(half, vshrq_n_s64(acc0, 63));
	const int64x2_t b1 = vaddq_s64(half, vshrq_n_s64(acc1, 63));
	const int32x2_t r0 = vshrn_n_s64(vaddq_s64(acc0, b0), 31);
	const int32x2_t r1 = vshrn_n_s64(vaddq_s64(acc1, b1), 31);

	return vcombine_s32(r0, r1);
}

/*
 * Exact branchless half-away-from-zero rounding for 4 Q1.46 accumulators
 * (s16 input without pre-shifting: acc = sum(x16 * c), q = acc << 17):
 *   out = (acc + 0x4000 + (acc >> 63)) >> 15
 */
static inline int32x4_t neon_round_q46(int64x2_t acc0, int64x2_t acc1)
{
	const int64x2_t half = vdupq_n_s64(INT64_C(0x4000));
	const int64x2_t b0 = vaddq_s64(half, vshrq_n_s64(acc0, 63));
	const int64x2_t b1 = vaddq_s64(half, vshrq_n_s64(acc1, 63));
	const int32x2_t r0 = vshrn_n_s64(vaddq_s64(acc0, b0), 15);
	const int32x2_t r1 = vshrn_n_s64(vaddq_s64(acc1, b1), 15);

	return vcombine_s32(r0, r1);
}

static inline int32_t scalar_round_q62(int64_t acc)
{
	const int64_t bias = INT64_C(0x40000000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 31);
}

static inline int32_t scalar_round_q46(int64_t acc)
{
	const int64_t bias = INT64_C(0x4000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 15);
}

static inline __attribute__((always_inline))
void udm_mix32_neon(const struct up_down_mixer_matrix *m, const int32_t *in,
		    int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

		for (n = 0; n + 4 <= total; n += 4) {
			int32x4_t v = vld1q_s32(in + n);

			if (shift) {
				v = vreinterpretq_s32_u32(vshlq_n_u32(vreinterpretq_u32_s32(v),
								      8));
			}
			vst1q_s32(out + n, v);
		}
		for (; n < total; n++) {
			out[n] = udm_load32(in[n], shift);
		}
		return;
	}

	if (udm_is_mono_to_stereo_copy(m)) {
		for (n = 0; n + 4 <= frames; n += 4) {
			int32x4_t v = vld1q_s32(in + n);

			if (shift) {
				v = vreinterpretq_s32_u32(vshlq_n_u32(vreinterpretq_u32_s32(v),
								      8));
			}
			vst1q_s32(out + 2 * n, vzip1q_s32(v, v));
			vst1q_s32(out + 2 * n + 4, vzip2q_s32(v, v));
		}
		for (; n < frames; n++) {
			const int32_t v = udm_load32(in[n], shift);

			out[2 * n] = v;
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
			const uint32_t slot = row->in_slot[0];
			const int32_t *x = in + slot;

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
			const int32_t *x = in;
			int32x4_t vcoef[UP_DOWN_MIXER_MAX_CHANNELS];
			uint32_t slot[UP_DOWN_MIXER_MAX_CHANNELS];

			for (t = 0; t < num_terms; t++) {
				slot[t] = row->in_slot[t];
				vcoef[t] = vdupq_n_s32(row->coef[t]);
			}

			for (n = 0; n + 4 <= frames; n += 4) {
				const int32_t *x0 = x;
				const int32_t *x1 = x + in_ch;
				const int32_t *x2 = x + 2 * in_ch;
				const int32_t *x3 = x + 3 * in_ch;
				int32x4_t vx;
				int64x2_t acc0, acc1;
				int32x4_t res;

				vx = (int32x4_t){
					udm_load32(x0[slot[0]], shift),
					udm_load32(x1[slot[0]], shift),
					udm_load32(x2[slot[0]], shift),
					udm_load32(x3[slot[0]], shift),
				};
				acc0 = vmull_s32(vget_low_s32(vx), vget_low_s32(vcoef[0]));
				acc1 = vmull_high_s32(vx, vcoef[0]);

				for (t = 1; t < num_terms; t++) {
					vx = (int32x4_t){
						udm_load32(x0[slot[t]], shift),
						udm_load32(x1[slot[t]], shift),
						udm_load32(x2[slot[t]], shift),
						udm_load32(x3[slot[t]], shift),
					};
					acc0 = vmlal_s32(acc0, vget_low_s32(vx),
							 vget_low_s32(vcoef[t]));
					acc1 = vmlal_high_s32(acc1, vx, vcoef[t]);
				}

				res = neon_round_q62(acc0, acc1);
				o[0] = vgetq_lane_s32(res, 0);
				o[out_ch] = vgetq_lane_s32(res, 1);
				o[2 * out_ch] = vgetq_lane_s32(res, 2);
				o[3 * out_ch] = vgetq_lane_s32(res, 3);
				x += 4 * in_ch;
				o += 4 * out_ch;
			}

			for (; n < frames; n++) {
				int64_t acc = (int64_t)udm_load32(x[slot[0]], shift) * row->coef[0];

				for (t = 1; t < num_terms; t++) {
					acc += (int64_t)udm_load32(x[slot[t]], shift) *
					       row->coef[t];
				}
				*o = scalar_round_q62(acc);
				x += in_ch;
				o += out_ch;
			}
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
	udm_mix32_neon(m, in, out, frames, 0);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32_neon(m, in, out, frames, 8);
}

void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

		for (n = 0; n + 4 <= total; n += 4) {
			const int16x4_t v = vld1_s16(in + n);

			vst1q_s32(out + n, vshll_n_s16(v, 16));
		}
		for (; n < total; n++) {
			out[n] = udm_widen16(in[n]);
		}
		return;
	}

	if (udm_is_mono_to_stereo_copy(m)) {
		for (n = 0; n + 4 <= frames; n += 4) {
			const int32x4_t v = vshll_n_s16(vld1_s16(in + n), 16);

			vst1q_s32(out + 2 * n, vzip1q_s32(v, v));
			vst1q_s32(out + 2 * n + 4, vzip2q_s32(v, v));
		}
		for (; n < frames; n++) {
			const int32_t v = udm_widen16(in[n]);

			out[2 * n] = v;
			out[2 * n + 1] = v;
		}
		return;
	}

	if (udm_is_stereo_to_mono_half(m)) {
		for (n = 0; n + 4 <= frames; n += 4) {
			const int16x4x2_t lr = vld2_s16(in + 2 * n);
			const int32x4_t sum = vaddl_s16(lr.val[0], lr.val[1]);

			vst1q_s32(out + n, vreinterpretq_s32_u32(
				  vshlq_n_u32(vreinterpretq_u32_s32(sum), 15)));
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
			const uint32_t slot = row->in_slot[0];
			const int16_t *x = in + slot;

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
			const int16_t *x = in;
			int32x4_t vcoef[UP_DOWN_MIXER_MAX_CHANNELS];
			uint32_t slot[UP_DOWN_MIXER_MAX_CHANNELS];

			for (t = 0; t < num_terms; t++) {
				slot[t] = row->in_slot[t];
				vcoef[t] = vdupq_n_s32(row->coef[t]);
			}

			for (n = 0; n + 4 <= frames; n += 4) {
				const int16_t *x0 = x;
				const int16_t *x1 = x + in_ch;
				const int16_t *x2 = x + 2 * in_ch;
				const int16_t *x3 = x + 3 * in_ch;
				int32x4_t vx;
				int64x2_t acc0, acc1;
				int32x4_t res;

				vx = (int32x4_t){
					x0[slot[0]], x1[slot[0]], x2[slot[0]], x3[slot[0]],
				};
				acc0 = vmull_s32(vget_low_s32(vx), vget_low_s32(vcoef[0]));
				acc1 = vmull_high_s32(vx, vcoef[0]);

				for (t = 1; t < num_terms; t++) {
					vx = (int32x4_t){
						x0[slot[t]], x1[slot[t]],
						x2[slot[t]], x3[slot[t]],
					};
					acc0 = vmlal_s32(acc0, vget_low_s32(vx),
							 vget_low_s32(vcoef[t]));
					acc1 = vmlal_high_s32(acc1, vx, vcoef[t]);
				}

				res = neon_round_q46(acc0, acc1);
				o[0] = vgetq_lane_s32(res, 0);
				o[out_ch] = vgetq_lane_s32(res, 1);
				o[2 * out_ch] = vgetq_lane_s32(res, 2);
				o[3 * out_ch] = vgetq_lane_s32(res, 3);
				x += 4 * in_ch;
				o += 4 * out_ch;
			}

			for (; n < frames; n++) {
				int64_t acc = (int64_t)x[slot[0]] * row->coef[0];

				for (t = 1; t < num_terms; t++) {
					acc += (int64_t)x[slot[t]] * row->coef[t];
				}
				*o = scalar_round_q46(acc);
				x += in_ch;
				o += out_ch;
			}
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

/*
 * Path 2: ARMv7E-M / ARMv8-M DSP Kernel (Cortex-M7, Cortex-M33)
 */
#elif defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)

/* 1-cycle 32x32->64 signed multiply (initializes accumulator for term 0) */
static inline void arm_smull_lohi(uint32_t *lo, int32_t *hi, int32_t a, int32_t b)
{
	__asm__ ("smull %0, %1, %2, %3"
		 : "=&r" (*lo), "=&r" (*hi)
		 : "r" (a), "r" (b));
}

/* 1-cycle 32x32->64 signed multiply-accumulate */
static inline void arm_smlal_lohi(uint32_t *lo, int32_t *hi, int32_t a, int32_t b)
{
	__asm__ ("smlal %0, %1, %2, %3"
		 : "+r" (*lo), "+r" (*hi)
		 : "r" (a), "r" (b));
}

/*
 * Exact branchless Thumb-2 half-away-from-zero rounding from Q1.62 (hi:lo)
 * to Q1.31:
 *   bias = (hi < 0) ? 0x3fffffff : 0x40000000  = 0x40000000 + (hi >> 31)
 *   res  = ((hi:lo) + bias) >> 31
 */
static inline int32_t arm_round_q62(uint32_t lo, int32_t hi, uint32_t half)
{
	int32_t res;
	uint32_t bias;

	__asm__ (
		"add  %[bias], %[half], %[hi], asr #31\n\t"
		"adds %[lo], %[lo], %[bias]\n\t"
		"adc  %[hi], %[hi], #0\n\t"
		"lsl  %[res], %[hi], #1\n\t"
		"orr  %[res], %[res], %[lo], lsr #31\n\t"
		: [lo] "+r" (lo), [hi] "+r" (hi),
		  [bias] "=&r" (bias), [res] "=&r" (res)
		: [half] "r" (half)
		: "cc"
	);
	return res;
}

/*
 * Exact branchless Thumb-2 half-away-from-zero rounding from Q1.46 (hi:lo)
 * to Q1.31 for 16-bit inputs without pre-shifting (half = 0x4000):
 *   bias = (hi < 0) ? 0x3fff : 0x4000  = 0x4000 + (hi >> 31)
 *   res  = ((hi:lo) + bias) >> 15
 */
static inline int32_t arm_round_q46(uint32_t lo, int32_t hi, uint32_t half)
{
	int32_t res;
	uint32_t bias;

	__asm__ (
		"add  %[bias], %[half], %[hi], asr #31\n\t"
		"adds %[lo], %[lo], %[bias]\n\t"
		"adc  %[hi], %[hi], #0\n\t"
		"lsl  %[res], %[hi], #17\n\t"
		"orr  %[res], %[res], %[lo], lsr #15\n\t"
		: [lo] "+r" (lo), [hi] "+r" (hi),
		  [bias] "=&r" (bias), [res] "=&r" (res)
		: [half] "r" (half)
		: "cc"
	);
	return res;
}

/*
 * Mix one saturation-free row of 32-bit container samples (shift = 0 for s32,
 * 8 for s24). Specializes 1..4 terms (all stereo/5.1/7.1 output conversions
 * and 2..4ch mono downmixes) with 2-frame unrolling and minimal register
 * pressure so coefficients stay in ARM GPRs without stack spills.
 */
static inline __attribute__((always_inline))
void arm_mix32_row_fast_impl(const struct up_down_mixer_row *row, const int32_t *in,
			     int32_t *out, uint32_t frames, uint32_t in_ch,
			     uint32_t out_ch, const int shift)
{
	const uint32_t num_terms = row->num_terms;
	const uint32_t half = 0x40000000U;
	const int32_t *x = in;
	int32_t *o = out;
	uint32_t n;

	switch (num_terms) {
	case 1: {
		const uint32_t s0 = row->in_slot[0];
		const int32_t c0 = row->coef[0];

		for (n = 0; n + 1 < frames; n += 2) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			o[0] = arm_round_q62(lo, hi, half);
			arm_smull_lohi(&lo, &hi, udm_load32(x[in_ch + s0], shift), c0);
			o[out_ch] = arm_round_q62(lo, hi, half);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			o[0] = arm_round_q62(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			o[0] = arm_round_q62(lo, hi, half);

			arm_smull_lohi(&lo, &hi, udm_load32(x1[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s1], shift), c1);
			o[out_ch] = arm_round_q62(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			o[0] = arm_round_q62(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s2], shift), c2);
			o[0] = arm_round_q62(lo, hi, half);

			arm_smull_lohi(&lo, &hi, udm_load32(x1[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s2], shift), c2);
			o[out_ch] = arm_round_q62(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s2], shift), c2);
			o[0] = arm_round_q62(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s2], shift), c2);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s3], shift), c3);
			o[0] = arm_round_q62(lo, hi, half);

			arm_smull_lohi(&lo, &hi, udm_load32(x1[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s2], shift), c2);
			arm_smlal_lohi(&lo, &hi, udm_load32(x1[s3], shift), c3);
			o[out_ch] = arm_round_q62(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s2], shift), c2);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s3], shift), c3);
			o[0] = arm_round_q62(lo, hi, half);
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

		for (n = 0; n < frames; n++) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, udm_load32(x[s0], shift), c0);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s1], shift), c1);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s2], shift), c2);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s3], shift), c3);
			arm_smlal_lohi(&lo, &hi, udm_load32(x[s4], shift), c4);
			o[0] = arm_round_q62(lo, hi, half);
			x += in_ch;
			o += out_ch;
		}
		return;
	}
	default:
		for (n = 0; n < frames; n++) {
			uint32_t lo;
			int32_t hi;
			uint32_t t;

			arm_smull_lohi(&lo, &hi, udm_load32(x[row->in_slot[0]], shift),
				       row->coef[0]);
			for (t = 1; t < num_terms; t++) {
				arm_smlal_lohi(&lo, &hi, udm_load32(x[row->in_slot[t]], shift),
					       row->coef[t]);
			}
			o[0] = arm_round_q62(lo, hi, half);
			x += in_ch;
			o += out_ch;
		}
		return;
	}
}

static __attribute__((noinline))
void arm_mix32_row_fast_s32(const struct up_down_mixer_row *row, const int32_t *in,
			    int32_t *out, uint32_t frames, uint32_t in_ch, uint32_t out_ch)
{
	arm_mix32_row_fast_impl(row, in, out, frames, in_ch, out_ch, 0);
}

static __attribute__((noinline))
void arm_mix32_row_fast_s24(const struct up_down_mixer_row *row, const int32_t *in,
			    int32_t *out, uint32_t frames, uint32_t in_ch, uint32_t out_ch)
{
	arm_mix32_row_fast_impl(row, in, out, frames, in_ch, out_ch, 8);
}

static inline __attribute__((always_inline))
void udm_mix32_arm_dsp(const struct up_down_mixer_matrix *m, const int32_t *in,
		       int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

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
			if (shift) {
				arm_mix32_row_fast_s24(row, in, o, frames, in_ch, out_ch);
			} else {
				arm_mix32_row_fast_s32(row, in, o, frames, in_ch, out_ch);
			}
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
	udm_mix32_arm_dsp(m, in, out, frames, 0);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32_arm_dsp(m, in, out, frames, 8);
}

static __attribute__((noinline))
void arm_mix16_row_fast(const struct up_down_mixer_row *row, const int16_t *in,
			int32_t *out, uint32_t frames, uint32_t in_ch, uint32_t out_ch)
{
	const uint32_t num_terms = row->num_terms;
	const uint32_t half = 0x4000U;
	const int16_t *x = in;
	int32_t *o = out;
	uint32_t n;

	switch (num_terms) {
	case 1: {
		const uint32_t s0 = row->in_slot[0];
		const int32_t c0 = row->coef[0];

		for (n = 0; n + 1 < frames; n += 2) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			o[0] = arm_round_q46(lo, hi, half);
			arm_smull_lohi(&lo, &hi, (int32_t)x[in_ch + s0], c0);
			o[out_ch] = arm_round_q46(lo, hi, half);
			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			o[0] = arm_round_q46(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			o[0] = arm_round_q46(lo, hi, half);

			arm_smull_lohi(&lo, &hi, (int32_t)x1[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s1], c1);
			o[out_ch] = arm_round_q46(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			o[0] = arm_round_q46(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s2], c2);
			o[0] = arm_round_q46(lo, hi, half);

			arm_smull_lohi(&lo, &hi, (int32_t)x1[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s2], c2);
			o[out_ch] = arm_round_q46(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s2], c2);
			o[0] = arm_round_q46(lo, hi, half);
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
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s2], c2);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s3], c3);
			o[0] = arm_round_q46(lo, hi, half);

			arm_smull_lohi(&lo, &hi, (int32_t)x1[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s2], c2);
			arm_smlal_lohi(&lo, &hi, (int32_t)x1[s3], c3);
			o[out_ch] = arm_round_q46(lo, hi, half);

			x += 2 * in_ch;
			o += 2 * out_ch;
		}
		if (n < frames) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s2], c2);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s3], c3);
			o[0] = arm_round_q46(lo, hi, half);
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

		for (n = 0; n < frames; n++) {
			uint32_t lo;
			int32_t hi;

			arm_smull_lohi(&lo, &hi, (int32_t)x[s0], c0);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s1], c1);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s2], c2);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s3], c3);
			arm_smlal_lohi(&lo, &hi, (int32_t)x[s4], c4);
			o[0] = arm_round_q46(lo, hi, half);
			x += in_ch;
			o += out_ch;
		}
		return;
	}
	default:
		for (n = 0; n < frames; n++) {
			uint32_t lo;
			int32_t hi;
			uint32_t t;

			arm_smull_lohi(&lo, &hi, (int32_t)x[row->in_slot[0]], row->coef[0]);
			for (t = 1; t < num_terms; t++) {
				arm_smlal_lohi(&lo, &hi, (int32_t)x[row->in_slot[t]],
					       row->coef[t]);
			}
			o[0] = arm_round_q46(lo, hi, half);
			x += in_ch;
			o += out_ch;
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

	/* Fast packed 32-bit halfword-pair widening for identity copies */
	if (udm_is_identity_copy(m)) {
		const uint32_t total = frames * in_ch;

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
		n = 0;
		if (((uintptr_t)in & 3U) == 0U) {
			for (; n + 2 <= frames; n += 2) {
				const uint32_t p0 = *(const uint32_t *)(in + 2 * n);
				const uint32_t p1 = *(const uint32_t *)(in + 2 * n + 2);
				const int32_t s0 = arm_sxth((int32_t)p0) + ((int32_t)p0 >> 16);
				const int32_t s1 = arm_sxth((int32_t)p1) + ((int32_t)p1 >> 16);

				out[n + 0] = (int32_t)((uint32_t)s0 << 15);
				out[n + 1] = (int32_t)((uint32_t)s1 << 15);
			}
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
			arm_mix16_row_fast(row, in, o, frames, in_ch, out_ch);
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

/*
 * Path 3: ARM without DSP/NEON extensions (e.g. Cortex-M0/M3 fallback)
 */
#else

static inline int32_t arm_c_round_q62(int64_t acc)
{
	const int64_t bias = INT64_C(0x40000000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 31);
}

static inline int32_t arm_c_round_q46(int64_t acc)
{
	const int64_t bias = INT64_C(0x4000) + (acc >> 63);

	return (int32_t)((acc + bias) >> 15);
}

static inline __attribute__((always_inline))
void udm_mix32_arm_c(const struct up_down_mixer_matrix *m, const int32_t *in,
		     int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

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

			for (n = 0; n < frames; n++) {
				*o = udm_load32(*x, shift);
				x += in_ch;
				o += out_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n < frames; n++) {
				*o = 0;
				o += out_ch;
			}
		} else if (udm_row_no_sat(row)) {
			const int32_t *x = in;

			for (n = 0; n < frames; n++) {
				int64_t acc = (int64_t)udm_load32(x[row->in_slot[0]], shift) *
					      row->coef[0];

				for (t = 1; t < num_terms; t++) {
					acc += (int64_t)udm_load32(x[row->in_slot[t]], shift) *
					       row->coef[t];
				}
				*o = arm_c_round_q62(acc);
				x += in_ch;
				o += out_ch;
			}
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
	udm_mix32_arm_c(m, in, out, frames, 0);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32_arm_c(m, in, out, frames, 8);
}

void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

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

			for (n = 0; n < frames; n++) {
				*o = udm_widen16(*x);
				x += in_ch;
				o += out_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n < frames; n++) {
				*o = 0;
				o += out_ch;
			}
		} else if (udm_row_no_sat(row)) {
			const int16_t *x = in;

			for (n = 0; n < frames; n++) {
				int64_t acc = (int64_t)x[row->in_slot[0]] * row->coef[0];

				for (t = 1; t < num_terms; t++) {
					acc += (int64_t)x[row->in_slot[t]] * row->coef[t];
				}
				*o = arm_c_round_q46(acc);
				x += in_ch;
				o += out_ch;
			}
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

#endif /* __aarch64__ / __ARM_FEATURE_DSP */

#endif /* SOF_USE_ARM_SIMD(UP_DOWN_MIXER) */
