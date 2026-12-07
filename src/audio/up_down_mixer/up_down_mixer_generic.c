// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * Generic C mix kernel of the up/down mixer: the reference implementation.
 * The arithmetic models the HiFi operations used by the HiFi kernels so that
 * all kernels give bit-exact results.
 */

#include "up_down_mixer.h"

#if SOF_USE_HIFI(NONE, UP_DOWN_MIXER) && !SOF_USE_ARM_SIMD(UP_DOWN_MIXER) && \
	!SOF_USE_RISCV_SIMD(UP_DOWN_MIXER)

#include <stdint.h>

/*
 * AE_MULAF32S: the exact Q1.63 product (x * c) << 1 added to the accumulator
 * with 64-bit saturation. (-1) x (-1) adds 2^63, so it saturates only when
 * acc >= 0.
 */
static inline int64_t udm_mac(int64_t acc, int32_t x, int32_t c)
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

/* AE_ROUND32F64SSYM: Q1.63 to Q1.31, rounded half away from zero, saturated */
static inline int32_t udm_round(int64_t q)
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

/* 16-bit sample to Q1.31 */
static inline int32_t udm_widen(int16_t x)
{
	return (int32_t)x * 65536;
}

/*
 * 32-bit container sample to Q1.31: shift 0 for 32-bit samples, 8 for 24-bit
 * samples LSB-aligned in the container (the top byte is shifted out).
 */
static inline int32_t udm_load32(int32_t x, const int shift)
{
	return (int32_t)((uint32_t)x << shift);
}

/*
 * Mix 32-bit container samples. Always inlined, so that shift is a constant
 * in each caller and the 32-bit path has no shift.
 */
static inline __attribute__((always_inline))
void udm_mix32(const struct up_down_mixer_matrix *m, const int32_t *in,
	       int32_t *out, uint32_t frames, const int shift)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];

		if (row->copy) {
			const uint32_t slot = row->in_slot[0];

			for (n = 0; n < frames; n++) {
				out[n * out_ch + r] = udm_load32(in[n * in_ch + slot], shift);
			}
		} else if (!row->num_terms) {
			for (n = 0; n < frames; n++) {
				out[n * out_ch + r] = 0;
			}
		} else {
			for (n = 0; n < frames; n++) {
				const int32_t *x = in + n * in_ch;
				int64_t acc = 0;

				for (t = 0; t < row->num_terms; t++) {
					acc = udm_mac(acc, udm_load32(x[row->in_slot[t]], shift),
						      row->coef[t]);
				}

				out[n * out_ch + r] = udm_round(acc);
			}
		}
	}
}

void up_down_mixer_mix_s32(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32(m, in, out, frames, 0);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	udm_mix32(m, in, out, frames, 8);
}

void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	uint32_t r, n, t;

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];

		if (row->copy) {
			const uint32_t slot = row->in_slot[0];

			for (n = 0; n < frames; n++) {
				out[n * out_ch + r] = udm_widen(in[n * in_ch + slot]);
			}
		} else if (!row->num_terms) {
			for (n = 0; n < frames; n++) {
				out[n * out_ch + r] = 0;
			}
		} else {
			for (n = 0; n < frames; n++) {
				const int16_t *x = in + n * in_ch;
				int64_t acc = 0;

				for (t = 0; t < row->num_terms; t++) {
					acc = udm_mac(acc, udm_widen(x[row->in_slot[t]]),
						      row->coef[t]);
				}

				out[n * out_ch + r] = udm_round(acc);
			}
		}
	}
}

#endif /* SOF_USE_HIFI(NONE, UP_DOWN_MIXER) */
