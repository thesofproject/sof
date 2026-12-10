// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <stdint.h>
#include <string.h>

#include "asrc_farrow.h"
#include "ref_kernel.h"

LOG_MODULE_REGISTER(asrc, CONFIG_SOF_LOG_LEVEL);

#define MAX_CH		4
#define MAX_RING	160
#define MAX_OUT_FRAMES	8
#define MAX_POLY_WORDS	(ASRC_MAX_FILTER_LENGTH * 7)

static uint32_t lcg_state = 0x31415926U;

static uint32_t next_rand32(void)
{
	lcg_state = lcg_state * 1664525U + 1013904223U;
	return lcg_state;
}

static void run_fir16_case(int nch, int flen, int wpos, enum asrc_io_format fmt, bool sat_stress)
{
	static int16_t ring_mem[MAX_CH][MAX_RING];
	static int32_t ir_buf[ASRC_MAX_FILTER_LENGTH];
	static int16_t out_ref_mem[MAX_CH][MAX_OUT_FRAMES * MAX_CH];
	static int16_t out_simd_mem[MAX_CH][MAX_OUT_FRAMES * MAX_CH];
	int16_t *ring_ptrs[MAX_CH];
	int16_t *out_ref_ptrs[MAX_CH];
	int16_t *out_simd_ptrs[MAX_CH];
	struct asrc_farrow obj;

	memset(&obj, 0, sizeof(obj));
	obj.num_channels = nch;
	obj.filter_length = flen;
	obj.buffer_write_position = wpos;
	obj.output_format = fmt;
	obj.impulse_response = ir_buf;
	obj.ring_buffers16 = ring_ptrs;

	for (int n = 0; n < flen; n++) {
		int32_t v = (int32_t)next_rand32();

		ir_buf[n] = sat_stress ? ((n & 1) ? 0x60000000 : -0x60000000) : (v >> 2);
	}

	for (int ch = 0; ch < nch; ch++) {
		ring_ptrs[ch] = ring_mem[ch];
		out_ref_ptrs[ch] = out_ref_mem[ch];
		out_simd_ptrs[ch] = out_simd_mem[ch];
		memset(out_ref_mem[ch], 0x5a, sizeof(out_ref_mem[ch]));
		memset(out_simd_mem[ch], 0x5a, sizeof(out_simd_mem[ch]));

		for (int k = 0; k < MAX_RING; k++) {
			int16_t s = (int16_t)(next_rand32() >> 16);

			if (sat_stress)
				s = (k & 1) ? INT16_MAX : INT16_MIN;
			else if (k == wpos)
				s = INT16_MIN;
			else if (k == wpos + 1)
				s = INT16_MAX;
			ring_mem[ch][k] = s;
		}
	}

	for (int frame = 0; frame < 4; frame++) {
		ref_asrc_fir_filter16(&obj, out_ref_ptrs, frame);
		asrc_fir_filter16(&obj, out_simd_ptrs, frame);
	}

	for (int ch = 0; ch < nch; ch++) {
		zassert_mem_equal(out_simd_mem[ch], out_ref_mem[ch], sizeof(out_ref_mem[ch]),
				  "fir16 mismatch nch=%d flen=%d wpos=%d fmt=%d",
				  nch, flen, wpos, fmt);
	}
}

static void run_fir32_case(int nch, int flen, int wpos, enum asrc_io_format fmt, bool sat_stress)
{
	static int32_t ring_mem[MAX_CH][MAX_RING];
	static int32_t ir_buf[ASRC_MAX_FILTER_LENGTH];
	static int32_t out_ref_mem[MAX_CH][MAX_OUT_FRAMES * MAX_CH];
	static int32_t out_simd_mem[MAX_CH][MAX_OUT_FRAMES * MAX_CH];
	int32_t *ring_ptrs[MAX_CH];
	int32_t *out_ref_ptrs[MAX_CH];
	int32_t *out_simd_ptrs[MAX_CH];
	struct asrc_farrow obj;

	memset(&obj, 0, sizeof(obj));
	obj.num_channels = nch;
	obj.filter_length = flen;
	obj.buffer_write_position = wpos;
	obj.output_format = fmt;
	obj.impulse_response = ir_buf;
	obj.ring_buffers32 = ring_ptrs;

	for (int n = 0; n < flen; n++) {
		int32_t v = (int32_t)next_rand32();

		ir_buf[n] = sat_stress ? ((n & 1) ? 0x60000000 : -0x60000000) : (v >> 2);
	}

	for (int ch = 0; ch < nch; ch++) {
		ring_ptrs[ch] = ring_mem[ch];
		out_ref_ptrs[ch] = out_ref_mem[ch];
		out_simd_ptrs[ch] = out_simd_mem[ch];
		memset(out_ref_mem[ch], 0x5a, sizeof(out_ref_mem[ch]));
		memset(out_simd_mem[ch], 0x5a, sizeof(out_simd_mem[ch]));

		for (int k = 0; k < MAX_RING; k++) {
			int32_t s = (int32_t)next_rand32();

			if (sat_stress)
				s = (k & 1) ? INT32_MAX : INT32_MIN;
			else if (k == wpos)
				s = INT32_MIN;
			else if (k == wpos + 1)
				s = INT32_MAX;
			ring_mem[ch][k] = s;
		}
	}

	for (int frame = 0; frame < 4; frame++) {
		ref_asrc_fir_filter32(&obj, out_ref_ptrs, frame);
		asrc_fir_filter32(&obj, out_simd_ptrs, frame);
	}

	for (int ch = 0; ch < nch; ch++) {
		zassert_mem_equal(out_simd_mem[ch], out_ref_mem[ch], sizeof(out_ref_mem[ch]),
				  "fir32 mismatch nch=%d flen=%d wpos=%d fmt=%d",
				  nch, flen, wpos, fmt);
	}
}

ZTEST(asrc_simd, test_asrc_fir16_bit_exact)
{
	static const int lens[] = { 2, 4, 6, 15, 16, 33, 64, 66 };
	static const int wpos_list[] = { 0, 1, 13 };

	for (int nch = 1; nch <= MAX_CH; nch++) {
		for (size_t li = 0; li < ARRAY_SIZE(lens); li++) {
			int wpos = wpos_list[li % ARRAY_SIZE(wpos_list)];

			run_fir16_case(nch, lens[li], wpos, ASRC_IOF_DEINTERLEAVED, false);
			run_fir16_case(nch, lens[li], wpos, ASRC_IOF_INTERLEAVED, false);
			run_fir16_case(nch, lens[li], wpos, ASRC_IOF_DEINTERLEAVED, true);
		}
	}
}

ZTEST(asrc_simd, test_asrc_fir32_bit_exact)
{
	static const int lens[] = { 2, 4, 6, 15, 16, 33, 64, 66 };
	static const int wpos_list[] = { 0, 1, 13 };

	for (int nch = 1; nch <= MAX_CH; nch++) {
		for (size_t li = 0; li < ARRAY_SIZE(lens); li++) {
			int wpos = wpos_list[li % ARRAY_SIZE(wpos_list)];

			run_fir32_case(nch, lens[li], wpos, ASRC_IOF_DEINTERLEAVED, false);
			run_fir32_case(nch, lens[li], wpos, ASRC_IOF_INTERLEAVED, false);
			run_fir32_case(nch, lens[li], wpos, ASRC_IOF_DEINTERLEAVED, true);
		}
	}
}

static void run_calc_ir_order(int order, int flen, uint32_t time_value)
{
	static int32_t poly[MAX_POLY_WORDS];
	static int32_t ir_ref[ASRC_MAX_FILTER_LENGTH];
	static int32_t ir_simd[ASRC_MAX_FILTER_LENGTH];
	struct asrc_farrow obj_ref;
	struct asrc_farrow obj_simd;
	int words = flen * order;

	for (int i = 0; i < words; i++) {
		int32_t v = (int32_t)next_rand32() >> 2;

		if (i == 0)
			v = INT32_MIN;
		else if (i == 1)
			v = INT32_MAX;
		else if (i == 2)
			v = 0x40000000;
		else if (i == 3)
			v = -0x40000000;
		poly[i] = v;
	}

	memset(ir_ref, 0x5a, sizeof(ir_ref));
	memset(ir_simd, 0x5a, sizeof(ir_simd));

	memset(&obj_ref, 0, sizeof(obj_ref));
	obj_ref.filter_length = flen;
	obj_ref.num_filters = order;
	obj_ref.polyphase_filters = poly;
	obj_ref.impulse_response = ir_ref;
	obj_ref.time_value = time_value;

	obj_simd = obj_ref;
	obj_simd.impulse_response = ir_simd;

	switch (order) {
	case 4:
		ref_asrc_calc_impulse_response_n4(&obj_ref);
		asrc_calc_impulse_response_n4(&obj_simd);
		break;
	case 5:
		ref_asrc_calc_impulse_response_n5(&obj_ref);
		asrc_calc_impulse_response_n5(&obj_simd);
		break;
	case 6:
		ref_asrc_calc_impulse_response_n6(&obj_ref);
		asrc_calc_impulse_response_n6(&obj_simd);
		break;
	case 7:
		ref_asrc_calc_impulse_response_n7(&obj_ref);
		asrc_calc_impulse_response_n7(&obj_simd);
		break;
	default:
		zassert_unreachable();
	}

	zassert_mem_equal(ir_simd, ir_ref, sizeof(ir_ref),
			  "calc_ir_n%d mismatch flen=%d time=0x%x",
			  order, flen, time_value);
}

ZTEST(asrc_simd, test_asrc_calc_ir_bit_exact)
{
	static const int lens[] = { 2, 4, 6, 8, 14, 32, 62, 64 };
	static const uint32_t times[] = {
		0x00000000U, 0x00000001U, 0x02345678U,
		0x04000000U, 0x07ffffffU, 0x08000000U, 0xffffffffU
	};

	for (int order = 4; order <= 7; order++) {
		for (size_t li = 0; li < ARRAY_SIZE(lens); li++) {
			for (size_t ti = 0; ti < ARRAY_SIZE(times); ti++)
				run_calc_ir_order(order, lens[li], times[ti]);
		}
	}
}

ZTEST_SUITE(asrc_simd, NULL, NULL, NULL, NULL, NULL);
