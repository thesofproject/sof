// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include "src_config.h"

#include <sof/audio/format.h>
#include <stddef.h>
#include <stdint.h>

#include "src_common.h"

#if SRC_ARM

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define SRC_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define SRC_ARM_DSP 1
#endif

#if SRC_SHORT
typedef int16_t src_coef_t;
#define SRC_COEF_QSHIFT 15
#else
typedef int32_t src_coef_t;
#define SRC_COEF_QSHIFT 23
#endif

static __always_inline int32_t src_load_coef(const src_coef_t *p)
{
#if SRC_SHORT
	return (int32_t)*p;
#else
	return *p >> 8;
#endif
}

static __always_inline int32_t src_sat_s32(int64_t val)
{
	int32_t lo = (int32_t)val;

	if (__builtin_expect((int32_t)(val >> 32) == (lo >> 31), 1))
		return lo;
	return val > INT32_MAX ? INT32_MAX : INT32_MIN;
}

#if defined(SRC_ARM_NEON)

static __always_inline int32x4_t src_neon_load_coef4(const src_coef_t *p)
{
#if SRC_SHORT
	return vmovl_s16(vld1_s16(p));
#else
	return vshrq_n_s32(vld1q_s32(p), 8);
#endif
}

static __always_inline void src_neon_mac_2ch_seg(const src_coef_t **coef_p,
						 const int32_t *data,
						 size_t count,
						 int64x2_t *acc0,
						 int64x2_t *acc1,
						 int64_t *rem0,
						 int64_t *rem1)
{
	const src_coef_t *coef = *coef_p;
	int64x2_t a0 = *acc0;
	int64x2_t a1 = *acc1;
	size_t i = 0;

	for (; i + 4 <= count; i += 4, coef += 4, data += 8) {
		int32x4_t c = src_neon_load_coef4(coef);
		int32x4x2_t d = vld2q_s32(data);

		a0 = vmlal_s32(a0, vget_low_s32(c), vget_low_s32(d.val[0]));
		a0 = vmlal_high_s32(a0, c, d.val[0]);
		a1 = vmlal_s32(a1, vget_low_s32(c), vget_low_s32(d.val[1]));
		a1 = vmlal_high_s32(a1, c, d.val[1]);
	}
	for (; i < count; i++, coef++, data += 2) {
		int32_t c = src_load_coef(coef);

		*rem0 += (int64_t)c * data[0];
		*rem1 += (int64_t)c * data[1];
	}

	*acc0 = a0;
	*acc1 = a1;
	*coef_p = coef;
}

static __always_inline void src_neon_mac_1ch_seg(const src_coef_t **coef_p,
						 const int32_t *data,
						 size_t count,
						 int64x2_t *acc0,
						 int64_t *rem0)
{
	const src_coef_t *coef = *coef_p;
	int64x2_t a0 = *acc0;
	size_t i = 0;

	for (; i + 4 <= count; i += 4, coef += 4, data += 4) {
		int32x4_t c = src_neon_load_coef4(coef);
		int32x4_t d = vld1q_s32(data);

		a0 = vmlal_s32(a0, vget_low_s32(c), vget_low_s32(d));
		a0 = vmlal_high_s32(a0, c, d);
	}
	for (; i < count; i++, coef++, data++)
		*rem0 += (int64_t)src_load_coef(coef) * (*data);

	*acc0 = a0;
	*coef_p = coef;
}

static __always_inline void src_neon_mac_4ch_seg(const src_coef_t **coef_p,
						 const int32_t *data,
						 size_t count,
						 int64x2_t acc[4],
						 int64_t rem[4])
{
	const src_coef_t *coef = *coef_p;
	int64x2_t a0 = acc[0];
	int64x2_t a1 = acc[1];
	int64x2_t a2 = acc[2];
	int64x2_t a3 = acc[3];
	size_t i = 0;

	for (; i + 4 <= count; i += 4, coef += 4, data += 16) {
		int32x4_t c = src_neon_load_coef4(coef);
		int32x4x4_t d = vld4q_s32(data);

		a0 = vmlal_s32(a0, vget_low_s32(c), vget_low_s32(d.val[0]));
		a0 = vmlal_high_s32(a0, c, d.val[0]);
		a1 = vmlal_s32(a1, vget_low_s32(c), vget_low_s32(d.val[1]));
		a1 = vmlal_high_s32(a1, c, d.val[1]);
		a2 = vmlal_s32(a2, vget_low_s32(c), vget_low_s32(d.val[2]));
		a2 = vmlal_high_s32(a2, c, d.val[2]);
		a3 = vmlal_s32(a3, vget_low_s32(c), vget_low_s32(d.val[3]));
		a3 = vmlal_high_s32(a3, c, d.val[3]);
	}
	for (; i < count; i++, coef++, data += 4) {
		int32_t c = src_load_coef(coef);

		rem[0] += (int64_t)c * data[0];
		rem[1] += (int64_t)c * data[1];
		rem[2] += (int64_t)c * data[2];
		rem[3] += (int64_t)c * data[3];
	}

	acc[0] = a0;
	acc[1] = a1;
	acc[2] = a2;
	acc[3] = a3;
	*coef_p = coef;
}

static __noinline void fir_filter_arm(int32_t *rp, const void *cp, int32_t *wp0,
				      int32_t *fir_start, int32_t *fir_end,
				      const size_t taps_x_nch, const int shift,
				      const int nch)
{
	const int qshift = SRC_COEF_QSHIFT + shift;
	const int32_t rnd = 1 << (qshift - 1);
	const src_coef_t *coef;
	int32_t *data;
	size_t frames;
	size_t n1;
	size_t n2;

	if (nch == 2) {
		int64x2_t acc0 = vdupq_n_s64(0);
		int64x2_t acc1 = vdupq_n_s64(0);
		int64_t y0 = rnd;
		int64_t y1 = rnd;

		data = rp - 1;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data;
		n1 = ((taps_x_nch < frames) ? taps_x_nch : frames) >> 1;
		n2 = (taps_x_nch >> 1) - n1;

		src_neon_mac_2ch_seg(&coef, data, n1, &acc0, &acc1, &y0, &y1);
		if (n2)
			src_neon_mac_2ch_seg(&coef, fir_start, n2, &acc0, &acc1, &y0, &y1);

		y0 += vaddvq_s64(acc0);
		y1 += vaddvq_s64(acc1);
		*wp0 = sat_int32(y1 >> qshift);
		*(wp0 + 1) = sat_int32(y0 >> qshift);
		return;
	}

	if (nch == 1) {
		int64x2_t acc0 = vdupq_n_s64(0);
		int64_t y0 = rnd;

		data = rp;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data;
		n1 = (taps_x_nch < frames) ? taps_x_nch : frames;
		n2 = taps_x_nch - n1;

		src_neon_mac_1ch_seg(&coef, data, n1, &acc0, &y0);
		if (n2)
			src_neon_mac_1ch_seg(&coef, fir_start, n2, &acc0, &y0);

		y0 += vaddvq_s64(acc0);
		*wp0 = sat_int32(y0 >> qshift);
		return;
	}

	if (nch == 4 && (((size_t)(rp - fir_start + 1) & 3U) == 0) &&
	    (((size_t)(fir_end - fir_start) & 3U) == 0)) {
		int64x2_t acc[4] = {
			vdupq_n_s64(0), vdupq_n_s64(0),
			vdupq_n_s64(0), vdupq_n_s64(0)
		};
		int64_t y[4] = { rnd, rnd, rnd, rnd };

		data = rp - 3;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data;
		n1 = ((taps_x_nch < frames) ? taps_x_nch : frames) >> 2;
		n2 = (taps_x_nch >> 2) - n1;

		src_neon_mac_4ch_seg(&coef, data, n1, acc, y);
		if (n2)
			src_neon_mac_4ch_seg(&coef, fir_start, n2, acc, y);

		wp0[0] = sat_int32((y[3] + vaddvq_s64(acc[3])) >> qshift);
		wp0[1] = sat_int32((y[2] + vaddvq_s64(acc[2])) >> qshift);
		wp0[2] = sat_int32((y[1] + vaddvq_s64(acc[1])) >> qshift);
		wp0[3] = sat_int32((y[0] + vaddvq_s64(acc[0])) >> qshift);
		return;
	}

	int32_t *d = rp;
	int32_t *wp = wp0;

	for (int j = 0; j < nch; j++) {
		int64_t y0 = rnd;
		size_t i;

		data = d--;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data + nch - j - 1;
		n1 = (taps_x_nch < frames) ? taps_x_nch : frames;
		n2 = taps_x_nch - n1;

		for (i = 0; i < n1; i += nch, coef++, data += nch)
			y0 += (int64_t)src_load_coef(coef) * (*data);

		data = fir_start + nch - j - 1;
		for (i = 0; i < n2; i += nch, coef++, data += nch)
			y0 += (int64_t)src_load_coef(coef) * (*data);

		*wp++ = sat_int32(y0 >> qshift);
	}
}

#else /* ARMv7E-M / ARMv8-M DSP and ARM32 */

static __always_inline int64_t src_mac(int64_t acc, int32_t a, int32_t b)
{
	return acc + (int64_t)a * b;
}

static __always_inline void src_arm_mac_2ch_seg(const src_coef_t **coef_p,
						const int32_t *data,
						size_t count,
						int64_t *y0_p,
						int64_t *y1_p)
{
	const src_coef_t *coef = *coef_p;
	int64_t y0 = *y0_p;
	int64_t y1 = *y1_p;
	size_t i = 0;

	for (; i + 4 <= count; i += 4, coef += 4, data += 8) {
		int32_t c;

		c = src_load_coef(coef);
		y0 = src_mac(y0, c, data[0]);
		y1 = src_mac(y1, c, data[1]);

		c = src_load_coef(coef + 1);
		y0 = src_mac(y0, c, data[2]);
		y1 = src_mac(y1, c, data[3]);

		c = src_load_coef(coef + 2);
		y0 = src_mac(y0, c, data[4]);
		y1 = src_mac(y1, c, data[5]);

		c = src_load_coef(coef + 3);
		y0 = src_mac(y0, c, data[6]);
		y1 = src_mac(y1, c, data[7]);
	}
	for (; i < count; i++, coef++, data += 2) {
		int32_t c = src_load_coef(coef);

		y0 = src_mac(y0, c, data[0]);
		y1 = src_mac(y1, c, data[1]);
	}

	*y0_p = y0;
	*y1_p = y1;
	*coef_p = coef;
}

static __always_inline int64_t src_arm_mac_1ch_seg(const src_coef_t **coef_p,
						   const int32_t *data,
						   size_t count,
						   int64_t y0)
{
	const src_coef_t *coef = *coef_p;
	size_t i = 0;

	for (; i + 4 <= count; i += 4, coef += 4, data += 4) {
		y0 = src_mac(y0, src_load_coef(coef), data[0]);
		y0 = src_mac(y0, src_load_coef(coef + 1), data[1]);
		y0 = src_mac(y0, src_load_coef(coef + 2), data[2]);
		y0 = src_mac(y0, src_load_coef(coef + 3), data[3]);
	}
	for (; i < count; i++, coef++, data++)
		y0 = src_mac(y0, src_load_coef(coef), *data);

	*coef_p = coef;
	return y0;
}

static __noinline void fir_filter_arm(int32_t *rp, const void *cp, int32_t *wp0,
				      int32_t *fir_start, int32_t *fir_end,
				      const size_t taps_x_nch, const int shift,
				      const int nch)
{
	const int qshift = SRC_COEF_QSHIFT + shift;
	const int32_t rnd = 1 << (qshift - 1);
	const src_coef_t *coef;
	int32_t *data;
	size_t frames;
	size_t n1;
	size_t n2;

	if (nch == 2) {
		int64_t y0 = rnd;
		int64_t y1 = rnd;

		data = rp - 1;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data;
		n1 = ((taps_x_nch < frames) ? taps_x_nch : frames) >> 1;
		n2 = (taps_x_nch >> 1) - n1;

		src_arm_mac_2ch_seg(&coef, data, n1, &y0, &y1);
		if (n2)
			src_arm_mac_2ch_seg(&coef, fir_start, n2, &y0, &y1);

		*wp0 = src_sat_s32(y1 >> qshift);
		*(wp0 + 1) = src_sat_s32(y0 >> qshift);
		return;
	}

	if (nch == 1) {
		int64_t y0 = rnd;

		data = rp;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data;
		n1 = (taps_x_nch < frames) ? taps_x_nch : frames;
		n2 = taps_x_nch - n1;

		y0 = src_arm_mac_1ch_seg(&coef, data, n1, y0);
		if (n2)
			y0 = src_arm_mac_1ch_seg(&coef, fir_start, n2, y0);

		*wp0 = src_sat_s32(y0 >> qshift);
		return;
	}

	int32_t *d = rp;
	int32_t *wp = wp0;
	const size_t step4 = (size_t)nch * 4U;

	for (int j = 0; j < nch; j++) {
		int64_t y0 = rnd;
		size_t i = 0;

		data = d--;
		coef = (const src_coef_t *)cp;
		frames = fir_end - data + nch - j - 1;
		n1 = (taps_x_nch < frames) ? taps_x_nch : frames;
		n2 = taps_x_nch - n1;

		for (; i + step4 <= n1; i += step4, coef += 4, data += step4) {
			y0 = src_mac(y0, src_load_coef(coef), data[0]);
			y0 = src_mac(y0, src_load_coef(coef + 1), data[nch]);
			y0 = src_mac(y0, src_load_coef(coef + 2), data[2 * nch]);
			y0 = src_mac(y0, src_load_coef(coef + 3), data[3 * nch]);
		}
		for (; i < n1; i += nch, coef++, data += nch)
			y0 = src_mac(y0, src_load_coef(coef), *data);

		data = fir_start + nch - j - 1;
		for (i = 0; i + step4 <= n2; i += step4, coef += 4, data += step4) {
			y0 = src_mac(y0, src_load_coef(coef), data[0]);
			y0 = src_mac(y0, src_load_coef(coef + 1), data[nch]);
			y0 = src_mac(y0, src_load_coef(coef + 2), data[2 * nch]);
			y0 = src_mac(y0, src_load_coef(coef + 3), data[3 * nch]);
		}
		for (; i < n2; i += nch, coef++, data += nch)
			y0 = src_mac(y0, src_load_coef(coef), *data);

		*wp++ = src_sat_s32(y0 >> qshift);
	}
}

#endif /* SRC_ARM_NEON */

#if CONFIG_FORMAT_S24LE || CONFIG_FORMAT_S32LE
void src_polyphase_stage_cir(struct src_stage_prm *s)
{
	size_t i;
	int n;
	size_t m;
	size_t n_wrap_buf;
	size_t n_wrap_fir;
	size_t n_min;
	int32_t *rp;
	int32_t *wp;

	struct src_state *fir = s->state;
	const struct src_stage *cfg = s->stage;
	int32_t *fir_delay = fir->fir_delay;
	int32_t *fir_end = &fir->fir_delay[fir->fir_delay_size];
	int32_t *out_delay_end = &fir->out_delay[fir->out_delay_size];
	int32_t *fir_wp = fir->fir_wp;
	int32_t *out_rp = fir->out_rp;
	const void *cp;
	const size_t out_size = fir->out_delay_size * sizeof(int32_t);
	const int nch = s->nch;
	const int shift = s->shift;
	const size_t nch_x_odm = cfg->odm * nch;
	const size_t blk_in_words = nch * cfg->blk_in;
	const size_t blk_out_words = nch * cfg->num_of_subfilters;
	const size_t rewind = nch * (cfg->blk_in + (cfg->num_of_subfilters - 1) * cfg->idm);
	const size_t nch_x_idm = nch * cfg->idm;
	const size_t fir_size = fir->fir_delay_size * sizeof(int32_t);
	const size_t taps_x_nch = cfg->subfilter_length * nch;
	const size_t subfilter_size = cfg->subfilter_length * sizeof(src_coef_t);
	int32_t *x_rptr = (int32_t *)s->x_rptr;
	int32_t *y_wptr = (int32_t *)s->y_wptr;
	int32_t *x_end_addr = (int32_t *)s->x_end_addr;
	int32_t *y_end_addr = (int32_t *)s->y_end_addr;

	for (n = 0; n < s->times; n++) {
		/* Input data, for s24 format s->shift is 8 */
		m = blk_in_words;
		while (m > 0) {
			n_wrap_buf = x_end_addr - x_rptr;
			n_wrap_fir = fir_wp - fir_delay + 1;
			n_min = (n_wrap_fir < n_wrap_buf) ? n_wrap_fir : n_wrap_buf;
			n_min = (m < n_min) ? m : n_min;
			m -= n_min;

			i = 0;
#if defined(SRC_ARM_NEON)
			int32x4_t vshl = vdupq_n_s32(shift);

			for (; i + 4 <= n_min; i += 4, x_rptr += 4, fir_wp -= 4) {
				int32x4_t v = vld1q_s32(x_rptr);
				int32x4_t rev;

				if (shift)
					v = vshlq_s32(v, vshl);
				rev = vrev64q_s32(v);
				rev = vextq_s32(rev, rev, 2);
				vst1q_s32(fir_wp - 3, rev);
			}
#else
			for (; i + 4 <= n_min; i += 4, x_rptr += 4, fir_wp -= 4) {
				fir_wp[0] = (int32_t)((uint32_t)x_rptr[0] << shift);
				fir_wp[-1] = (int32_t)((uint32_t)x_rptr[1] << shift);
				fir_wp[-2] = (int32_t)((uint32_t)x_rptr[2] << shift);
				fir_wp[-3] = (int32_t)((uint32_t)x_rptr[3] << shift);
			}
#endif
			for (; i < n_min; i++) {
				*fir_wp-- = (int32_t)((uint32_t)*x_rptr << shift);
				x_rptr++;
			}
			src_dec_wrap(&fir_wp, fir_delay, fir_size);
			src_inc_wrap(&x_rptr, x_end_addr, s->x_size);
		}

		/* Filter */
		cp = cfg->coefs;
		rp = fir_wp + rewind;
		src_inc_wrap(&rp, fir_end, fir_size);
		wp = out_rp;
		for (i = 0; i < cfg->num_of_subfilters; i++) {
			fir_filter_arm(rp, cp, wp, fir_delay, fir_end,
				       taps_x_nch, cfg->shift, nch);
			wp += nch_x_odm;
			cp = (const char *)cp + subfilter_size;
			src_inc_wrap(&wp, out_delay_end, out_size);
			rp -= nch_x_idm;
			src_dec_wrap(&rp, fir_delay, fir_size);
		}

		/* Output, for s24 format s->shift is 8 */
		m = blk_out_words;
		while (m > 0) {
			n_wrap_fir = out_delay_end - out_rp;
			n_wrap_buf = y_end_addr - y_wptr;
			n_min = (n_wrap_fir < n_wrap_buf) ? n_wrap_fir : n_wrap_buf;
			n_min = (m < n_min) ? m : n_min;
			m -= n_min;

			i = 0;
#if defined(SRC_ARM_NEON)
			int32x4_t vshr = vdupq_n_s32(-shift);

			for (; i + 4 <= n_min; i += 4, y_wptr += 4, out_rp += 4) {
				int32x4_t v = vld1q_s32(out_rp);

				if (shift)
					v = vshlq_s32(v, vshr);
				vst1q_s32(y_wptr, v);
			}
#else
			for (; i + 4 <= n_min; i += 4, y_wptr += 4, out_rp += 4) {
				y_wptr[0] = out_rp[0] >> shift;
				y_wptr[1] = out_rp[1] >> shift;
				y_wptr[2] = out_rp[2] >> shift;
				y_wptr[3] = out_rp[3] >> shift;
			}
#endif
			for (; i < n_min; i++)
				*y_wptr++ = *out_rp++ >> shift;

			src_inc_wrap(&y_wptr, y_end_addr, s->y_size);
			src_inc_wrap(&out_rp, out_delay_end, out_size);
		}
	}

	fir->fir_wp = fir_wp;
	fir->out_rp = out_rp;
	s->x_rptr = x_rptr;
	s->y_wptr = y_wptr;
}
#endif /* CONFIG_FORMAT_S24LE || CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_S16LE
static __always_inline int16_t src_s32_to_s16_rnd(int32_t x)
{
	int32_t v = ((x >> 15) + 1) >> 1;

#if defined(SRC_ARM_DSP)
	return arm_sat_s16(v);
#else
	return sat_int16(v);
#endif
}

void src_polyphase_stage_cir_s16(struct src_stage_prm *s)
{
	size_t i;
	int n;
	size_t m;
	size_t n_wrap_buf;
	size_t n_wrap_fir;
	size_t n_min;
	int32_t *rp;
	int32_t *wp;

	struct src_state *fir = s->state;
	const struct src_stage *cfg = s->stage;
	int32_t *fir_delay = fir->fir_delay;
	int32_t *fir_end = &fir->fir_delay[fir->fir_delay_size];
	int32_t *out_delay_end = &fir->out_delay[fir->out_delay_size];
	int32_t *fir_wp = fir->fir_wp;
	int32_t *out_rp = fir->out_rp;
	const void *cp;
	const size_t out_size = fir->out_delay_size * sizeof(int32_t);
	const int nch = s->nch;
	const size_t nch_x_odm = cfg->odm * nch;
	const size_t blk_in_words = nch * cfg->blk_in;
	const size_t blk_out_words = nch * cfg->num_of_subfilters;
	const size_t rewind = nch * (cfg->blk_in + (cfg->num_of_subfilters - 1) * cfg->idm);
	const size_t nch_x_idm = nch * cfg->idm;
	const size_t fir_size = fir->fir_delay_size * sizeof(int32_t);
	const size_t taps_x_nch = cfg->subfilter_length * nch;
	const size_t subfilter_size = cfg->subfilter_length * sizeof(src_coef_t);
	int16_t *x_rptr = (int16_t *)s->x_rptr;
	int16_t *y_wptr = (int16_t *)s->y_wptr;
	int16_t *x_end_addr = (int16_t *)s->x_end_addr;
	int16_t *y_end_addr = (int16_t *)s->y_end_addr;

	for (n = 0; n < s->times; n++) {
		/* Input data, fixed shift by 16 */
		m = blk_in_words;
		while (m > 0) {
			n_wrap_buf = x_end_addr - x_rptr;
			n_wrap_fir = fir_wp - fir_delay + 1;
			n_min = (n_wrap_fir < n_wrap_buf) ? n_wrap_fir : n_wrap_buf;
			n_min = (m < n_min) ? m : n_min;
			m -= n_min;

			i = 0;
#if defined(SRC_ARM_NEON)
			for (; i + 4 <= n_min; i += 4, x_rptr += 4, fir_wp -= 4) {
				int32x4_t v = vshll_n_s16(vld1_s16(x_rptr), 16);
				int32x4_t rev = vrev64q_s32(v);

				rev = vextq_s32(rev, rev, 2);
				vst1q_s32(fir_wp - 3, rev);
			}
#else
			for (; i + 4 <= n_min; i += 4, x_rptr += 4, fir_wp -= 4) {
				fir_wp[0] = (int32_t)((uint32_t)(int32_t)x_rptr[0] << 16);
				fir_wp[-1] = (int32_t)((uint32_t)(int32_t)x_rptr[1] << 16);
				fir_wp[-2] = (int32_t)((uint32_t)(int32_t)x_rptr[2] << 16);
				fir_wp[-3] = (int32_t)((uint32_t)(int32_t)x_rptr[3] << 16);
			}
#endif
			for (; i < n_min; i++) {
				*fir_wp-- = (int32_t)((uint32_t)(int32_t)*x_rptr << 16);
				x_rptr++;
			}
			src_dec_wrap(&fir_wp, fir_delay, fir_size);
			src_inc_wrap_s16(&x_rptr, x_end_addr, s->x_size);
		}

		/* Filter */
		cp = cfg->coefs;
		rp = fir_wp + rewind;
		src_inc_wrap(&rp, fir_end, fir_size);
		wp = out_rp;
		for (i = 0; i < cfg->num_of_subfilters; i++) {
			fir_filter_arm(rp, cp, wp, fir_delay, fir_end,
				       taps_x_nch, cfg->shift, nch);
			wp += nch_x_odm;
			cp = (const char *)cp + subfilter_size;
			src_inc_wrap(&wp, out_delay_end, out_size);
			rp -= nch_x_idm;
			src_dec_wrap(&rp, fir_delay, fir_size);
		}

		/* Output, fixed rounding shift by 16 */
		m = blk_out_words;
		while (m > 0) {
			n_wrap_fir = out_delay_end - out_rp;
			n_wrap_buf = y_end_addr - y_wptr;
			n_min = (n_wrap_fir < n_wrap_buf) ? n_wrap_fir : n_wrap_buf;
			n_min = (m < n_min) ? m : n_min;
			m -= n_min;

			i = 0;
#if defined(SRC_ARM_NEON)
			for (; i + 8 <= n_min; i += 8, y_wptr += 8, out_rp += 8) {
				int16x4_t lo = vqrshrn_n_s32(vld1q_s32(out_rp), 16);
				int16x4_t hi = vqrshrn_n_s32(vld1q_s32(out_rp + 4), 16);

				vst1q_s16(y_wptr, vcombine_s16(lo, hi));
			}
			if (i + 4 <= n_min) {
				vst1_s16(y_wptr, vqrshrn_n_s32(vld1q_s32(out_rp), 16));
				i += 4;
				y_wptr += 4;
				out_rp += 4;
			}
#else
			for (; i + 4 <= n_min; i += 4, y_wptr += 4, out_rp += 4) {
				y_wptr[0] = src_s32_to_s16_rnd(out_rp[0]);
				y_wptr[1] = src_s32_to_s16_rnd(out_rp[1]);
				y_wptr[2] = src_s32_to_s16_rnd(out_rp[2]);
				y_wptr[3] = src_s32_to_s16_rnd(out_rp[3]);
			}
#endif
			for (; i < n_min; i++)
				*y_wptr++ = src_s32_to_s16_rnd(*out_rp++);

			src_inc_wrap_s16(&y_wptr, y_end_addr, s->y_size);
			src_inc_wrap(&out_rp, out_delay_end, out_size);
		}
	}

	fir->fir_wp = fir_wp;
	fir->out_rp = out_rp;
	s->x_rptr = x_rptr;
	s->y_wptr = y_wptr;
}
#endif /* CONFIG_FORMAT_S16LE */

#endif /* SRC_ARM */
