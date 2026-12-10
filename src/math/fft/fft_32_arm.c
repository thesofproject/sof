// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <sof/math/icomplex32.h>
#include <sof/common.h>
#include <stdint.h>

#ifdef FFT_ARM
#include <sof/audio/coefficients/fft/twiddle_32.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define FFT32_ARM_NEON 1
#endif

static __always_inline int32_t fft32_sat_s32(int64_t v)
{
	int32_t lo = (int32_t)v;
	int32_t hi = (int32_t)(v >> 32);

	if (hi != (lo >> 31))
		return (int32_t)(0x7fffffffU ^ (uint32_t)(hi >> 31));
	return lo;
}

static __always_inline void fft_bfly32_scalar(struct icomplex32 *top, struct icomplex32 *bot,
					      int32_t tr, int32_t ti)
{
	int32_t br = bot->real;
	int32_t bi = bot->imag;
	int32_t mr = (int32_t)(((int64_t)tr * br - (int64_t)ti * bi) >> 31);
	int32_t mi = (int32_t)(((int64_t)tr * bi + (int64_t)ti * br) >> 31);
	int32_t top_r = top->real;
	int32_t top_i = top->imag;

	top->real = top_r + mr;
	top->imag = top_i + mi;
	bot->real = top_r - mr;
	bot->imag = top_i - mi;
}

static __always_inline void fft_bfly32_real_tw(struct icomplex32 *top, struct icomplex32 *bot,
					       int32_t tr)
{
	int32_t mr = (int32_t)(((int64_t)tr * bot->real) >> 31);
	int32_t mi = (int32_t)(((int64_t)tr * bot->imag) >> 31);
	int32_t top_r = top->real;
	int32_t top_i = top->imag;

	top->real = top_r + mr;
	top->imag = top_i + mi;
	bot->real = top_r - mr;
	bot->imag = top_i - mi;
}

static __always_inline void fft_bfly32_imag_tw(struct icomplex32 *top, struct icomplex32 *bot,
					       int32_t ti)
{
	int32_t mr = (int32_t)((-((int64_t)ti * bot->imag)) >> 31);
	int32_t mi = (int32_t)(((int64_t)ti * bot->real) >> 31);
	int32_t top_r = top->real;
	int32_t top_i = top->imag;

	top->real = top_r + mr;
	top->imag = top_i + mi;
	bot->real = top_r - mr;
	bot->imag = top_i - mi;
}

void fft_execute_32(struct fft_plan *plan, bool ifft)
{
	struct icomplex32 *inb;
	struct icomplex32 *outb;
	const uint16_t *rev;
	int size;
	int len;
	int depth;
	int i, j, k, m, n, step;

	if (!plan || !plan->bit_reverse_idx)
		return;

	inb = plan->inb32;
	outb = plan->outb32;
	if (!inb || !outb)
		return;

	size = plan->size;
	len = plan->len;
	rev = plan->bit_reverse_idx;

	/* Convert to complex conjugate for IFFT */
	if (ifft) {
		i = 0;
#if defined(FFT32_ARM_NEON)
		for (; i + 4 <= size; i += 4) {
			int32x4x2_t v = vld2q_s32(&inb[i].real);

			v.val[1] = vqnegq_s32(v.val[1]);
			vst2q_s32(&inb[i].real, v);
		}
#endif
		for (; i < size; i++)
			inb[i].imag = SATP_INT32((int64_t)-1 * inb[i].imag);
	}

	/* Step 1: bit-reverse reorder and downshift by len */
	for (i = 0; i < size; i++) {
		struct icomplex32 *dst = &outb[rev[i]];

		dst->real = inb[i].real >> len;
		dst->imag = inb[i].imag >> len;
	}

	/* Step 2: radix-2 DIT butterfly stages */
	for (depth = 1; depth <= len; depth++) {
		m = 1 << depth;
		n = m >> 1;
		step = FFT_SIZE_MAX >> depth;

#if defined(FFT32_ARM_NEON)
		if (n >= 4) {
			for (k = 0; k < size; k += m) {
				int index = 0;

				for (j = 0; j + 4 <= n; j += 4) {
					int32x4_t tr, ti;
					int32x4x2_t t, b, o_top, o_bot;
					int64x2_t pr_lo, pr_hi, pi_lo, pi_hi;
					int32x4_t mr, mi;

					if (step == 1) {
						tr = vld1q_s32(&twiddle_real_32[index]);
						ti = vld1q_s32(&twiddle_imag_32[index]);
					} else {
						int32_t tra[4] = {
							twiddle_real_32[index],
							twiddle_real_32[index + step],
							twiddle_real_32[index + 2 * step],
							twiddle_real_32[index + 3 * step],
						};
						int32_t tia[4] = {
							twiddle_imag_32[index],
							twiddle_imag_32[index + step],
							twiddle_imag_32[index + 2 * step],
							twiddle_imag_32[index + 3 * step],
						};

						tr = vld1q_s32(tra);
						ti = vld1q_s32(tia);
					}
					index += 4 * step;

					t = vld2q_s32(&outb[k + j].real);
					b = vld2q_s32(&outb[k + j + n].real);

					pr_lo = vmlsl_s32(vmull_s32(vget_low_s32(tr),
								    vget_low_s32(b.val[0])),
							  vget_low_s32(ti),
							  vget_low_s32(b.val[1]));
					pr_hi = vmlsl_high_s32(vmull_high_s32(tr, b.val[0]),
							       ti, b.val[1]);
					pi_lo = vmlal_s32(vmull_s32(vget_low_s32(tr),
								    vget_low_s32(b.val[1])),
							  vget_low_s32(ti),
							  vget_low_s32(b.val[0]));
					pi_hi = vmlal_high_s32(vmull_high_s32(tr, b.val[1]),
							       ti, b.val[0]);

					mr = vcombine_s32(vshrn_n_s64(pr_lo, 31),
							  vshrn_n_s64(pr_hi, 31));
					mi = vcombine_s32(vshrn_n_s64(pi_lo, 31),
							  vshrn_n_s64(pi_hi, 31));

					o_top.val[0] = vaddq_s32(t.val[0], mr);
					o_top.val[1] = vaddq_s32(t.val[1], mi);
					o_bot.val[0] = vsubq_s32(t.val[0], mr);
					o_bot.val[1] = vsubq_s32(t.val[1], mi);
					vst2q_s32(&outb[k + j].real, o_top);
					vst2q_s32(&outb[k + j + n].real, o_bot);
				}
			}
			continue;
		}
#endif
		if (depth == 1) {
			int32_t tr0 = twiddle_real_32[0];
			int32_t ti0 = twiddle_imag_32[0];

			if (ti0 == 0) {
				for (k = 0; k + 4 <= size; k += 4) {
					fft_bfly32_real_tw(&outb[k], &outb[k + 1], tr0);
					fft_bfly32_real_tw(&outb[k + 2], &outb[k + 3], tr0);
				}
				for (; k < size; k += 2)
					fft_bfly32_real_tw(&outb[k], &outb[k + 1], tr0);
			} else {
				for (k = 0; k < size; k += 2)
					fft_bfly32_scalar(&outb[k], &outb[k + 1], tr0, ti0);
			}
		} else if (depth < len) {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				int32_t tr = twiddle_real_32[index];
				int32_t ti = twiddle_imag_32[index];

				if (ti == 0) {
					for (k = j; k < size; k += m)
						fft_bfly32_real_tw(&outb[k], &outb[k + n], tr);
				} else if (tr == 0) {
					for (k = j; k < size; k += m)
						fft_bfly32_imag_tw(&outb[k], &outb[k + n], ti);
				} else {
					for (k = j; k < size; k += m)
						fft_bfly32_scalar(&outb[k], &outb[k + n], tr, ti);
				}
			}
		} else {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				fft_bfly32_scalar(&outb[j], &outb[j + n],
						  twiddle_real_32[index],
						  twiddle_imag_32[index]);
			}
		}
	}

	/* Shift back for IFFT */
	if (ifft) {
		i = 0;
#if defined(FFT32_ARM_NEON)
		int32x4_t vsh = vdupq_n_s32(len);

		for (; i + 4 <= size; i += 4) {
			int32x4x2_t v = vld2q_s32(&outb[i].real);

			v.val[1] = vqnegq_s32(v.val[1]);
			if (len > 0) {
				v.val[0] = vqshlq_s32(v.val[0], vsh);
				v.val[1] = vqshlq_s32(v.val[1], vsh);
			}
			vst2q_s32(&outb[i].real, v);
		}
#endif
		for (; i < size; i++) {
			int32_t im = SATP_INT32((int64_t)-1 * outb[i].imag);

			if (len > 0) {
				outb[i].real = fft32_sat_s32((int64_t)outb[i].real << len);
				outb[i].imag = fft32_sat_s32((int64_t)im << len);
			} else {
				outb[i].imag = im;
			}
		}
	}
}
#endif /* FFT_ARM */
