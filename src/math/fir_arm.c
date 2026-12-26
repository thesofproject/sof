// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * ARM DSP and AArch64 NEON SIMD 32x16 FIR filter implementation.
 *
 * Targets AArch64 NEON (4-tap vectorized vmlal_s32 for both 1x and 2x
 * outputs) and ARMv7E-M / ARMv8-M DSP (zero-spill 4-tap unrolled SMLAL
 * 64-bit MAC). Bit-exact with fir_generic.c across all tap lengths and
 * shift values.
 */

#include <sof/math/fir_config.h>
#include <sof/common.h>

#if SOF_USE_ARM_SIMD(FILTER)

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/arm_simd.h>
#include <sof/math/fir_generic.h>
#include <user/fir.h>
#include <zephyr/llext/symbol.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define FIR_ARM_USE_NEON 1
#else
#define FIR_ARM_USE_NEON 0
#endif

void fir_reset(struct fir_state_32x16 *fir)
{
	fir->rwi = 0;
	fir->taps = 0;
	fir->length = 0;
	fir->out_shift = 0;
	fir->coef = NULL;
}
EXPORT_SYMBOL(fir_reset);

int fir_delay_size(struct sof_fir_coef_data *config)
{
	if (config->length > SOF_FIR_MAX_LENGTH || config->length < 4)
		return -EINVAL;

	if (config->length & 0x3)
		return -EINVAL;

	return (config->length + 4) * sizeof(int32_t);
}
EXPORT_SYMBOL(fir_delay_size);

int fir_init_coef(struct fir_state_32x16 *fir,
		  struct sof_fir_coef_data *config)
{
	fir->rwi = 0;
	fir->taps = (int)config->length;
	fir->length = (int)fir->taps + 2;
	fir->out_shift = (int)config->out_shift;
	fir->coef = ASSUME_ALIGNED(&config->coef[0], 4);
	return 0;
}
EXPORT_SYMBOL(fir_init_coef);

void fir_init_delay(struct fir_state_32x16 *fir, int32_t **data)
{
	fir->delay = *data;
	*data += fir->length;
}
EXPORT_SYMBOL(fir_init_delay);

#if FIR_ARM_USE_NEON
static inline int32x4_t neon_load_rev4(const int32_t *data_hi)
{
	const int32x4_t v = vld1q_s32(data_hi - 3);
	const int32x4_t r = vrev64q_s32(v);

	return vextq_s32(r, r, 2);
}

static inline int64_t neon_dot_1x(const int16_t **coef_p, const int32_t **data_p, int count)
{
	const int16_t *coef = *coef_p;
	const int32_t *data = *data_p;
	int64x2_t acc0 = vdupq_n_s64(0);
	int64x2_t acc1 = vdupq_n_s64(0);
	int64_t sum = 0;
	int n = 0;

	for (; n + 4 <= count; n += 4) {
		const int32x4_t vc = vmovl_s16(vld1_s16(coef));
		const int32x4_t vd = neon_load_rev4(data);

		acc0 = vmlal_s32(acc0, vget_low_s32(vc), vget_low_s32(vd));
		acc1 = vmlal_high_s32(acc1, vc, vd);
		coef += 4;
		data -= 4;
	}
	sum = vaddvq_s64(vaddq_s64(acc0, acc1));
	for (; n < count; n++)
		sum += (int64_t)(*coef++) * (*data--);

	*coef_p = coef;
	*data_p = data;
	return sum;
}

static inline void neon_dot_2x(const int16_t **coef_p, const int32_t **data_p, int count,
			       int32_t *sample1_p, int64_t *a0_p, int64_t *a1_p)
{
	const int16_t *coef = *coef_p;
	const int32_t *data = *data_p;
	int32_t sample1 = *sample1_p;
	int64x2_t acc0_lo = vdupq_n_s64(0);
	int64x2_t acc0_hi = vdupq_n_s64(0);
	int64x2_t acc1_lo = vdupq_n_s64(0);
	int64x2_t acc1_hi = vdupq_n_s64(0);
	int64_t a0 = *a0_p;
	int64_t a1 = *a1_p;
	int i = 0;

	for (; i + 4 <= count; i += 4) {
		const int32x4_t vc = vmovl_s16(vld1_s16(coef));
		const int32x4_t vd0 = neon_load_rev4(data);
		const int32x4_t vd1 = vextq_s32(vdupq_n_s32(sample1), vd0, 3);

		acc0_lo = vmlal_s32(acc0_lo, vget_low_s32(vc), vget_low_s32(vd0));
		acc0_hi = vmlal_high_s32(acc0_hi, vc, vd0);
		acc1_lo = vmlal_s32(acc1_lo, vget_low_s32(vc), vget_low_s32(vd1));
		acc1_hi = vmlal_high_s32(acc1_hi, vc, vd1);

		sample1 = data[-3];
		coef += 4;
		data -= 4;
	}
	a0 += vaddvq_s64(vaddq_s64(acc0_lo, acc0_hi));
	a1 += vaddvq_s64(vaddq_s64(acc1_lo, acc1_hi));

	for (; i < count; i++) {
		const int16_t tap = *coef++;
		const int32_t sample0 = *data--;

		a1 += (int64_t)tap * sample1;
		a0 += (int64_t)tap * sample0;
		sample1 = sample0;
	}

	*coef_p = coef;
	*data_p = data;
	*sample1_p = sample1;
	*a0_p = a0;
	*a1_p = a1;
}
#else
static inline int64_t arm_dot_1x(const int16_t **coef_p, const int32_t **data_p, int count)
{
	const int16_t *coef = *coef_p;
	const int32_t *data = *data_p;
	int64_t sum = 0;
	int n = 0;

	for (; n + 4 <= count; n += 4) {
		sum += (int64_t)coef[0] * data[0];
		sum += (int64_t)coef[1] * data[-1];
		sum += (int64_t)coef[2] * data[-2];
		sum += (int64_t)coef[3] * data[-3];
		coef += 4;
		data -= 4;
	}
	for (; n < count; n++)
		sum += (int64_t)(*coef++) * (*data--);

	*coef_p = coef;
	*data_p = data;
	return sum;
}

static inline void arm_dot_2x(const int16_t **coef_p, const int32_t **data_p, int count,
			      int32_t *sample1_p, int64_t *a0_p, int64_t *a1_p)
{
	const int16_t *coef = *coef_p;
	const int32_t *data = *data_p;
	int32_t sample1 = *sample1_p;
	int64_t a0 = *a0_p;
	int64_t a1 = *a1_p;
	int i = 0;

	for (; i + 4 <= count; i += 4) {
		int32_t c, d;

		c = coef[0];
		d = data[0];
		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;

		c = coef[1];
		d = data[-1];
		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;

		c = coef[2];
		d = data[-2];
		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;

		c = coef[3];
		d = data[-3];
		a1 += (int64_t)c * sample1;
		a0 += (int64_t)c * d;
		sample1 = d;

		coef += 4;
		data -= 4;
	}
	for (; i < count; i++) {
		const int32_t tap = *coef++;
		const int32_t sample0 = *data--;

		a1 += (int64_t)tap * sample1;
		a0 += (int64_t)tap * sample0;
		sample1 = sample0;
	}

	*coef_p = coef;
	*data_p = data;
	*sample1_p = sample1;
	*a0_p = a0;
	*a1_p = a1;
}
#endif

int32_t fir_32x16(struct fir_state_32x16 *fir, int32_t x)
{
	const int length = fir->length;
	const int taps = fir->taps;
	const int shift = 15 + fir->out_shift;
	const int16_t *coef = &fir->coef[0];
	const int32_t *data;
	int64_t y;
	int n1, n2;

	if (!length)
		return x;

	fir->delay[fir->rwi] = x;
	data = &fir->delay[fir->rwi];

	n1 = ++fir->rwi;
	if (fir->rwi == length)
		fir->rwi = 0;

	n1 = MIN(n1, taps);
	n2 = taps - n1;

#if FIR_ARM_USE_NEON
	y = neon_dot_1x(&coef, &data, n1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		y += neon_dot_1x(&coef, &data, n2);
	}
#else
	y = arm_dot_1x(&coef, &data, n1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		y += arm_dot_1x(&coef, &data, n2);
	}
#endif

	return arm_sat_q31(y >> shift);
}
EXPORT_SYMBOL(fir_32x16);

void fir_32x16_2x(struct fir_state_32x16 *fir, int32_t x0, int32_t x1, int32_t *y0, int32_t *y1)
{
	const int length = fir->length;
	const int taps = fir->taps;
	const int shift = 15 + fir->out_shift;
	const int16_t *coef = &fir->coef[0];
	const int32_t *data;
	int32_t sample1 = x1;
	int64_t a0 = 0;
	int64_t a1 = 0;
	int rwi0, rwi1, n1, n2;

	if (!taps) {
		*y0 = x0;
		*y1 = x1;
		return;
	}

	rwi0 = fir->rwi;
	rwi1 = rwi0 + 1;
	if (rwi1 >= length)
		rwi1 = 0;

	fir->delay[rwi0] = x0;
	fir->delay[rwi1] = x1;

	fir->rwi = rwi1 + 1;
	if (fir->rwi >= length)
		fir->rwi = 0;

	data = &fir->delay[rwi0];
	n1 = MIN(rwi0 + 1, taps);
	n2 = taps - n1;

#if FIR_ARM_USE_NEON
	neon_dot_2x(&coef, &data, n1, &sample1, &a0, &a1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		neon_dot_2x(&coef, &data, n2, &sample1, &a0, &a1);
	}
#else
	arm_dot_2x(&coef, &data, n1, &sample1, &a0, &a1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		arm_dot_2x(&coef, &data, n2, &sample1, &a0, &a1);
	}
#endif

	*y0 = arm_sat_q31(a0 >> shift);
	*y1 = arm_sat_q31(a1 >> shift);
}
EXPORT_SYMBOL(fir_32x16_2x);

#endif /* SOF_USE_ARM_SIMD(FILTER) */
