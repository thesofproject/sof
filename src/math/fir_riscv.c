// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * RISC-V SIMD/DSP 32x16 FIR filter implementation.
 *
 * Targets RV32IM / RV64IM pipelines (such as ESP32-P4 and ESP32-C6) with
 * compact 4-tap unrolling and low register pressure to avoid callee-saved
 * register spills on 32x32->64 multiply-accumulate loops.
 * Bit-exact with fir_generic.c across all tap lengths and shift values.
 */

#include <sof/math/fir_config.h>
#include <sof/common.h>

#if SOF_USE_RISCV_SIMD(FILTER)

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/math/fir_generic.h>
#include <user/fir.h>
#include <zephyr/llext/symbol.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

static inline int32_t riscv_sat_q31(int64_t val)
{
	if (__builtin_expect(val >= (int64_t)INT32_MIN && val <= (int64_t)INT32_MAX, 1))
		return (int32_t)val;
	return val > INT32_MAX ? INT32_MAX : INT32_MIN;
}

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

	/* Match fir_generic.c / fir_hifi3.c API contract: tap count is a multiple of 4 */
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

static inline int64_t riscv_dot_1x(const int16_t **coef_p, const int32_t **data_p, int count)
{
	const int16_t *coef = *coef_p;
	const int32_t *data = *data_p;
	int64_t acc = 0;
	int n = 0;

	for (; n + 4 <= count; n += 4) {
		acc += (int64_t)coef[0] * data[0];
		acc += (int64_t)coef[1] * data[-1];
		acc += (int64_t)coef[2] * data[-2];
		acc += (int64_t)coef[3] * data[-3];
		coef += 4;
		data -= 4;
	}
	for (; n < count; n++)
		acc += (int64_t)(*coef++) * (*data--);

	*coef_p = coef;
	*data_p = data;
	return acc;
}

static inline void riscv_dot_2x(const int16_t **coef_p, const int32_t **data_p, int count,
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

	y = riscv_dot_1x(&coef, &data, n1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		y += riscv_dot_1x(&coef, &data, n2);
	}

	return riscv_sat_q31(y >> shift);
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

	riscv_dot_2x(&coef, &data, n1, &sample1, &a0, &a1);
	if (n2 > 0) {
		data = &fir->delay[length - 1];
		riscv_dot_2x(&coef, &data, n2, &sample1, &a0, &a1);
	}

	*y0 = riscv_sat_q31(a0 >> shift);
	*y1 = riscv_sat_q31(a1 >> shift);
}
EXPORT_SYMBOL(fir_32x16_2x);

#endif /* SOF_USE_RISCV_SIMD(FILTER) */
