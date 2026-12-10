// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <sof/math/icomplex32.h>
#include <sof/common.h>
#include <stdint.h>

#ifdef FFT_RISCV
#include <sof/audio/coefficients/fft/twiddle_32.h>

static __always_inline int32_t fft32_riscv_sat_s32(int64_t v)
{
	int32_t lo = (int32_t)v;
	int32_t hi = (int32_t)(v >> 32);

	if (hi != (lo >> 31))
		return (int32_t)(0x7fffffffU ^ (uint32_t)(hi >> 31));
	return lo;
}

static __always_inline void fft_bfly32(struct icomplex32 *top, struct icomplex32 *bot,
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

	if (ifft) {
		for (i = 0; i < size; i++)
			inb[i].imag = SATP_INT32((int64_t)-1 * inb[i].imag);
	}

	/* Step 1: bit-reverse reorder and downshift by len */
	for (i = 0; i < size; i++) {
		struct icomplex32 *dst = &outb[rev[i]];

		dst->real = inb[i].real >> len;
		dst->imag = inb[i].imag >> len;
	}

	/* Step 2: radix-2 DIT butterfly stages with hoisted twiddle loads */
	for (depth = 1; depth <= len; depth++) {
		m = 1 << depth;
		n = m >> 1;
		step = FFT_SIZE_MAX >> depth;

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
					fft_bfly32(&outb[k], &outb[k + 1], tr0, ti0);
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
						fft_bfly32(&outb[k], &outb[k + n], tr, ti);
				}
			}
		} else {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				fft_bfly32(&outb[j], &outb[j + n],
					   twiddle_real_32[index],
					   twiddle_imag_32[index]);
			}
		}
	}

	/* Shift back for IFFT */
	if (ifft) {
		for (i = 0; i < size; i++) {
			int32_t im = SATP_INT32((int64_t)-1 * outb[i].imag);

			if (len > 0) {
				outb[i].real = fft32_riscv_sat_s32((int64_t)outb[i].real << len);
				outb[i].imag = fft32_riscv_sat_s32((int64_t)im << len);
			} else {
				outb[i].imag = im;
			}
		}
	}
}
#endif /* FFT_RISCV */
