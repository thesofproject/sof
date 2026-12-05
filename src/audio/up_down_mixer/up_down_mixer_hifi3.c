// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>

/*
 * HiFi3 mix kernel of the up/down mixer, also used on HiFi4 and HiFi5. It is
 * bit-exact with the generic C kernel in up_down_mixer_generic.c.
 */

#include "up_down_mixer.h"

#if SOF_USE_HIFI(3, UP_DOWN_MIXER) || SOF_USE_HIFI(4, UP_DOWN_MIXER) || \
	SOF_USE_HIFI(5, UP_DOWN_MIXER)

#include <xtensa/tie/xt_hifi3.h>
#include <stdint.h>

/* Load the input slot offsets (bytes) and coefficients of a row */
static inline void udm_load_row(const struct up_down_mixer_row *row, int sample_bytes,
				int *offset, ae_int32x2 *coef)
{
	int t;

	for (t = 0; t < row->num_terms; t++) {
		offset[t] = row->in_slot[t] * sample_bytes;
		coef[t] = AE_L32_X((const ae_int32 *)row->coef, t * (int)sizeof(int32_t));
	}
}

/* 32-bit sample at a byte offset */
static inline ae_int32x2 udm_load_s32(const int32_t *x, int offset)
{
	return AE_L32_X((const ae_int32 *)x, offset);
}

void up_down_mixer_mix_s32(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	const int out_stride = out_ch * sizeof(int32_t);
	int offset[UP_DOWN_MIXER_MAX_CHANNELS];
	ae_int32x2 coef[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t r, n;
	int t;

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];
		const int num_terms = row->num_terms;
		const int32_t *x = in;
		ae_int32 *o;

		o = (ae_int32 *)(out + r);

		if (row->copy) {
			const int slot = row->in_slot[0] * sizeof(int32_t);

			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(udm_load_s32(x, slot), o, out_stride);
				x += in_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(AE_ZERO32(), o, out_stride);
			}
		} else {
			udm_load_row(row, sizeof(int32_t), offset, coef);

			for (n = 0; n < frames; n++) {
				ae_f64 acc = AE_ZERO64();

				for (t = 0; t < num_terms; t++) {
					AE_MULAF32S_LL(acc, udm_load_s32(x, offset[t]), coef[t]);
				}

				AE_S32_L_XP(AE_ROUND32F64SSYM(acc), o, out_stride);
				x += in_ch;
			}
		}
	}
}

/*
 * 24-bit sample LSB-aligned in a 32-bit container at a byte offset, widened
 * to Q1.31; the top byte of the container is shifted out.
 */
static inline ae_int32x2 udm_load_s24(const int32_t *x, int offset)
{
	return AE_SLAI32(AE_L32_X((const ae_int32 *)x, offset), 8);
}

void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	const int out_stride = out_ch * sizeof(int32_t);
	int offset[UP_DOWN_MIXER_MAX_CHANNELS];
	ae_int32x2 coef[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t r, n;
	int t;

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];
		const int num_terms = row->num_terms;
		const int32_t *x = in;
		ae_int32 *o;

		o = (ae_int32 *)(out + r);

		if (row->copy) {
			const int slot = row->in_slot[0] * sizeof(int32_t);

			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(udm_load_s24(x, slot), o, out_stride);
				x += in_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(AE_ZERO32(), o, out_stride);
			}
		} else {
			udm_load_row(row, sizeof(int32_t), offset, coef);

			for (n = 0; n < frames; n++) {
				ae_f64 acc = AE_ZERO64();

				for (t = 0; t < num_terms; t++) {
					AE_MULAF32S_LL(acc, udm_load_s24(x, offset[t]), coef[t]);
				}

				AE_S32_L_XP(AE_ROUND32F64SSYM(acc), o, out_stride);
				x += in_ch;
			}
		}
	}
}

/* 16-bit sample at a byte offset, widened to Q1.31 */
static inline ae_int32x2 udm_load_s16(const ae_p16s *x, int offset)
{
	/* AE_L16M gives x << 8 in each 32-bit lane */
	ae_int32x2 v = AE_L16M_X(x, offset);

	return AE_SLAI32(v, 8);
}

void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames)
{
	const uint32_t in_ch = m->in_channels;
	const uint32_t out_ch = m->out_channels;
	const int out_stride = out_ch * sizeof(int32_t);
	int offset[UP_DOWN_MIXER_MAX_CHANNELS];
	ae_int32x2 coef[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t r, n;
	int t;

	for (r = 0; r < out_ch; r++) {
		const struct up_down_mixer_row *row = &m->rows[r];
		const int num_terms = row->num_terms;
		const int16_t *x = in;
		ae_int32 *o;

		o = (ae_int32 *)(out + r);

		if (row->copy) {
			const int slot = row->in_slot[0] * sizeof(int16_t);

			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(udm_load_s16((const ae_p16s *)x, slot), o, out_stride);
				x += in_ch;
			}
		} else if (!num_terms) {
			for (n = 0; n < frames; n++) {
				AE_S32_L_XP(AE_ZERO32(), o, out_stride);
			}
		} else {
			udm_load_row(row, sizeof(int16_t), offset, coef);

			for (n = 0; n < frames; n++) {
				ae_f64 acc = AE_ZERO64();

				for (t = 0; t < num_terms; t++) {
					AE_MULAF32S_LL(acc, udm_load_s16((const ae_p16s *)x,
									 offset[t]),
						       coef[t]);
				}

				AE_S32_L_XP(AE_ROUND32F64SSYM(acc), o, out_stride);
				x += in_ch;
			}
		}
	}
}

#endif /* SOF_USE_HIFI(3/4/5, UP_DOWN_MIXER) */
