// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/icomplex32.h>
#include <sof/common.h>
#include <sof/math/fft.h>
#include <stdint.h>
#include <string.h>
#include "fft_common.h"

#ifdef FFT_RISCV

/* Constants for size 3 DFT */
#define DFT3_COEFR (-1073741824) /* int32(-0.5 * 2^31) = -(1 << 30) */
#define DFT3_COEFI 1859775393    /* int32(sqrt(3) / 2 * 2^31) */
#define DFT3_SCALE 715827883     /* int32(1/3 * 2^31) */

static __always_inline int32_t fft_multi_adds32(int32_t a, int32_t b)
{
	int32_t sum = (int32_t)((uint32_t)a + (uint32_t)b);

	if (((sum ^ a) & (sum ^ b)) < 0)
		return (int32_t)(0x7fffffffU ^ (uint32_t)(a >> 31));
	return sum;
}

static __always_inline int32_t fft_multi_scale_third(int32_t x)
{
	return (int32_t)(((int64_t)x * DFT3_SCALE + (1LL << 30)) >> 31);
}

static __always_inline int32_t fft_multi_shl_sat(int32_t x, int shift)
{
	int32_t shifted = (int32_t)((uint32_t)x << shift);

	if ((shifted >> shift) != x)
		return (int32_t)(0x7fffffffU ^ (uint32_t)(x >> 31));
	return shifted;
}

static __always_inline int32_t fft_multi_mul3_sat(int32_t x)
{
	int32_t x2 = fft_multi_adds32(x, x);

	return fft_multi_adds32(x2, x);
}

/*
 * 3-point DFT exploiting DFT3_COEFR = -(1 << 30) and conjugate symmetry
 * between c0 = (-0.5, -sqrt(3)/2) and c1 = (-0.5, +sqrt(3)/2). This cuts
 * 64-bit multiplies from 16 down to 4 while remaining bit-exact with the
 * generic implementation.
 */
static __always_inline void dft3_32_core(struct icomplex32 in0, struct icomplex32 in1,
					 struct icomplex32 in2, struct icomplex32 *out0,
					 struct icomplex32 *out1, struct icomplex32 *out2)
{
	int32_t x0r = fft_multi_scale_third(in0.real);
	int32_t x0i = fft_multi_scale_third(in0.imag);
	int32_t x1r = fft_multi_scale_third(in1.real);
	int32_t x1i = fft_multi_scale_third(in1.imag);
	int32_t x2r = fft_multi_scale_third(in2.real);
	int32_t x2i = fft_multi_scale_third(in2.imag);
	int64_t a1r = -((int64_t)x1r << 30);
	int64_t a1i = -((int64_t)x1i << 30);
	int64_t a2r = -((int64_t)x2r << 30);
	int64_t a2i = -((int64_t)x2i << 30);
	int64_t b1r = (int64_t)DFT3_COEFI * x1r;
	int64_t b1i = (int64_t)DFT3_COEFI * x1i;
	int64_t b2r = (int64_t)DFT3_COEFI * x2r;
	int64_t b2i = (int64_t)DFT3_COEFI * x2i;
	int32_t p1r, p1i, p2r, p2i;
	int32_t q1r, q1i, q2r, q2i;

	/* y[0] = x[0] + x[1] + x[2] */
	out0->real = fft_multi_adds32(x2r, fft_multi_adds32(x0r, x1r));
	out0->imag = fft_multi_adds32(x2i, fft_multi_adds32(x0i, x1i));

	/* y[1] = x[0] + c0 * x[1] + c1 * x[2] */
	p1r = (int32_t)((a1r + b1i) >> 31);
	p1i = (int32_t)((a1i - b1r) >> 31);
	p2r = (int32_t)((a2r - b2i) >> 31);
	p2i = (int32_t)((a2i + b2r) >> 31);
	out1->real = fft_multi_adds32(x0r, fft_multi_adds32(p1r, p2r));
	out1->imag = fft_multi_adds32(x0i, fft_multi_adds32(p1i, p2i));

	/* y[2] = x[0] + c1 * x[1] + c0 * x[2] */
	q1r = (int32_t)((a1r - b1i) >> 31);
	q1i = (int32_t)((a1i + b1r) >> 31);
	q2r = (int32_t)((a2r + b2i) >> 31);
	q2i = (int32_t)((a2i - b2r) >> 31);
	out2->real = fft_multi_adds32(x0r, fft_multi_adds32(q1r, q2r));
	out2->imag = fft_multi_adds32(x0i, fft_multi_adds32(q1i, q2i));
}

void dft3_32(struct icomplex32 *x_in, struct icomplex32 *y)
{
	dft3_32_core(x_in[0], x_in[1], x_in[2], &y[0], &y[1], &y[2]);
}

void fft_multi_execute_32(struct fft_multi_plan *plan, bool ifft)
{
	int fft_size = plan->fft_size;
	int total_size = plan->total_size;
	int num_ffts = plan->num_ffts;
	struct icomplex32 *inb = plan->inb32;
	struct icomplex32 *outb = plan->outb32;
	int i, j, k, m;

	/* Handle 2^N FFT */
	if (num_ffts == 1) {
		memset(outb, 0, fft_size * sizeof(struct icomplex32));
		fft_execute_32(plan->fft_plan[0], ifft);
		return;
	}

	/* Convert to complex conjugate for IFFT */
	if (ifft) {
		for (i = 0; i < total_size; i++) {
			int32_t im = inb[i].imag;

			inb[i].imag = (im == INT32_MIN) ? INT32_MAX : -im;
		}
	}

	/* Deinterleave input buffer into per-FFT scratch buffers */
	if (num_ffts == 3) {
		struct icomplex32 *t0 = plan->tmp_i32[0];
		struct icomplex32 *t1 = plan->tmp_i32[1];
		struct icomplex32 *t2 = plan->tmp_i32[2];
		const struct icomplex32 *src = inb;

		for (i = 0; i < fft_size; i++) {
			t0[i] = src[0];
			t1[i] = src[1];
			t2[i] = src[2];
			src += 3;
		}
	} else {
		k = 0;
		for (i = 0; i < fft_size; i++)
			for (j = 0; j < num_ffts; j++)
				plan->tmp_i32[j][i] = inb[k++];
	}

	/* Execute individual radix-2 FFTs */
	for (j = 0; j < num_ffts; j++)
		fft_execute_32(plan->fft_plan[j], 0);

	/* Multiply with twiddle factors */
	m = FFT_MULTI_TWIDDLE_SIZE / 2 / fft_size;
	for (j = 1; j < num_ffts; j++) {
		struct icomplex32 *dst = plan->tmp_o32[j];
		int stride = j * m;

		k = 0;
		for (i = 0; i < fft_size; i++) {
			int32_t cr = dst[i].real;
			int32_t ci = dst[i].imag;
			int32_t tr = multi_twiddle_real_32[k];
			int32_t ti = multi_twiddle_imag_32[k];

			dst[i].real = (int32_t)(((int64_t)tr * cr - (int64_t)ti * ci) >> 31);
			dst[i].imag = (int32_t)(((int64_t)tr * ci + (int64_t)ti * cr) >> 31);
			k += stride;
		}
	}

	/* DFT of size 3 */
	{
		const struct icomplex32 *s0 = plan->tmp_o32[0];
		const struct icomplex32 *s1 = plan->tmp_o32[1];
		const struct icomplex32 *s2 = plan->tmp_o32[2];
		struct icomplex32 *d0 = outb;
		struct icomplex32 *d1 = outb + fft_size;
		struct icomplex32 *d2 = outb + 2 * fft_size;

		for (i = 0; i < fft_size; i++)
			dft3_32_core(s0[i], s1[i], s2[i], &d0[i], &d1[i], &d2[i]);
	}

	/* Shift back and scale by 3 for IFFT */
	if (ifft) {
		int len = plan->fft_plan[0]->len;

		for (i = 0; i < total_size; i++) {
			int32_t re = outb[i].real;
			int32_t im = (int32_t)(0U - (uint32_t)outb[i].imag);

			if (len > 0) {
				re = fft_multi_shl_sat(re, len);
				im = fft_multi_shl_sat(im, len);
			}
			outb[i].real = fft_multi_mul3_sat(re);
			outb[i].imag = fft_multi_mul3_sat(im);
		}
	}
}

#endif /* FFT_RISCV */
