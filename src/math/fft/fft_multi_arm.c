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

#ifdef FFT_ARM

/* Constants for size 3 DFT */
#define DFT3_COEFR (-1073741824) /* int32(-0.5 * 2^31) = -(1 << 30) */
#define DFT3_COEFI 1859775393    /* int32(sqrt(3) / 2 * 2^31) */
#define DFT3_SCALE 715827883     /* int32(1/3 * 2^31) */

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define FFT_MULTI_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define FFT_MULTI_ARM_DSP 1
#endif

static inline int32_t fft_multi_adds32(int32_t a, int32_t b)
{
#if defined(FFT_MULTI_ARM_DSP)
	return arm_qadd(a, b);
#else
	int64_t sum = (int64_t)a + b;

	if (sum > INT32_MAX)
		return INT32_MAX;
	if (sum < INT32_MIN)
		return INT32_MIN;
	return (int32_t)sum;
#endif
}

static inline int32_t fft_multi_scale_third(int32_t x)
{
	return (int32_t)(((int64_t)x * DFT3_SCALE + (1LL << 30)) >> 31);
}

static inline int32_t fft_multi_shl_sat(int32_t x, int shift)
{
	int32_t shifted = (int32_t)((uint32_t)x << shift);

	if ((shifted >> shift) != x)
		return (int32_t)(0x7fffffffU ^ (uint32_t)(x >> 31));
	return shifted;
}

static inline int32_t fft_multi_mul3_sat(int32_t x)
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
static inline void dft3_32_core(struct icomplex32 in0, struct icomplex32 in1,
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

#if defined(FFT_MULTI_ARM_NEON)
static inline int32x4_t fft_multi_neon_cmul_half(int64x2_t lo, int64x2_t hi)
{
	return vcombine_s32(vshrn_n_s64(lo, 31), vshrn_n_s64(hi, 31));
}

static inline void dft3_32_neon4(const struct icomplex32 *s0,
				 const struct icomplex32 *s1,
				 const struct icomplex32 *s2,
				 struct icomplex32 *d0,
				 struct icomplex32 *d1,
				 struct icomplex32 *d2)
{
	int32x4_t vscale = vdupq_n_s32(DFT3_SCALE);
	int32x4_t vcoefi = vdupq_n_s32(DFT3_COEFI);
	int32x2_t vcoefi_lo = vget_low_s32(vcoefi);
	int32x4x2_t in0 = vld2q_s32(&s0->real);
	int32x4x2_t in1 = vld2q_s32(&s1->real);
	int32x4x2_t in2 = vld2q_s32(&s2->real);
	int32x4_t x0r = vqrdmulhq_s32(in0.val[0], vscale);
	int32x4_t x0i = vqrdmulhq_s32(in0.val[1], vscale);
	int32x4_t x1r = vqrdmulhq_s32(in1.val[0], vscale);
	int32x4_t x1i = vqrdmulhq_s32(in1.val[1], vscale);
	int32x4_t x2r = vqrdmulhq_s32(in2.val[0], vscale);
	int32x4_t x2i = vqrdmulhq_s32(in2.val[1], vscale);
	int64x2_t a1r_lo = vnegq_s64(vshll_n_s32(vget_low_s32(x1r), 30));
	int64x2_t a1r_hi = vnegq_s64(vshll_high_n_s32(x1r, 30));
	int64x2_t a1i_lo = vnegq_s64(vshll_n_s32(vget_low_s32(x1i), 30));
	int64x2_t a1i_hi = vnegq_s64(vshll_high_n_s32(x1i, 30));
	int64x2_t a2r_lo = vnegq_s64(vshll_n_s32(vget_low_s32(x2r), 30));
	int64x2_t a2r_hi = vnegq_s64(vshll_high_n_s32(x2r, 30));
	int64x2_t a2i_lo = vnegq_s64(vshll_n_s32(vget_low_s32(x2i), 30));
	int64x2_t a2i_hi = vnegq_s64(vshll_high_n_s32(x2i, 30));
	int64x2_t b1r_lo = vmull_s32(vget_low_s32(x1r), vcoefi_lo);
	int64x2_t b1r_hi = vmull_high_s32(x1r, vcoefi);
	int64x2_t b1i_lo = vmull_s32(vget_low_s32(x1i), vcoefi_lo);
	int64x2_t b1i_hi = vmull_high_s32(x1i, vcoefi);
	int64x2_t b2r_lo = vmull_s32(vget_low_s32(x2r), vcoefi_lo);
	int64x2_t b2r_hi = vmull_high_s32(x2r, vcoefi);
	int64x2_t b2i_lo = vmull_s32(vget_low_s32(x2i), vcoefi_lo);
	int64x2_t b2i_hi = vmull_high_s32(x2i, vcoefi);
	int32x4x2_t out;
	int32x4_t p1r, p1i, p2r, p2i;

	/* y[0] = x[2] + (x[0] + x[1]) */
	out.val[0] = vqaddq_s32(x2r, vqaddq_s32(x0r, x1r));
	out.val[1] = vqaddq_s32(x2i, vqaddq_s32(x0i, x1i));
	vst2q_s32(&d0->real, out);

	/* y[1] = x[0] + (c0 * x[1] + c1 * x[2]) */
	p1r = fft_multi_neon_cmul_half(vaddq_s64(a1r_lo, b1i_lo), vaddq_s64(a1r_hi, b1i_hi));
	p1i = fft_multi_neon_cmul_half(vsubq_s64(a1i_lo, b1r_lo), vsubq_s64(a1i_hi, b1r_hi));
	p2r = fft_multi_neon_cmul_half(vsubq_s64(a2r_lo, b2i_lo), vsubq_s64(a2r_hi, b2i_hi));
	p2i = fft_multi_neon_cmul_half(vaddq_s64(a2i_lo, b2r_lo), vaddq_s64(a2i_hi, b2r_hi));
	out.val[0] = vqaddq_s32(x0r, vqaddq_s32(p1r, p2r));
	out.val[1] = vqaddq_s32(x0i, vqaddq_s32(p1i, p2i));
	vst2q_s32(&d1->real, out);

	/* y[2] = x[0] + (c1 * x[1] + c0 * x[2]) */
	p1r = fft_multi_neon_cmul_half(vsubq_s64(a1r_lo, b1i_lo), vsubq_s64(a1r_hi, b1i_hi));
	p1i = fft_multi_neon_cmul_half(vaddq_s64(a1i_lo, b1r_lo), vaddq_s64(a1i_hi, b1r_hi));
	p2r = fft_multi_neon_cmul_half(vaddq_s64(a2r_lo, b2i_lo), vaddq_s64(a2r_hi, b2i_hi));
	p2i = fft_multi_neon_cmul_half(vsubq_s64(a2i_lo, b2r_lo), vsubq_s64(a2i_hi, b2r_hi));
	out.val[0] = vqaddq_s32(x0r, vqaddq_s32(p1r, p2r));
	out.val[1] = vqaddq_s32(x0i, vqaddq_s32(p1i, p2i));
	vst2q_s32(&d2->real, out);
}
#endif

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
		i = 0;
#if defined(FFT_MULTI_ARM_NEON)
		for (; i + 4 <= total_size; i += 4) {
			int32x4x2_t v = vld2q_s32(&inb[i].real);

			v.val[1] = vqnegq_s32(v.val[1]);
			vst2q_s32(&inb[i].real, v);
		}
#endif
		for (; i < total_size; i++)
			inb[i].imag = SATP_INT32((int64_t)-1 * inb[i].imag);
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
		i = 0;
#if defined(FFT_MULTI_ARM_NEON)
		for (; i + 4 <= fft_size; i += 4) {
			int32x4_t vtr, vti;
			int32x4x2_t vc = vld2q_s32(&dst[i].real);
			int64x2_t pr_lo, pr_hi, pi_lo, pi_hi;

			if (stride == 1) {
				vtr = vld1q_s32(&multi_twiddle_real_32[k]);
				vti = vld1q_s32(&multi_twiddle_imag_32[k]);
			} else {
				vtr = vdupq_n_s32(multi_twiddle_real_32[k]);
				vtr = vsetq_lane_s32(multi_twiddle_real_32[k + stride], vtr, 1);
				vtr = vsetq_lane_s32(multi_twiddle_real_32[k + 2 * stride], vtr, 2);
				vtr = vsetq_lane_s32(multi_twiddle_real_32[k + 3 * stride], vtr, 3);

				vti = vdupq_n_s32(multi_twiddle_imag_32[k]);
				vti = vsetq_lane_s32(multi_twiddle_imag_32[k + stride], vti, 1);
				vti = vsetq_lane_s32(multi_twiddle_imag_32[k + 2 * stride], vti, 2);
				vti = vsetq_lane_s32(multi_twiddle_imag_32[k + 3 * stride], vti, 3);
			}

			pr_lo = vmull_s32(vget_low_s32(vtr), vget_low_s32(vc.val[0]));
			pr_hi = vmull_high_s32(vtr, vc.val[0]);
			pi_lo = vmull_s32(vget_low_s32(vtr), vget_low_s32(vc.val[1]));
			pi_hi = vmull_high_s32(vtr, vc.val[1]);

			pr_lo = vmlsl_s32(pr_lo, vget_low_s32(vti), vget_low_s32(vc.val[1]));
			pr_hi = vmlsl_high_s32(pr_hi, vti, vc.val[1]);
			pi_lo = vmlal_s32(pi_lo, vget_low_s32(vti), vget_low_s32(vc.val[0]));
			pi_hi = vmlal_high_s32(pi_hi, vti, vc.val[0]);

			vc.val[0] = fft_multi_neon_cmul_half(pr_lo, pr_hi);
			vc.val[1] = fft_multi_neon_cmul_half(pi_lo, pi_hi);
			vst2q_s32(&dst[i].real, vc);
			k += 4 * stride;
		}
#endif
		for (; i < fft_size; i++) {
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

		i = 0;
#if defined(FFT_MULTI_ARM_NEON)
		for (; i + 4 <= fft_size; i += 4)
			dft3_32_neon4(&s0[i], &s1[i], &s2[i], &d0[i], &d1[i], &d2[i]);
#endif
		for (; i < fft_size; i++)
			dft3_32_core(s0[i], s1[i], s2[i], &d0[i], &d1[i], &d2[i]);
	}

	/* Shift back and scale by 3 for IFFT */
	if (ifft) {
		int len = plan->fft_plan[0]->len;

		i = 0;
#if defined(FFT_MULTI_ARM_NEON)
		{
			int32x4_t vshift = vdupq_n_s32(len);

			for (; i + 4 <= total_size; i += 4) {
				int32x4x2_t v = vld2q_s32(&outb[i].real);
				int32x4_t re = vqshlq_s32(v.val[0], vshift);
				int32x4_t im = vqshlq_s32(vnegq_s32(v.val[1]), vshift);

				v.val[0] = vqaddq_s32(vqaddq_s32(re, re), re);
				v.val[1] = vqaddq_s32(vqaddq_s32(im, im), im);
				vst2q_s32(&outb[i].real, v);
			}
		}
#endif
		for (; i < total_size; i++) {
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

#endif /* FFT_ARM */
