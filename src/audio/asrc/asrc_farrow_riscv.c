// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/common.h>

#if SOF_USE_RISCV_SIMD(ASRC)

#include "asrc_farrow.h"
#include <sof/audio/format.h>

LOG_MODULE_DECLARE(asrc, CONFIG_SOF_LOG_LEVEL);

static __always_inline int32_t asrc_riscv_sat_s32(int64_t val)
{
	int32_t lo = (int32_t)val;

	if (__builtin_expect((int32_t)(val >> 32) == (lo >> 31), 1))
		return lo;
	return val > INT32_MAX ? INT32_MAX : INT32_MIN;
}

static __always_inline int16_t asrc_riscv_sat_s16(int32_t val)
{
	if (__builtin_expect((uint32_t)(val + 32768) <= 65535U, 1))
		return (int16_t)val;
	return val > 32767 ? 32767 : -32768;
}

static __always_inline int32_t asrc_calc_time_q31(uint32_t time_value)
{
	uint64_t shifted = (uint64_t)time_value << 4;

	return shifted > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)shifted;
}

/*
 * Because time is non-negative (0 <= time <= INT32_MAX),
 * ((int64_t)a * time + 2^30) >> 31 never overflows int32_t and is bit-exact
 * with q_multsr_sat_32x32(a, time, 31) without saturation branches.
 */
static __always_inline int32_t asrc_riscv_q31_mul_rnd(int32_t a, int32_t time)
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

	/* Process channel pairs to share impulse_response loads */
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
			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;

			f = filter[n + 1];
			p0 += (int64_t)b0[n + 1] * f;
			p1 += (int64_t)b1[n + 1] * f;

			f = filter[n + 2];
			p0 += (int64_t)b0[n + 2] * f;
			p1 += (int64_t)b1[n + 2] * f;

			f = filter[n + 3];
			p0 += (int64_t)b0[n + 3] * f;
			p1 += (int64_t)b1[n + 3] * f;
		}
		for (; n < len; n++) {
			int32_t f = filter[n];

			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;
		}

		r0 = asrc_riscv_sat_s32(Q_SHIFT(p0, 45, 31));
		r1 = asrc_riscv_sat_s32(Q_SHIFT(p1, 45, 31));
		output_buffers[ch][out_idx] = asrc_riscv_sat_s16(Q_SHIFT_RND(r0, 31, 15));
		output_buffers[ch + 1][out_idx] = asrc_riscv_sat_s16(Q_SHIFT_RND(r1, 31, 15));
	}

	if (ch < nch) {
		const int16_t *b0 = &src_obj->ring_buffers16[ch][wpos];
		int64_t p0 = 0;
		int32_t r0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			p0 += (int64_t)b0[n] * filter[n];
			p0 += (int64_t)b0[n + 1] * filter[n + 1];
			p0 += (int64_t)b0[n + 2] * filter[n + 2];
			p0 += (int64_t)b0[n + 3] * filter[n + 3];
		}
		for (; n < len; n++)
			p0 += (int64_t)b0[n] * filter[n];

		r0 = asrc_riscv_sat_s32(Q_SHIFT(p0, 45, 31));
		output_buffers[ch][out_idx] = asrc_riscv_sat_s16(Q_SHIFT_RND(r0, 31, 15));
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
			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;

			f = filter[n + 1] >> 8;
			p0 += (int64_t)b0[n + 1] * f;
			p1 += (int64_t)b1[n + 1] * f;

			f = filter[n + 2] >> 8;
			p0 += (int64_t)b0[n + 2] * f;
			p1 += (int64_t)b1[n + 2] * f;

			f = filter[n + 3] >> 8;
			p0 += (int64_t)b0[n + 3] * f;
			p1 += (int64_t)b1[n + 3] * f;
		}
		for (; n < len; n++) {
			int32_t f = filter[n] >> 8;

			p0 += (int64_t)b0[n] * f;
			p1 += (int64_t)b1[n] * f;
		}

		output_buffers[ch][out_idx] = asrc_riscv_sat_s32(Q_SHIFT(p0, 53, 31));
		output_buffers[ch + 1][out_idx] = asrc_riscv_sat_s32(Q_SHIFT(p1, 53, 31));
	}

	if (ch < nch) {
		const int32_t *b0 = &src_obj->ring_buffers32[ch][wpos];
		int64_t p0 = 0;
		int n = 0;

		for (; n + 4 <= len; n += 4) {
			p0 += (int64_t)b0[n] * (filter[n] >> 8);
			p0 += (int64_t)b0[n + 1] * (filter[n + 1] >> 8);
			p0 += (int64_t)b0[n + 2] * (filter[n + 2] >> 8);
			p0 += (int64_t)b0[n + 3] * (filter[n + 3] >> 8);
		}
		for (; n < len; n++)
			p0 += (int64_t)b0[n] * (filter[n] >> 8);

		output_buffers[ch][out_idx] = asrc_riscv_sat_s32(Q_SHIFT(p0, 53, 31));
	}
}

static __always_inline void asrc_calc_ir_riscv(struct asrc_farrow *src_obj, const int order)
{
	const int32_t *filter_p = src_obj->polyphase_filters;
	int32_t *result_p = src_obj->impulse_response;
	const int32_t time = asrc_calc_time_q31(src_obj->time_value);
	const int index_limit = src_obj->filter_length >> 1;

	for (int idx = 0; idx < index_limit; idx++) {
		int32_t al = filter_p[0];
		int32_t ah = filter_p[1];

		al = filter_p[2] + asrc_riscv_q31_mul_rnd(al, time);
		ah = filter_p[3] + asrc_riscv_q31_mul_rnd(ah, time);
		al = filter_p[4] + asrc_riscv_q31_mul_rnd(al, time);
		ah = filter_p[5] + asrc_riscv_q31_mul_rnd(ah, time);
		al = filter_p[6] + asrc_riscv_q31_mul_rnd(al, time);
		ah = filter_p[7] + asrc_riscv_q31_mul_rnd(ah, time);
		if (order >= 5) {
			al = filter_p[8] + asrc_riscv_q31_mul_rnd(al, time);
			ah = filter_p[9] + asrc_riscv_q31_mul_rnd(ah, time);
		}
		if (order >= 6) {
			al = filter_p[10] + asrc_riscv_q31_mul_rnd(al, time);
			ah = filter_p[11] + asrc_riscv_q31_mul_rnd(ah, time);
		}
		if (order >= 7) {
			al = filter_p[12] + asrc_riscv_q31_mul_rnd(al, time);
			ah = filter_p[13] + asrc_riscv_q31_mul_rnd(ah, time);
		}
		filter_p += 2 * order;
		*result_p++ = al;
		*result_p++ = ah;
	}
}

void asrc_calc_impulse_response_n4(struct asrc_farrow *src_obj)
{
	asrc_calc_ir_riscv(src_obj, 4);
}

void asrc_calc_impulse_response_n5(struct asrc_farrow *src_obj)
{
	asrc_calc_ir_riscv(src_obj, 5);
}

void asrc_calc_impulse_response_n6(struct asrc_farrow *src_obj)
{
	asrc_calc_ir_riscv(src_obj, 6);
}

void asrc_calc_impulse_response_n7(struct asrc_farrow *src_obj)
{
	asrc_calc_ir_riscv(src_obj, 7);
}

#endif /* SOF_USE_RISCV_SIMD(ASRC) */
