// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <sof/math/icomplex16.h>
#include <sof/common.h>
#include <stdint.h>

#ifdef FFT_RISCV
#include <sof/audio/coefficients/fft/twiddle_16.h>

static inline int16_t fft_riscv_sat_s16(int32_t v)
{
	if (__builtin_expect((uint32_t)(v + 32768) <= 65535U, 1))
		return (int16_t)v;
	return v > 32767 ? 32767 : -32768;
}

static inline void fft_bfly16(struct icomplex16 *top, struct icomplex16 *bot,
			      int32_t tr, int32_t ti)
{
	int32_t br = bot->real;
	int32_t bi = bot->imag;
	int16_t mr = (int16_t)((tr * br - ti * bi + 16384) >> 15);
	int16_t mi = (int16_t)((tr * bi + ti * br + 16384) >> 15);
	int16_t top_r = top->real;
	int16_t top_i = top->imag;

	top->real = (int16_t)(top_r + mr);
	top->imag = (int16_t)(top_i + mi);
	bot->real = (int16_t)(top_r - mr);
	bot->imag = (int16_t)(top_i - mi);
}

static inline void fft_bfly16_real_tw(struct icomplex16 *top, struct icomplex16 *bot,
				      int32_t tr)
{
	int16_t mr = (int16_t)((tr * bot->real + 16384) >> 15);
	int16_t mi = (int16_t)((tr * bot->imag + 16384) >> 15);
	int16_t top_r = top->real;
	int16_t top_i = top->imag;

	top->real = (int16_t)(top_r + mr);
	top->imag = (int16_t)(top_i + mi);
	bot->real = (int16_t)(top_r - mr);
	bot->imag = (int16_t)(top_i - mi);
}

static inline void fft_bfly16_imag_tw(struct icomplex16 *top, struct icomplex16 *bot,
				      int32_t ti)
{
	int16_t mr = (int16_t)((-ti * bot->imag + 16384) >> 15);
	int16_t mi = (int16_t)((ti * bot->real + 16384) >> 15);
	int16_t top_r = top->real;
	int16_t top_i = top->imag;

	top->real = (int16_t)(top_r + mr);
	top->imag = (int16_t)(top_i + mi);
	bot->real = (int16_t)(top_r - mr);
	bot->imag = (int16_t)(top_i - mi);
}

void fft_execute_16(struct fft_plan *plan, bool ifft)
{
	struct icomplex16 *inb;
	struct icomplex16 *outb;
	int size;
	int len;
	int depth;
	int i, j, k, m, n, step;

	if (!plan || !plan->bit_reverse_idx)
		return;

	inb = plan->inb16;
	outb = plan->outb16;
	if (!inb || !outb)
		return;

	size = plan->size;
	len = plan->len;

	if (ifft) {
		for (i = 0; i < size; i++)
			inb[i].imag = fft_riscv_sat_s16(-((int32_t)inb[i].imag));
	}

	/*
	 * Step 1: bit-reverse reorder and downshift by len.
	 * Start at i = 1 to match upstream fft_16.c and fft_16_hifi3.c bit-for-bit.
	 */
	if (len > 0) {
		int32_t rnd = 1 << (len - 1);
		const uint16_t *rev = plan->bit_reverse_idx;

		for (i = 1; i < size; i++) {
			struct icomplex16 *dst = &outb[rev[i]];

			dst->real = (int16_t)(((int32_t)inb[i].real + rnd) >> len);
			dst->imag = (int16_t)(((int32_t)inb[i].imag + rnd) >> len);
		}
	} else {
		for (i = 1; i < size; i++)
			outb[plan->bit_reverse_idx[i]] = inb[i];
	}

	/* Step 2: radix-2 DIT butterfly stages with hoisted twiddle loads */
	for (depth = 1; depth <= len; depth++) {
		m = 1 << depth;
		n = m >> 1;
		step = FFT_SIZE_MAX >> depth;

		if (depth == 1) {
			int32_t tr0 = twiddle_real_16[0];
			int32_t ti0 = twiddle_imag_16[0];

			if (ti0 == 0) {
				for (k = 0; k + 4 <= size; k += 4) {
					fft_bfly16_real_tw(&outb[k], &outb[k + 1], tr0);
					fft_bfly16_real_tw(&outb[k + 2], &outb[k + 3], tr0);
				}
				for (; k < size; k += 2)
					fft_bfly16_real_tw(&outb[k], &outb[k + 1], tr0);
			} else {
				for (k = 0; k < size; k += 2)
					fft_bfly16(&outb[k], &outb[k + 1], tr0, ti0);
			}
		} else if (depth < len) {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				int32_t tr = twiddle_real_16[index];
				int32_t ti = twiddle_imag_16[index];

				if (ti == 0) {
					for (k = j; k < size; k += m)
						fft_bfly16_real_tw(&outb[k], &outb[k + n], tr);
				} else if (tr == 0) {
					for (k = j; k < size; k += m)
						fft_bfly16_imag_tw(&outb[k], &outb[k + n], ti);
				} else {
					for (k = j; k < size; k += m)
						fft_bfly16(&outb[k], &outb[k + n], tr, ti);
				}
			}
		} else {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				fft_bfly16(&outb[j], &outb[j + n],
					   twiddle_real_16[index],
					   twiddle_imag_16[index]);
			}
		}
	}

	/* Shift back for IFFT */
	if (ifft) {
		for (i = 0; i < size; i++) {
			outb[i].real = fft_riscv_sat_s16((int32_t)outb[i].real << len);
			outb[i].imag = fft_riscv_sat_s16((int32_t)outb[i].imag << len);
		}
	}
}
#endif /* FFT_RISCV */
