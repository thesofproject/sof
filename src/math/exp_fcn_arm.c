// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/exp_fcn.h>
#include <sof/math/numbers.h>
#include <rtos/symbol.h>
#include <sof/common.h>
#include <stdint.h>

#if defined(SOFM_EXPONENTIAL_ARM)

#if (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define EXP_ARM_DSP 1
#endif

#define SOFM_EXP_ONE_OVER_LOG2_Q30	 1549082005	/* Q2.30 int32(round(1/log(2) * 2^30)) */
#define SOFM_EXP_LOG2_Q31		 1488522236	/* Q1.31 int32(round(log(2) * 2^31)) */
#define SOFM_EXP_FIXED_INPUT_MINUS8	(-1073741824)	/* Q5.27 int32(-8 * 2^27) */
#define SOFM_EXP_FIXED_INPUT_PLUS8	 1073741823	/* Q5.27 int32(8 * 2^27) */
#define SOFM_EXP_LOG10_DIV20_Q27	 15452387	/* Q5.27 int32(round(log(10)/20*2^27)) */

/* Taylor polynomial coefficients for x^3..x^6: uint32(round(1 ./ factorial(3:6) * 2^32)) */
#define SOFM_EXP_TAYLOR_C3		715827883U
#define SOFM_EXP_TAYLOR_C4		178956971U
#define SOFM_EXP_TAYLOR_C5		35791394U
#define SOFM_EXP_TAYLOR_C6		5965232U

static const uint32_t sofm_exp_3bit_lookup[8] = {
	2147483648U, 2433417774U, 2757423586U, 3124570271U,
	1302514674U, 1475942488U, 1672461947U, 1895147668U
};

static __always_inline uint32_t exp_umul_hi(uint32_t a, uint32_t b)
{
	return (uint32_t)(((uint64_t)a * b) >> 32);
}

static __always_inline int32_t exp_smmulr(int32_t a, int32_t b)
{
#if defined(EXP_ARM_DSP)
	return arm_smmulr(a, b);
#else
	return (int32_t)(((int64_t)a * b + (1LL << 31)) >> 32);
#endif
}

static __always_inline int32_t exp_sat_shl1(int32_t v)
{
#if defined(EXP_ARM_DSP)
	return arm_qadd(v, v);
#else
	int32_t s = (int32_t)((uint32_t)v << 1);

	if ((s >> 1) != v)
		return (int32_t)(0x7fffffffU ^ (uint32_t)(v >> 31));
	return s;
#endif
}

static __always_inline int32_t sofm_exp_approx_core(int32_t x)
{
	uint32_t taylor_first_2;
	uint32_t exp_a_b_32bit;
	uint32_t taylor_extra;
	uint32_t rnd_one;
	uint32_t b_f32;
	uint32_t b_pow;
	uint32_t exp_a;
	uint32_t exp_b;
	uint32_t b;
	int32_t x_times_one_over_log2;
	int32_t e_times_log2;
	int32_t x_32bit;
	int32_t y_32bit;
	int32_t e;
	int shift_value;
	int a;

	/* First range reduction: Q4.28 * Q2.30 -> Q6.26 (shift 32) */
	x_times_one_over_log2 = exp_smmulr(x, SOFM_EXP_ONE_OVER_LOG2_Q30);
	e = ((x_times_one_over_log2 >> 25) + 1) >> 1;
	e_times_log2 = (int32_t)((uint32_t)e * (uint32_t)SOFM_EXP_LOG2_Q31);

	/* Second range reduction: y = a + b */
	x_32bit = (int32_t)((uint32_t)x << 3);
	y_32bit = (int32_t)((uint32_t)x_32bit - (uint32_t)e_times_log2);
	a = (y_32bit >> 28) & 7;
	b = (uint32_t)y_32bit & 0x0fffffffU;
	exp_a = sofm_exp_3bit_lookup[a];
	b_f32 = (b << 1) | 0x4U;

	/* Taylor approximation: 1 + b + b^2/2! + b^3/3! + ... + b^6/6! */
	b_pow = exp_umul_hi(b_f32, b_f32);
	taylor_first_2 = b_f32 + (b_pow >> 1);
	taylor_extra = 0;
	if (e >= -10) {
		b_pow = exp_umul_hi(b_f32, b_pow);
		taylor_extra += exp_umul_hi(b_pow, SOFM_EXP_TAYLOR_C3);
		if (e >= -5) {
			b_pow = exp_umul_hi(b_f32, b_pow);
			taylor_extra += exp_umul_hi(b_pow, SOFM_EXP_TAYLOR_C4);
			if (e >= 0) {
				b_pow = exp_umul_hi(b_f32, b_pow);
				taylor_extra += exp_umul_hi(b_pow, SOFM_EXP_TAYLOR_C5);
				if (e >= 6) {
					b_pow = exp_umul_hi(b_f32, b_pow);
					taylor_extra += exp_umul_hi(b_pow, SOFM_EXP_TAYLOR_C6);
				}
			}
		}
	}

	/* Round to 31 fractional bits and add leading 1 */
	taylor_first_2 = taylor_first_2 + taylor_extra + 1U;
	exp_b = (1U << 31) + (taylor_first_2 >> 1);

	/* First reconstruction: U1.31 * U1.31 -> U2.31 */
	exp_a_b_32bit = (uint32_t)(((uint64_t)exp_a * exp_b) >> 31);

	/* Second reconstruction with rounding to nearest */
	shift_value = 12 - e;
	rnd_one = (shift_value > 0) ? (1U << (shift_value - 1)) : 0U;
	exp_a_b_32bit += rnd_one;
	return (int32_t)(exp_a_b_32bit >> shift_value);
}

static __always_inline int32_t sofm_exp_fixed_core(int32_t x)
{
	int32_t x0, y0;

	if (x > SOFM_EXP_FIXED_INPUT_MAX)
		return INT32_MAX;

	if (x < SOFM_EXP_FIXED_INPUT_MINUS8 || x > SOFM_EXP_FIXED_INPUT_PLUS8) {
		y0 = sofm_exp_approx_core(x);
		return (int32_t)(((int64_t)y0 * y0 + (1LL << 17)) >> 18);
	}

	x0 = exp_sat_shl1(x);
	y0 = sofm_exp_approx_core(x0);
	return exp_sat_shl1(y0);
}

int32_t sofm_exp_approx(int32_t x)
{
	return sofm_exp_approx_core(x);
}
EXPORT_SYMBOL(sofm_exp_approx);

int32_t sofm_exp_fixed(int32_t x)
{
	return sofm_exp_fixed_core(x);
}
EXPORT_SYMBOL(sofm_exp_fixed);

int32_t sofm_db2lin_fixed(int32_t db)
{
	int32_t arg;

	if (db > SOFM_DB2LIN_INPUT_MAX)
		return INT32_MAX;

	/* Q8.24 x Q5.27 -> Q5.27 (shift 24) */
	arg = (int32_t)(((int64_t)db * SOFM_EXP_LOG10_DIV20_Q27 + (1LL << 23)) >> 24);
	return sofm_exp_fixed_core(arg);
}
EXPORT_SYMBOL(sofm_db2lin_fixed);

#endif /* SOFM_EXPONENTIAL_ARM */
