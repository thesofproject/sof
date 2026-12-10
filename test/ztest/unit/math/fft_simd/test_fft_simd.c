// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <sof/audio/coefficients/fft/twiddle_3072_32.h>
#include <sof/math/fft.h>
#include <sof/math/icomplex16.h>
#include <sof/math/icomplex32.h>
#include <sof/math/exp_fcn.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "ref_kernels.h"

#define MAX_FFT_SIZE		256
#define MAX_MULTI_SUB_SIZE	64
#define MAX_MULTI_TOTAL_SIZE	(3 * MAX_MULTI_SUB_SIZE)

static uint16_t bit_rev_buf[MAX_FFT_SIZE];
static struct icomplex16 in16_ref[MAX_FFT_SIZE];
static struct icomplex16 in16_opt[MAX_FFT_SIZE];
static struct icomplex16 out16_ref[MAX_FFT_SIZE];
static struct icomplex16 out16_opt[MAX_FFT_SIZE];

static struct icomplex32 in32_ref[MAX_FFT_SIZE];
static struct icomplex32 in32_opt[MAX_FFT_SIZE];
static struct icomplex32 out32_ref[MAX_FFT_SIZE];
static struct icomplex32 out32_opt[MAX_FFT_SIZE];

static struct icomplex32 tmp_i32_ref[3][MAX_MULTI_SUB_SIZE];
static struct icomplex32 tmp_o32_ref[3][MAX_MULTI_SUB_SIZE];
static struct icomplex32 tmp_i32_opt[3][MAX_MULTI_SUB_SIZE];
static struct icomplex32 tmp_o32_opt[3][MAX_MULTI_SUB_SIZE];

static uint32_t prng_state = 0x12345678U;

static uint32_t next_u32(void)
{
	uint32_t x = prng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	prng_state = x;
	return x;
}

static uint32_t log2_u32(uint32_t n)
{
	uint32_t l = 0;

	while (n > 1) {
		n >>= 1;
		l++;
	}
	return l;
}

static void init_bit_rev(uint16_t *table, uint32_t size, uint32_t len)
{
	uint32_t i, j;

	for (i = 0; i < size; i++) {
		uint32_t v = i;
		uint32_t r = 0;

		for (j = 0; j < len; j++) {
			r = (r << 1) | (v & 1U);
			v >>= 1;
		}
		table[i] = (uint16_t)r;
	}
}

ZTEST(math_fft_simd, test_simd_backend_selected)
{
#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
#ifndef FFT_ARM
	zassert_unreachable("Expected FFT_ARM on ARM/ARM64");
#endif
#ifndef SOFM_EXPONENTIAL_ARM
	zassert_unreachable("Expected SOFM_EXPONENTIAL_ARM on ARM/ARM64");
#endif
#elif defined(CONFIG_RISCV)
#ifndef FFT_RISCV
	zassert_unreachable("Expected FFT_RISCV on RISC-V");
#endif
#ifndef SOFM_EXPONENTIAL_RISCV
	zassert_unreachable("Expected SOFM_EXPONENTIAL_RISCV on RISC-V");
#endif
#endif
	zassert_true(true, "Backend selection verified");
}

static void verify_fft16_case(uint32_t size, bool ifft, bool extreme)
{
	struct fft_plan plan_ref = { 0 };
	struct fft_plan plan_opt = { 0 };
	uint32_t len = log2_u32(size);
	uint32_t i;

	init_bit_rev(bit_rev_buf, size, len);

	for (i = 0; i < size; i++) {
		if (extreme) {
			static const int16_t corners[6] = {
				INT16_MIN, INT16_MAX, 0, -1, 1, -16384
			};

			in16_ref[i].real = corners[i % 6];
			in16_ref[i].imag = corners[(i + 3) % 6];
		} else {
			in16_ref[i].real = (int16_t)next_u32();
			in16_ref[i].imag = (int16_t)next_u32();
		}
	}
	memcpy(in16_opt, in16_ref, size * sizeof(struct icomplex16));
	memset(out16_ref, 0x5a, size * sizeof(struct icomplex16));
	memset(out16_opt, 0x5a, size * sizeof(struct icomplex16));

	plan_ref.size = size;
	plan_ref.len = len;
	plan_ref.bit_reverse_idx = bit_rev_buf;
	plan_ref.inb16 = in16_ref;
	plan_ref.outb16 = out16_ref;

	plan_opt = plan_ref;
	plan_opt.inb16 = in16_opt;
	plan_opt.outb16 = out16_opt;

	ref_fft_execute_16(&plan_ref, ifft);
	fft_execute_16(&plan_opt, ifft);

	for (i = 0; i < size; i++) {
		zassert_equal(out16_opt[i].real, out16_ref[i].real,
			      "fft16 real mismatch size=%u ifft=%d ext=%d idx=%u: opt=%d ref=%d",
			      size, ifft, extreme, i, out16_opt[i].real, out16_ref[i].real);
		zassert_equal(out16_opt[i].imag, out16_ref[i].imag,
			      "fft16 imag mismatch size=%u ifft=%d ext=%d idx=%u: opt=%d ref=%d",
			      size, ifft, extreme, i, out16_opt[i].imag, out16_ref[i].imag);
	}
}

ZTEST(math_fft_simd, test_fft16_bit_exact)
{
	static const uint32_t sizes[] = { 16, 64, 256 };
	size_t s;

	/* Null-pointer guard check */
	fft_execute_16(NULL, false);

	prng_state = 0x11223344U;
	for (s = 0; s < ARRAY_SIZE(sizes); s++) {
		verify_fft16_case(sizes[s], false, false);
		verify_fft16_case(sizes[s], true, false);
		verify_fft16_case(sizes[s], false, true);
		verify_fft16_case(sizes[s], true, true);
	}
}

static void verify_fft32_case(uint32_t size, bool ifft, bool extreme)
{
	struct fft_plan plan_ref = { 0 };
	struct fft_plan plan_opt = { 0 };
	uint32_t len = log2_u32(size);
	uint32_t i;

	init_bit_rev(bit_rev_buf, size, len);

	for (i = 0; i < size; i++) {
		if (extreme) {
			static const int32_t corners[6] = {
				INT32_MIN, INT32_MAX, 0, -1, 1, -1073741824
			};

			in32_ref[i].real = corners[i % 6];
			in32_ref[i].imag = corners[(i + 3) % 6];
		} else {
			in32_ref[i].real = (int32_t)next_u32();
			in32_ref[i].imag = (int32_t)next_u32();
		}
	}
	memcpy(in32_opt, in32_ref, size * sizeof(struct icomplex32));
	memset(out32_ref, 0x5a, size * sizeof(struct icomplex32));
	memset(out32_opt, 0x5a, size * sizeof(struct icomplex32));

	plan_ref.size = size;
	plan_ref.len = len;
	plan_ref.bit_reverse_idx = bit_rev_buf;
	plan_ref.inb32 = in32_ref;
	plan_ref.outb32 = out32_ref;

	plan_opt = plan_ref;
	plan_opt.inb32 = in32_opt;
	plan_opt.outb32 = out32_opt;

	ref_fft_execute_32(&plan_ref, ifft);
	fft_execute_32(&plan_opt, ifft);

	for (i = 0; i < size; i++) {
		zassert_equal(out32_opt[i].real, out32_ref[i].real,
			      "fft32 real mismatch size=%u ifft=%d ext=%d idx=%u: opt=%d ref=%d",
			      size, ifft, extreme, i, out32_opt[i].real, out32_ref[i].real);
		zassert_equal(out32_opt[i].imag, out32_ref[i].imag,
			      "fft32 imag mismatch size=%u ifft=%d ext=%d idx=%u: opt=%d ref=%d",
			      size, ifft, extreme, i, out32_opt[i].imag, out32_ref[i].imag);
	}
}

ZTEST(math_fft_simd, test_fft32_bit_exact)
{
	static const uint32_t sizes[] = { 16, 64, 256 };
	size_t s;

	fft_execute_32(NULL, false);

	prng_state = 0x55667788U;
	for (s = 0; s < ARRAY_SIZE(sizes); s++) {
		verify_fft32_case(sizes[s], false, false);
		verify_fft32_case(sizes[s], true, false);
		verify_fft32_case(sizes[s], false, true);
		verify_fft32_case(sizes[s], true, true);
	}
}

ZTEST(math_fft_simd, test_dft3_bit_exact)
{
	static const int32_t corners[] = {
		INT32_MIN, INT32_MAX, 0, -1, 1, 1073741824, -1073741824
	};
	struct icomplex32 x[3], y_ref[3], y_opt[3];
	int t, i;

	prng_state = 0x99aabbccU;
	for (t = 0; t < 64; t++) {
		for (i = 0; i < 3; i++) {
			x[i].real = (int32_t)next_u32();
			x[i].imag = (int32_t)next_u32();
		}
		ref_dft3_32(x, y_ref);
		dft3_32(x, y_opt);
		for (i = 0; i < 3; i++) {
			zassert_equal(y_opt[i].real, y_ref[i].real,
				      "dft3 prng real mismatch t=%d i=%d", t, i);
			zassert_equal(y_opt[i].imag, y_ref[i].imag,
				      "dft3 prng imag mismatch t=%d i=%d", t, i);
		}
	}

	/* Saturation and sign-corner matrix */
	for (t = 0; t < (int)ARRAY_SIZE(corners); t++) {
		for (i = 0; i < 3; i++) {
			x[i].real = corners[(t + i) % ARRAY_SIZE(corners)];
			x[i].imag = corners[(t + 2 * i) % ARRAY_SIZE(corners)];
		}
		ref_dft3_32(x, y_ref);
		dft3_32(x, y_opt);
		for (i = 0; i < 3; i++) {
			zassert_equal(y_opt[i].real, y_ref[i].real,
				      "dft3 corner real mismatch t=%d i=%d", t, i);
			zassert_equal(y_opt[i].imag, y_ref[i].imag,
				      "dft3 corner imag mismatch t=%d i=%d", t, i);
		}
	}
}

static void verify_fft_multi_case(uint32_t fft_size, int num_ffts, bool ifft, bool extreme)
{
	struct fft_plan sub_ref[3] = { { 0 } };
	struct fft_plan sub_opt[3] = { { 0 } };
	struct fft_multi_plan mref = { 0 };
	struct fft_multi_plan mopt = { 0 };
	uint32_t total = fft_size * (uint32_t)num_ffts;
	uint32_t len = log2_u32(fft_size);
	uint32_t i;
	int j;

	init_bit_rev(bit_rev_buf, fft_size, len);

	for (i = 0; i < total; i++) {
		if (extreme) {
			static const int32_t corners[6] = {
				INT32_MIN, INT32_MAX, 0, -1, 1, -536870912
			};

			in32_ref[i].real = corners[i % 6];
			in32_ref[i].imag = corners[(i + 2) % 6];
		} else {
			in32_ref[i].real = (int32_t)next_u32();
			in32_ref[i].imag = (int32_t)next_u32();
		}
	}
	memcpy(in32_opt, in32_ref, total * sizeof(struct icomplex32));
	memset(out32_ref, 0, total * sizeof(struct icomplex32));
	memset(out32_opt, 0, total * sizeof(struct icomplex32));

	mref.total_size = total;
	mref.fft_size = fft_size;
	mref.num_ffts = num_ffts;
	mref.bit_reverse_idx = bit_rev_buf;
	mref.inb32 = in32_ref;
	mref.outb32 = out32_ref;

	mopt.total_size = total;
	mopt.fft_size = fft_size;
	mopt.num_ffts = num_ffts;
	mopt.bit_reverse_idx = bit_rev_buf;
	mopt.inb32 = in32_opt;
	mopt.outb32 = out32_opt;

	for (j = 0; j < num_ffts; j++) {
		sub_ref[j].size = fft_size;
		sub_ref[j].len = len;
		sub_ref[j].bit_reverse_idx = bit_rev_buf;
		sub_ref[j].inb32 = (num_ffts == 1) ? in32_ref : tmp_i32_ref[j];
		sub_ref[j].outb32 = (num_ffts == 1) ? out32_ref : tmp_o32_ref[j];
		mref.tmp_i32[j] = sub_ref[j].inb32;
		mref.tmp_o32[j] = sub_ref[j].outb32;
		mref.fft_plan[j] = &sub_ref[j];

		sub_opt[j].size = fft_size;
		sub_opt[j].len = len;
		sub_opt[j].bit_reverse_idx = bit_rev_buf;
		sub_opt[j].inb32 = (num_ffts == 1) ? in32_opt : tmp_i32_opt[j];
		sub_opt[j].outb32 = (num_ffts == 1) ? out32_opt : tmp_o32_opt[j];
		mopt.tmp_i32[j] = sub_opt[j].inb32;
		mopt.tmp_o32[j] = sub_opt[j].outb32;
		mopt.fft_plan[j] = &sub_opt[j];
	}

	ref_fft_multi_execute_32(&mref, ifft);
	fft_multi_execute_32(&mopt, ifft);

	for (i = 0; i < total; i++) {
		zassert_equal(out32_opt[i].real, out32_ref[i].real,
			      "fft_multi real mismatch total=%u ifft=%d ext=%d idx=%u",
			      total, ifft, extreme, i);
		zassert_equal(out32_opt[i].imag, out32_ref[i].imag,
			      "fft_multi imag mismatch total=%u ifft=%d ext=%d idx=%u",
			      total, ifft, extreme, i);
	}
}

ZTEST(math_fft_simd, test_fft_multi_bit_exact)
{
	prng_state = 0xddeeff11U;
	verify_fft_multi_case(16, 1, false, false);
	verify_fft_multi_case(16, 1, true, false);
	verify_fft_multi_case(16, 3, false, false);
	verify_fft_multi_case(16, 3, true, false);
	verify_fft_multi_case(16, 3, false, true);
	verify_fft_multi_case(16, 3, true, true);
	verify_fft_multi_case(64, 3, false, false);
	verify_fft_multi_case(64, 3, true, false);
}

ZTEST(math_fft_simd, test_exp_fcn_bit_exact)
{
	static const int32_t exp_corners[] = {
		INT32_MIN, -1073741825, -1073741824, -1073741823, -1, 0, 1,
		SOFM_EXP_FIXED_INPUT_MAX - 1, SOFM_EXP_FIXED_INPUT_MAX,
		SOFM_EXP_FIXED_INPUT_MAX + 1, 1073741823, 1073741824, INT32_MAX
	};
	static const int32_t db_corners[] = {
		INT32_MIN, -1677721600, -1006632960, -1, 0, 1,
		SOFM_DB2LIN_INPUT_MAX - 1, SOFM_DB2LIN_INPUT_MAX,
		SOFM_DB2LIN_INPUT_MAX + 1, INT32_MAX
	};
	int i;

	/* Sweep sofm_exp_approx over full Q4.28 range [-8, +8) */
	for (i = 0; i < 512; i++) {
		int32_t x = (int32_t)((uint32_t)INT32_MIN + (uint32_t)i * 8388608U);
		int32_t ref = ref_sofm_exp_approx(x);
		int32_t opt = sofm_exp_approx(x);

		zassert_equal(opt, ref, "exp_approx mismatch x=%d: opt=%d ref=%d", x, opt, ref);
	}
	zassert_equal(sofm_exp_approx(INT32_MAX), ref_sofm_exp_approx(INT32_MAX),
		      "exp_approx INT32_MAX mismatch");
	zassert_equal(sofm_exp_approx(0), ref_sofm_exp_approx(0), "exp_approx 0 mismatch");

	/* Sweep sofm_exp_fixed over full Q5.27 range [-16, +16) + corners */
	for (i = 0; i < 512; i++) {
		int32_t x = (int32_t)((uint32_t)INT32_MIN + (uint32_t)i * 8388608U);
		int32_t ref = ref_sofm_exp_fixed(x);
		int32_t opt = sofm_exp_fixed(x);

		zassert_equal(opt, ref, "exp_fixed mismatch x=%d: opt=%d ref=%d", x, opt, ref);
	}
	for (i = 0; i < (int)ARRAY_SIZE(exp_corners); i++) {
		int32_t x = exp_corners[i];

		zassert_equal(sofm_exp_fixed(x), ref_sofm_exp_fixed(x),
			      "exp_fixed corner mismatch x=%d", x);
	}

	/* Sweep sofm_db2lin_fixed over Q8.24 range [-128, +70] dB + corners */
	for (i = 0; i < 512; i++) {
		int32_t db = (int32_t)((uint32_t)INT32_MIN + (uint32_t)i * 6488064U);
		int32_t ref = ref_sofm_db2lin_fixed(db);
		int32_t opt = sofm_db2lin_fixed(db);

		zassert_equal(opt, ref, "db2lin mismatch db=%d: opt=%d ref=%d", db, opt, ref);
	}
	for (i = 0; i < (int)ARRAY_SIZE(db_corners); i++) {
		int32_t db = db_corners[i];

		zassert_equal(sofm_db2lin_fixed(db), ref_sofm_db2lin_fixed(db),
			      "db2lin corner mismatch db=%d", db);
	}
}

ZTEST_SUITE(math_fft_simd, NULL, NULL, NULL, NULL, NULL);
