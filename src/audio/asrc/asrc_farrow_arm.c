// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/common.h>

#if SOF_USE_ARM_SIMD(ASRC)

#include "asrc_farrow.h"
#include <sof/audio/format.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define ASRC_ARM_NEON 1
#elif (defined(__arm__) || defined(__thumb__) || defined(CONFIG_ARM)) && \
	defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include <sof/audio/arm_simd.h>
#define ASRC_ARM_DSP 1
#endif

LOG_MODULE_DECLARE(asrc, CONFIG_SOF_LOG_LEVEL);

static __always_inline int32_t asrc_sat_s32(int64_t val)
{
	int32_t lo = (int32_t)val;

	if (__builtin_expect((int32_t)(val >> 32) == (lo >> 31), 1))
		return lo;
	return val > INT32_MAX ? INT32_MAX : INT32_MIN;
}

static __always_inline int16_t asrc_sat_s16(int32_t val)
{
#if defined(ASRC_ARM_DSP)
	return arm_sat_s16(val);
#else
	return sat_int16(val);
#endif
}

static __always_inline int32_t asrc_calc_time_q31(uint32_t time_value)
{
	uint64_t shifted = (uint64_t)time_value << 4;

	return shifted > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)shifted;
}

#if defined(ASRC_ARM_NEON)

void asrc_fir_filter16(struct asrc_farrow *src_obj, int16_t **output_buffers,
		       int index_output_frame)
{
	const int32_t *filter = src_obj->impulse_response;
	const int len = src_obj->filter_length;
	const int wpos = src_obj->buffer_write_position;
	const int nch = src_obj->num_channels;
	int out_idx;
	int ch = 0;

	if (src_obj->output_format == ASRC_IOF_INTERLEAVED)
		out_idx = nch * index_output_frame;
	else
		out_idx = index_output_frame;

	/* Process channel pairs to share impulse_response loads */
	for (; ch + 2 <= nch; ch += 2) {
		const int16_t *b0 = &src_obj->ring_buffers16[ch][wpos];
		const int16_t *b1 = &src_obj->ring_buffers16[ch + 1][wpos];
		int64x2_t acc0 = vdupq_n_s64(0);
		int64x2_t acc1 = vdupq_n_s64(0);
		int64_t p0 = 0;
		int64_t p1 = 0;
		int32_t r0, r1;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			int32x4_t f = vld1q_s32(filter + n);
			int32x4_t s0 = vmovl_s16(vld1_s16(b0 + n));
			int32x4_t s1 = vmovl_s16(vld1_s16(b1 + n));

			acc0 = vmlal_s32(acc0, vget_low_s32(s0), vget_low_s32(f));
			acc0 = vmlal_high_s32(acc0, s0, f);
			acc1 = vmlal_s32(acc1, vget_low_s32(s1), vget_low_s32(f));
			acc1 = vmlal_high_s32(acc1, s1, f);
		}
		for (; n < len; n++) {
			int32_t f = filter[n];

			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;
		}

		p0 += vaddvq_s64(acc0);
		p1 += vaddvq_s64(acc1);
		r0 = sat_int32(Q_SHIFT(p0, 45, 31));
		r1 = sat_int32(Q_SHIFT(p1, 45, 31));
		output_buffers[ch][out_idx] = sat_int16(Q_SHIFT_RND(r0, 31, 15));
		output_buffers[ch + 1][out_idx] = sat_int16(Q_SHIFT_RND(r1, 31, 15));
	}

	if (ch < nch) {
		const int16_t *b0 = &src_obj->ring_buffers16[ch][wpos];
		int64x2_t acc0 = vdupq_n_s64(0);
		int64_t p0 = 0;
		int32_t r0;
		int n = 0;

		for (; n + 8 <= len; n += 8) {
			int16x8_t sb = vld1q_s16(b0 + n);
			int32x4_t s_lo = vmovl_s16(vget_low_s16(sb));
			int32x4_t s_hi = vmovl_high_s16(sb);
			int32x4_t f_lo = vld1q_s32(filter + n);
			int32x4_t f_hi = vld1q_s32(filter + n + 4);

			acc0 = vmlal_s32(acc0, vget_low_s32(s_lo), vget_low_s32(f_lo));
			acc0 = vmlal_high_s32(acc0, s_lo, f_lo);
			acc0 = vmlal_s32(acc0, vget_low_s32(s_hi), vget_low_s32(f_hi));
			acc0 = vmlal_high_s32(acc0, s_hi, f_hi);
		}
		if (n + 4 <= len) {
			int32x4_t s0 = vmovl_s16(vld1_s16(b0 + n));
			int32x4_t f = vld1q_s32(filter + n);

			acc0 = vmlal_s32(acc0, vget_low_s32(s0), vget_low_s32(f));
			acc0 = vmlal_high_s32(acc0, s0, f);
			n += 4;
		}
		for (; n < len; n++)
			p0 += (int64_t)b0[n] * filter[n];

		p0 += vaddvq_s64(acc0);
		r0 = sat_int32(Q_SHIFT(p0, 45, 31));
		output_buffers[ch][out_idx] = sat_int16(Q_SHIFT_RND(r0, 31, 15));
	}
}

void asrc_fir_filter32(struct asrc_farrow *src_obj, int32_t **output_buffers,
		       int index_output_frame)
{
	const int32_t *filter = src_obj->impulse_response;
	const int len = src_obj->filter_length;
	const int wpos = src_obj->buffer_write_position;
	const int nch = src_obj->num_channels;
	int out_idx;
	int ch = 0;

	if (src_obj->output_format == ASRC_IOF_INTERLEAVED)
		out_idx = nch * index_output_frame;
	else
		out_idx = index_output_frame;

	for (; ch + 2 <= nch; ch += 2) {
		const int32_t *b0 = &src_obj->ring_buffers32[ch][wpos];
		const int32_t *b1 = &src_obj->ring_buffers32[ch + 1][wpos];
		int64x2_t acc0 = vdupq_n_s64(0);
		int64x2_t acc1 = vdupq_n_s64(0);
		int64_t p0 = 0;
		int64_t p1 = 0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			int32x4_t f = vshrq_n_s32(vld1q_s32(filter + n), 8);
			int32x4_t s0 = vld1q_s32(b0 + n);
			int32x4_t s1 = vld1q_s32(b1 + n);

			acc0 = vmlal_s32(acc0, vget_low_s32(s0), vget_low_s32(f));
			acc0 = vmlal_high_s32(acc0, s0, f);
			acc1 = vmlal_s32(acc1, vget_low_s32(s1), vget_low_s32(f));
			acc1 = vmlal_high_s32(acc1, s1, f);
		}
		for (; n < len; n++) {
			int32_t f = filter[n] >> 8;

			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;
		}

		p0 += vaddvq_s64(acc0);
		p1 += vaddvq_s64(acc1);
		output_buffers[ch][out_idx] = sat_int32(Q_SHIFT(p0, 53, 31));
		output_buffers[ch + 1][out_idx] = sat_int32(Q_SHIFT(p1, 53, 31));
	}

	if (ch < nch) {
		const int32_t *b0 = &src_obj->ring_buffers32[ch][wpos];
		int64x2_t acc0 = vdupq_n_s64(0);
		int64_t p0 = 0;
		int n = 0;

		for (; n + 8 <= len; n += 8) {
			int32x4_t f_lo = vshrq_n_s32(vld1q_s32(filter + n), 8);
			int32x4_t f_hi = vshrq_n_s32(vld1q_s32(filter + n + 4), 8);
			int32x4_t s_lo = vld1q_s32(b0 + n);
			int32x4_t s_hi = vld1q_s32(b0 + n + 4);

			acc0 = vmlal_s32(acc0, vget_low_s32(s_lo), vget_low_s32(f_lo));
			acc0 = vmlal_high_s32(acc0, s_lo, f_lo);
			acc0 = vmlal_s32(acc0, vget_low_s32(s_hi), vget_low_s32(f_hi));
			acc0 = vmlal_high_s32(acc0, s_hi, f_hi);
		}
		if (n + 4 <= len) {
			int32x4_t f = vshrq_n_s32(vld1q_s32(filter + n), 8);
			int32x4_t s0 = vld1q_s32(b0 + n);

			acc0 = vmlal_s32(acc0, vget_low_s32(s0), vget_low_s32(f));
			acc0 = vmlal_high_s32(acc0, s0, f);
			n += 4;
		}
		for (; n < len; n++)
			p0 += (int64_t)b0[n] * (filter[n] >> 8);

		p0 += vaddvq_s64(acc0);
		output_buffers[ch][out_idx] = sat_int32(Q_SHIFT(p0, 53, 31));
	}
}

/*
 * Horner polynomial evaluation using NEON SQRDMULH (vqrdmulhq_s32), which is
 * bit-exact with q_multsr_sat_32x32(a, time, 31). Processes 4 impulse response
 * bins per iteration (two adjacent 2-bin polyphase groups of 2*order words).
 */
static __always_inline void asrc_calc_ir_neon(struct asrc_farrow *src_obj, const int order)
{
	const int32_t *filter_p = src_obj->polyphase_filters;
	int32_t *result_p = src_obj->impulse_response;
	const int32_t time = asrc_calc_time_q31(src_obj->time_value);
	const int32x4_t vtime = vdupq_n_s32(time);
	const int32x2_t vtime2 = vdup_n_s32(time);
	const int group_stride = 2 * order;
	int pairs = src_obj->filter_length >> 1;
	int idx = 0;

	for (; idx + 2 <= pairs; idx += 2) {
		const int32_t *p0 = filter_p;
		const int32_t *p1 = filter_p + group_stride;
		int32x4_t acc = vcombine_s32(vld1_s32(p0), vld1_s32(p1));
		int32x4_t c;

		c = vcombine_s32(vld1_s32(p0 + 2), vld1_s32(p1 + 2));
		acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		c = vcombine_s32(vld1_s32(p0 + 4), vld1_s32(p1 + 4));
		acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		c = vcombine_s32(vld1_s32(p0 + 6), vld1_s32(p1 + 6));
		acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		if (order >= 5) {
			c = vcombine_s32(vld1_s32(p0 + 8), vld1_s32(p1 + 8));
			acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		}
		if (order >= 6) {
			c = vcombine_s32(vld1_s32(p0 + 10), vld1_s32(p1 + 10));
			acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		}
		if (order >= 7) {
			c = vcombine_s32(vld1_s32(p0 + 12), vld1_s32(p1 + 12));
			acc = vaddq_s32(c, vqrdmulhq_s32(acc, vtime));
		}

		vst1q_s32(result_p, acc);
		result_p += 4;
		filter_p += 2 * group_stride;
	}

	if (idx < pairs) {
		int32x2_t acc = vld1_s32(filter_p);

		for (int k = 1; k < order; k++) {
			int32x2_t c = vld1_s32(filter_p + 2 * k);

			acc = vadd_s32(c, vqrdmulh_s32(acc, vtime2));
		}
		vst1_s32(result_p, acc);
	}
}

#else /* ARMv7E-M / ARMv8-M DSP and ARM32 */

static __always_inline int64_t asrc_mac(int64_t acc, int32_t a, int32_t b)
{
	return acc + (int64_t)a * b;
}

/*
 * Because time = sat_int32((uint64_t)time_value << 4) is non-negative
 * (0 <= time <= INT32_MAX), (a * time + 2^30) >> 31 never overflows int32_t,
 * so this is bit-exact with q_multsr_sat_32x32(a, time, 31) without branches.
 */
static __always_inline int32_t asrc_q31_mul_rnd(int32_t a, int32_t time)
{
	return (int32_t)(((int64_t)a * time + (1LL << 30)) >> 31);
}

void asrc_fir_filter16(struct asrc_farrow *src_obj, int16_t **output_buffers,
		       int index_output_frame)
{
	const int32_t *filter = src_obj->impulse_response;
	const int len = src_obj->filter_length;
	const int wpos = src_obj->buffer_write_position;
	const int nch = src_obj->num_channels;
	int out_idx;
	int ch = 0;

	if (src_obj->output_format == ASRC_IOF_INTERLEAVED)
		out_idx = nch * index_output_frame;
	else
		out_idx = index_output_frame;

	for (; ch + 2 <= nch; ch += 2) {
		const int16_t *b0 = &src_obj->ring_buffers16[ch][wpos];
		const int16_t *b1 = &src_obj->ring_buffers16[ch + 1][wpos];
		int64_t p0 = 0;
		int64_t p1 = 0;
		int32_t r0, r1;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			int32_t f;

			f = filter[n];
			p0 = asrc_mac(p0, b0[n], f);
			p1 = asrc_mac(p1, b1[n], f);

			f = filter[n + 1];
			p0 = asrc_mac(p0, b0[n + 1], f);
			p1 = asrc_mac(p1, b1[n + 1], f);

			f = filter[n + 2];
			p0 = asrc_mac(p0, b0[n + 2], f);
			p1 = asrc_mac(p1, b1[n + 2], f);

			f = filter[n + 3];
			p0 = asrc_mac(p0, b0[n + 3], f);
			p1 = asrc_mac(p1, b1[n + 3], f);
		}
		for (; n < len; n++) {
			int32_t f = filter[n];

			p0 = asrc_mac(p0, b0[n], f);
			p1 = asrc_mac(p1, b1[n], f);
		}

		r0 = asrc_sat_s32(Q_SHIFT(p0, 45, 31));
		r1 = asrc_sat_s32(Q_SHIFT(p1, 45, 31));
		output_buffers[ch][out_idx] = asrc_sat_s16(Q_SHIFT_RND(r0, 31, 15));
		output_buffers[ch + 1][out_idx] = asrc_sat_s16(Q_SHIFT_RND(r1, 31, 15));
	}

	if (ch < nch) {
		const int16_t *b0 = &src_obj->ring_buffers16[ch][wpos];
		int64_t p0 = 0;
		int32_t r0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			p0 = asrc_mac(p0, b0[n], filter[n]);
			p0 = asrc_mac(p0, b0[n + 1], filter[n + 1]);
			p0 = asrc_mac(p0, b0[n + 2], filter[n + 2]);
			p0 = asrc_mac(p0, b0[n + 3], filter[n + 3]);
		}
		for (; n < len; n++)
			p0 = asrc_mac(p0, b0[n], filter[n]);

		r0 = asrc_sat_s32(Q_SHIFT(p0, 45, 31));
		output_buffers[ch][out_idx] = asrc_sat_s16(Q_SHIFT_RND(r0, 31, 15));
	}
}

void asrc_fir_filter32(struct asrc_farrow *src_obj, int32_t **output_buffers,
		       int index_output_frame)
{
	const int32_t *filter = src_obj->impulse_response;
	const int len = src_obj->filter_length;
	const int wpos = src_obj->buffer_write_position;
	const int nch = src_obj->num_channels;
	int out_idx;
	int ch = 0;

	if (src_obj->output_format == ASRC_IOF_INTERLEAVED)
		out_idx = nch * index_output_frame;
	else
		out_idx = index_output_frame;

	for (; ch + 2 <= nch; ch += 2) {
		const int32_t *b0 = &src_obj->ring_buffers32[ch][wpos];
		const int32_t *b1 = &src_obj->ring_buffers32[ch + 1][wpos];
		int64_t p0 = 0;
		int64_t p1 = 0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			int32_t f;

			f = filter[n] >> 8;
			p0 = asrc_mac(p0, b0[n], f);
			p1 = asrc_mac(p1, b1[n], f);

			f = filter[n + 1] >> 8;
			p0 = asrc_mac(p0, b0[n + 1], f);
			p1 = asrc_mac(p1, b1[n + 1], f);

			f = filter[n + 2] >> 8;
			p0 = asrc_mac(p0, b0[n + 2], f);
			p1 = asrc_mac(p1, b1[n + 2], f);

			f = filter[n + 3] >> 8;
			p0 = asrc_mac(p0, b0[n + 3], f);
			p1 = asrc_mac(p1, b1[n + 3], f);
		}
		for (; n < len; n++) {
			int32_t f = filter[n] >> 8;

			p0 = asrc_mac(p0, b0[n], f);
			p1 = asrc_mac(p1, b1[n], f);
		}

		output_buffers[ch][out_idx] = asrc_sat_s32(Q_SHIFT(p0, 53, 31));
		output_buffers[ch + 1][out_idx] = asrc_sat_s32(Q_SHIFT(p1, 53, 31));
	}

	if (ch < nch) {
		const int32_t *b0 = &src_obj->ring_buffers32[ch][wpos];
		int64_t p0 = 0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			p0 = asrc_mac(p0, b0[n], filter[n] >> 8);
			p0 = asrc_mac(p0, b0[n + 1], filter[n + 1] >> 8);
			p0 = asrc_mac(p0, b0[n + 2], filter[n + 2] >> 8);
			p0 = asrc_mac(p0, b0[n + 3], filter[n + 3] >> 8);
		}
		for (; n < len; n++)
			p0 = asrc_mac(p0, b0[n], filter[n] >> 8);

		output_buffers[ch][out_idx] = asrc_sat_s32(Q_SHIFT(p0, 53, 31));
	}
}

static __always_inline void asrc_calc_ir_scalar(struct asrc_farrow *src_obj, const int order)
{
	const int32_t *filter_p = src_obj->polyphase_filters;
	int32_t *result_p = src_obj->impulse_response;
	const int32_t time = asrc_calc_time_q31(src_obj->time_value);
	const int index_limit = src_obj->filter_length >> 1;

	for (int idx = 0; idx < index_limit; idx++) {
		int32_t al = filter_p[0];
		int32_t ah = filter_p[1];

		al = filter_p[2] + asrc_q31_mul_rnd(al, time);
		ah = filter_p[3] + asrc_q31_mul_rnd(ah, time);
		al = filter_p[4] + asrc_q31_mul_rnd(al, time);
		ah = filter_p[5] + asrc_q31_mul_rnd(ah, time);
		al = filter_p[6] + asrc_q31_mul_rnd(al, time);
		ah = filter_p[7] + asrc_q31_mul_rnd(ah, time);
		if (order >= 5) {
			al = filter_p[8] + asrc_q31_mul_rnd(al, time);
			ah = filter_p[9] + asrc_q31_mul_rnd(ah, time);
		}
		if (order >= 6) {
			al = filter_p[10] + asrc_q31_mul_rnd(al, time);
			ah = filter_p[11] + asrc_q31_mul_rnd(ah, time);
		}
		if (order >= 7) {
			al = filter_p[12] + asrc_q31_mul_rnd(al, time);
			ah = filter_p[13] + asrc_q31_mul_rnd(ah, time);
		}
		filter_p += 2 * order;
		*result_p++ = al;
		*result_p++ = ah;
	}
}

#endif /* ASRC_ARM_NEON */

void asrc_calc_impulse_response_n4(struct asrc_farrow *src_obj)
{
#if defined(ASRC_ARM_NEON)
	asrc_calc_ir_neon(src_obj, 4);
#else
	asrc_calc_ir_scalar(src_obj, 4);
#endif
}

void asrc_calc_impulse_response_n5(struct asrc_farrow *src_obj)
{
#if defined(ASRC_ARM_NEON)
	asrc_calc_ir_neon(src_obj, 5);
#else
	asrc_calc_ir_scalar(src_obj, 5);
#endif
}

void asrc_calc_impulse_response_n6(struct asrc_farrow *src_obj)
{
#if defined(ASRC_ARM_NEON)
	asrc_calc_ir_neon(src_obj, 6);
#else
	asrc_calc_ir_scalar(src_obj, 6);
#endif
}

void asrc_calc_impulse_response_n7(struct asrc_farrow *src_obj)
{
#if defined(ASRC_ARM_NEON)
	asrc_calc_ir_neon(src_obj, 7);
#else
	asrc_calc_ir_scalar(src_obj, 7);
#endif
}

#endif /* SOF_USE_ARM_SIMD(ASRC) */
