// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <sof/math/icomplex16.h>
#include <sof/common.h>
#include <stdint.h>
#include <string.h>

#ifdef FFT_ARM
#include <sof/audio/coefficients/fft/twiddle_16.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define FFT16_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define FFT16_ARM_DSP 1
#endif

#if defined(FFT16_ARM_DSP)
static inline int32_t fft_arm_smusd(uint32_t a, uint32_t b)
{
	int32_t res;

	__asm__("smusd %0, %1, %2" : "=r"(res) : "r"(a), "r"(b));
	return res;
}

static inline int32_t fft_arm_smuadx(uint32_t a, uint32_t b)
{
	int32_t res;

	__asm__("smuadx %0, %1, %2" : "=r"(res) : "r"(a), "r"(b));
	return res;
}

static inline uint32_t fft_arm_sadd16(uint32_t a, uint32_t b)
{
	uint32_t res;

	__asm__("sadd16 %0, %1, %2" : "=r"(res) : "r"(a), "r"(b));
	return res;
}

static inline uint32_t fft_arm_ssub16(uint32_t a, uint32_t b)
{
	uint32_t res;

	__asm__("ssub16 %0, %1, %2" : "=r"(res) : "r"(a), "r"(b));
	return res;
}

static inline uint32_t fft_pack_c16(int16_t re, int16_t im)
{
	return ((uint32_t)(uint16_t)im << 16) | (uint16_t)re;
}

static inline void fft_bfly16_dsp(struct icomplex16 *top, struct icomplex16 *bot,
				  uint32_t tw)
{
	uint32_t t, b, m, r_top, r_bot;
	int32_t mr, mi;

	memcpy(&t, top, sizeof(t));
	memcpy(&b, bot, sizeof(b));
	mr = (fft_arm_smusd(tw, b) + 16384) >> 15;
	mi = (fft_arm_smuadx(tw, b) + 16384) >> 15;
	m = arm_pkhbt((uint32_t)(uint16_t)mr, (uint32_t)(uint16_t)mi, 16);
	r_top = fft_arm_sadd16(t, m);
	r_bot = fft_arm_ssub16(t, m);
	memcpy(top, &r_top, sizeof(r_top));
	memcpy(bot, &r_bot, sizeof(r_bot));
}
#endif

static inline void fft_bfly16_scalar(struct icomplex16 *top, struct icomplex16 *bot,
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

	/* Convert to complex conjugate for IFFT */
	if (ifft) {
		i = 0;
#if defined(FFT16_ARM_NEON)
		for (; i + 8 <= size; i += 8) {
			int16x8x2_t v = vld2q_s16(&inb[i].real);

			v.val[1] = vqnegq_s16(v.val[1]);
			vst2q_s16(&inb[i].real, v);
		}
#endif
		for (; i < size; i++) {
#if defined(FFT16_ARM_DSP)
			inb[i].imag = arm_sat_s16(-((int32_t)inb[i].imag));
#else
			inb[i].imag = sat_int16(-((int32_t)inb[i].imag));
#endif
		}
	}

	/*
	 * Step 1: bit-reverse reorder and downshift by len (len >= 1 fits in int16_t).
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

	/* Step 2: radix-2 DIT butterfly stages */
	for (depth = 1; depth <= len; depth++) {
		m = 1 << depth;
		n = m >> 1;
		step = FFT_SIZE_MAX >> depth;

#if defined(FFT16_ARM_NEON)
		if (n >= 4) {
			for (k = 0; k < size; k += m) {
				int index = 0;

				for (j = 0; j + 4 <= n; j += 4) {
					int16x4_t tr, ti;
					int16x4x2_t t, b, o_top, o_bot;
					int32x4_t pr, pi;
					int16x4_t mr, mi;

					if (step == 1) {
						tr = vld1_s16(&twiddle_real_16[index]);
						ti = vld1_s16(&twiddle_imag_16[index]);
					} else {
						int16_t tra[4] = {
							twiddle_real_16[index],
							twiddle_real_16[index + step],
							twiddle_real_16[index + 2 * step],
							twiddle_real_16[index + 3 * step],
						};
						int16_t tia[4] = {
							twiddle_imag_16[index],
							twiddle_imag_16[index + step],
							twiddle_imag_16[index + 2 * step],
							twiddle_imag_16[index + 3 * step],
						};

						tr = vld1_s16(tra);
						ti = vld1_s16(tia);
					}
					index += 4 * step;

					t = vld2_s16(&outb[k + j].real);
					b = vld2_s16(&outb[k + j + n].real);
					pr = vmlsl_s16(vmull_s16(tr, b.val[0]), ti, b.val[1]);
					pi = vmlal_s16(vmull_s16(tr, b.val[1]), ti, b.val[0]);
					mr = vrshrn_n_s32(pr, 15);
					mi = vrshrn_n_s32(pi, 15);
					o_top.val[0] = vadd_s16(t.val[0], mr);
					o_top.val[1] = vadd_s16(t.val[1], mi);
					o_bot.val[0] = vsub_s16(t.val[0], mr);
					o_bot.val[1] = vsub_s16(t.val[1], mi);
					vst2_s16(&outb[k + j].real, o_top);
					vst2_s16(&outb[k + j + n].real, o_bot);
				}
			}
			continue;
		}
#endif
		/* Twiddle-hoisted loop order: load each twiddle once across all groups */
		if (depth == 1) {
			int32_t tr0 = twiddle_real_16[0];
			int32_t ti0 = twiddle_imag_16[0];

			if (ti0 == 0) {
				for (k = 0; k < size; k += 2)
					fft_bfly16_real_tw(&outb[k], &outb[k + 1], tr0);
			} else {
				for (k = 0; k < size; k += 2)
					fft_bfly16_scalar(&outb[k], &outb[k + 1], tr0, ti0);
			}
		} else if (depth < len) {
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
				int32_t tr = twiddle_real_16[index];
				int32_t ti = twiddle_imag_16[index];

				if (ti == 0) {
					for (k = j; k < size; k += m)
						fft_bfly16_real_tw(&outb[k], &outb[k + n], tr);
				} else {
#if defined(FFT16_ARM_DSP)
					uint32_t tw = fft_pack_c16((int16_t)tr, (int16_t)ti);

					for (k = j; k < size; k += m)
						fft_bfly16_dsp(&outb[k], &outb[k + n], tw);
#else
					for (k = j; k < size; k += m)
						fft_bfly16_scalar(&outb[k], &outb[k + n], tr, ti);
#endif
				}
			}
		} else {
			/* Final stage: single group k = 0, contiguous outb[j] and outb[j + n] */
			int index = 0;

			for (j = 0; j < n; j++, index += step) {
#if defined(FFT16_ARM_DSP)
				uint32_t tw = fft_pack_c16(twiddle_real_16[index],
							   twiddle_imag_16[index]);

				fft_bfly16_dsp(&outb[j], &outb[j + n], tw);
#else
				fft_bfly16_scalar(&outb[j], &outb[j + n],
						  twiddle_real_16[index],
						  twiddle_imag_16[index]);
#endif
			}
		}
	}

	/* Shift back for IFFT */
	if (ifft) {
		i = 0;
#if defined(FFT16_ARM_NEON)
		int16x8_t vsh = vdupq_n_s16((int16_t)len);

		for (; i + 4 <= size; i += 4) {
			int16x8_t v = vld1q_s16(&outb[i].real);

			vst1q_s16(&outb[i].real, vqshlq_s16(v, vsh));
		}
#endif
		for (; i < size; i++) {
#if defined(FFT16_ARM_DSP)
			outb[i].real = arm_sat_s16((int32_t)outb[i].real << len);
			outb[i].imag = arm_sat_s16((int32_t)outb[i].imag << len);
#else
			outb[i].real = sat_int16((int32_t)outb[i].real << len);
			outb[i].imag = sat_int16((int32_t)outb[i].imag << len);
#endif
		}
	}
}
#endif /* FFT_ARM */
