// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <sof/common.h>
#include <sof/audio/mfcc/mfcc_comp.h>
#include "stft_process.h"
#include "ref_kernels.h"
#include <limits.h>
#include <stdint.h>
#include <string.h>

#define MAX_STFT_SIZE		256
#define MAX_STFT_OBUF		512
#define MAX_MFCC_BUF		512
#define MAX_MFCC_FFT		320

static struct stft_process_state stft_ref;
static struct stft_process_state stft_opt;
static struct icomplex32 stft_fft_ref[MAX_STFT_SIZE];
static struct icomplex32 stft_fft_opt[MAX_STFT_SIZE];
static int32_t stft_win[MAX_STFT_SIZE];
static int32_t stft_obuf_ref[MAX_STFT_OBUF];
static int32_t stft_obuf_opt[MAX_STFT_OBUF];

static struct mfcc_state mfcc_ref;
static struct mfcc_state mfcc_opt;
static struct icomplex32 mfcc_fft_ref[MAX_MFCC_FFT];
static struct icomplex32 mfcc_fft_opt[MAX_MFCC_FFT];
static int16_t mfcc_win[MAX_MFCC_FFT];
static int16_t mfcc_ring_ref[MAX_MFCC_BUF] __aligned(16);
static int16_t mfcc_ring_opt[MAX_MFCC_BUF] __aligned(16);
static int16_t mfcc_prev_ref[MAX_MFCC_BUF] __aligned(16);
static int16_t mfcc_prev_opt[MAX_MFCC_BUF] __aligned(16);

static uint32_t prng_state = 0x2468ace0U;

static uint32_t next_u32(void)
{
	uint32_t x = prng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	prng_state = x;
	return x;
}

ZTEST(audio_spectral_simd, test_simd_backend_selected)
{
#if defined(CONFIG_ARM) || defined(CONFIG_ARM64)
	zassert_true(SOF_USE_ARM_SIMD(COMP_STFT_PROCESS),
		     "Expected COMP_STFT_PROCESS_ARM_SIMD on ARM/ARM64");
#ifndef MFCC_ARM
	zassert_unreachable("Expected MFCC_ARM on ARM/ARM64");
#endif
#elif defined(CONFIG_RISCV)
	zassert_true(SOF_USE_RISCV_SIMD(COMP_STFT_PROCESS),
		     "Expected COMP_STFT_PROCESS_RISCV_SIMD on RISC-V");
#ifndef MFCC_RISCV
	zassert_unreachable("Expected MFCC_RISCV on RISC-V");
#endif
#endif
	zassert_true(true, "Backend selection verified");
}

static void verify_stft_window_case(int fft_size, bool extreme)
{
	int i;

	memset(&stft_ref, 0, sizeof(stft_ref));
	memset(&stft_opt, 0, sizeof(stft_opt));

	for (i = 0; i < fft_size; i++) {
		if (extreme) {
			static const int32_t vals[6] = {
				INT32_MIN, INT32_MAX, 0, -1, 1, -1073741824
			};

			stft_fft_ref[i].real = vals[i % 6];
			stft_fft_ref[i].imag = vals[(i + 1) % 6];
			stft_win[i] = vals[(i / 6) % 6];
		} else {
			stft_fft_ref[i].real = (int32_t)next_u32();
			stft_fft_ref[i].imag = (int32_t)next_u32();
			stft_win[i] = (int32_t)next_u32();
		}
	}
	/* Force explicit INT32_MIN * INT32_MIN saturation corner at index 0 */
	if (extreme && fft_size >= 4) {
		stft_fft_ref[0].real = INT32_MIN;
		stft_win[0] = INT32_MIN;
		stft_fft_ref[1].real = INT32_MIN;
		stft_win[1] = INT32_MAX;
		stft_fft_ref[2].real = INT32_MAX;
		stft_win[2] = INT32_MAX;
		stft_fft_ref[3].real = INT32_MAX;
		stft_win[3] = INT32_MIN;
	}
	memcpy(stft_fft_opt, stft_fft_ref, (size_t)fft_size * sizeof(struct icomplex32));

	stft_ref.fft.fft_buf = stft_fft_ref;
	stft_ref.fft.fft_size = fft_size;
	stft_ref.window = stft_win;

	stft_opt.fft.fft_buf = stft_fft_opt;
	stft_opt.fft.fft_size = fft_size;
	stft_opt.window = stft_win;

	ref_stft_process_apply_window(&stft_ref);
	stft_process_apply_window(&stft_opt);

	for (i = 0; i < fft_size; i++) {
		zassert_equal(stft_fft_opt[i].real, stft_fft_ref[i].real,
			      "stft window real mismatch size=%d ext=%d idx=%d",
			      fft_size, extreme, i);
		zassert_equal(stft_fft_opt[i].imag, stft_fft_ref[i].imag,
			      "stft window imag modified size=%d ext=%d idx=%d",
			      fft_size, extreme, i);
	}
}

ZTEST(audio_spectral_simd, test_stft_apply_window_bit_exact)
{
	static const int sizes[] = { 1, 3, 4, 13, 17, 64, 256 };
	size_t s;

	prng_state = 0x13579bdfU;
	for (s = 0; s < ARRAY_SIZE(sizes); s++) {
		verify_stft_window_case(sizes[s], false);
		verify_stft_window_case(sizes[s], true);
	}
}

static void verify_stft_ola_case(int fft_size, int hop, int obuf_len, int start_off,
				 int32_t gain, bool extreme)
{
	int i;

	memset(&stft_ref, 0, sizeof(stft_ref));
	memset(&stft_opt, 0, sizeof(stft_opt));

	for (i = 0; i < fft_size; i++) {
		if (extreme) {
			static const int32_t vals[5] = {
				INT32_MIN, INT32_MAX, 0, -1, 1
			};

			stft_fft_ref[i].real = vals[i % 5];
			stft_fft_ref[i].imag = vals[(i + 2) % 5];
		} else {
			stft_fft_ref[i].real = (int32_t)next_u32();
			stft_fft_ref[i].imag = (int32_t)next_u32();
		}
	}
	for (i = 0; i < obuf_len; i++) {
		if (extreme)
			stft_obuf_ref[i] = (i & 1) ? INT32_MAX - 5 : INT32_MIN + 5;
		else
			stft_obuf_ref[i] = (int32_t)next_u32();
	}
	memcpy(stft_fft_opt, stft_fft_ref, (size_t)fft_size * sizeof(struct icomplex32));
	memcpy(stft_obuf_opt, stft_obuf_ref, (size_t)obuf_len * sizeof(int32_t));

	stft_ref.fft.fft_buf = stft_fft_ref;
	stft_ref.fft.fft_size = fft_size;
	stft_ref.fft.fft_hop_size = hop;
	stft_ref.gain_comp = gain;
	stft_ref.obuf[0].addr = stft_obuf_ref;
	stft_ref.obuf[0].end_addr = stft_obuf_ref + obuf_len;
	stft_ref.obuf[0].w_ptr = stft_obuf_ref + start_off;
	stft_ref.obuf[0].s_length = obuf_len;
	stft_ref.obuf[0].s_avail = 10;
	stft_ref.obuf[0].s_free = obuf_len - 10;

	stft_opt.fft.fft_buf = stft_fft_opt;
	stft_opt.fft.fft_size = fft_size;
	stft_opt.fft.fft_hop_size = hop;
	stft_opt.gain_comp = gain;
	stft_opt.obuf[0].addr = stft_obuf_opt;
	stft_opt.obuf[0].end_addr = stft_obuf_opt + obuf_len;
	stft_opt.obuf[0].w_ptr = stft_obuf_opt + start_off;
	stft_opt.obuf[0].s_length = obuf_len;
	stft_opt.obuf[0].s_avail = 10;
	stft_opt.obuf[0].s_free = obuf_len - 10;

	ref_stft_process_overlap_add_ifft_buffer(&stft_ref, 0);
	stft_process_overlap_add_ifft_buffer(&stft_opt, 0);

	zassert_equal(stft_opt.obuf[0].w_ptr - stft_obuf_opt,
		      stft_ref.obuf[0].w_ptr - stft_obuf_ref,
		      "stft ola w_ptr mismatch");
	zassert_equal(stft_opt.obuf[0].s_avail, stft_ref.obuf[0].s_avail,
		      "stft ola s_avail mismatch");
	zassert_equal(stft_opt.obuf[0].s_free, stft_ref.obuf[0].s_free,
		      "stft ola s_free mismatch");

	for (i = 0; i < obuf_len; i++) {
		zassert_equal(stft_obuf_opt[i], stft_obuf_ref[i],
			      "stft ola mismatch size=%d off=%d gain=%d idx=%d",
			      fft_size, start_off, gain, i);
	}
}

ZTEST(audio_spectral_simd, test_stft_overlap_add_bit_exact)
{
	static const int32_t gains[] = {
		1073741824, -1073741824, INT32_MAX, INT32_MIN, 0, 123456789
	};
	static const int offsets[] = { 0, 1, 17, 250, 253, 255 };
	size_t g, o;

	prng_state = 0x24681357U;
	for (g = 0; g < ARRAY_SIZE(gains); g++) {
		for (o = 0; o < ARRAY_SIZE(offsets); o++) {
			verify_stft_ola_case(64, 16, 256, offsets[o], gains[g], false);
			verify_stft_ola_case(17, 7, 256, offsets[o], gains[g], true);
		}
	}
	verify_stft_ola_case(256, 64, 512, 400, 1500000000, false);
}

static void verify_mfcc_prev_case(int ring_len, int r_off, int dst_off, int copy_len)
{
	struct mfcc_buffer bref = { 0 };
	struct mfcc_buffer bopt = { 0 };
	int i;

	for (i = 0; i < ring_len; i++)
		mfcc_ring_ref[i] = (int16_t)next_u32();
	memcpy(mfcc_ring_opt, mfcc_ring_ref, (size_t)ring_len * sizeof(int16_t));
	memset(mfcc_prev_ref, 0x5a, sizeof(mfcc_prev_ref));
	memset(mfcc_prev_opt, 0x5a, sizeof(mfcc_prev_opt));

	bref.addr = mfcc_ring_ref;
	bref.end_addr = mfcc_ring_ref + ring_len;
	bref.r_ptr = mfcc_ring_ref + r_off;
	bref.s_length = ring_len;
	bref.s_avail = ring_len;
	bref.s_free = 0;

	bopt.addr = mfcc_ring_opt;
	bopt.end_addr = mfcc_ring_opt + ring_len;
	bopt.r_ptr = mfcc_ring_opt + r_off;
	bopt.s_length = ring_len;
	bopt.s_avail = ring_len;
	bopt.s_free = 0;

	ref_mfcc_fill_prev_samples(&bref, mfcc_prev_ref + dst_off, copy_len);
	mfcc_fill_prev_samples(&bopt, mfcc_prev_opt + dst_off, copy_len);

	zassert_equal(bopt.r_ptr - mfcc_ring_opt, bref.r_ptr - mfcc_ring_ref,
		      "mfcc prev r_ptr mismatch");
	zassert_equal(bopt.s_avail, bref.s_avail, "mfcc prev s_avail mismatch");
	zassert_equal(bopt.s_free, bref.s_free, "mfcc prev s_free mismatch");
	zassert_mem_equal(mfcc_prev_opt, mfcc_prev_ref, sizeof(mfcc_prev_ref),
			  "mfcc prev data mismatch r_off=%d dst_off=%d len=%d",
			  r_off, dst_off, copy_len);
}

ZTEST(audio_spectral_simd, test_mfcc_fill_prev_samples_bit_exact)
{
	static const int r_offs[] = { 0, 1, 8, 256 - 1, 256 - 7, 256 - 16, 256 - 33 };
	static const int dst_offs[] = { 0, 1, 3, 8 };
	static const int lens[] = { 0, 1, 7, 15, 16, 33, 128, 240 };
	size_t r, d, l;

	prng_state = 0xdeadbeefU;
	for (r = 0; r < ARRAY_SIZE(r_offs); r++) {
		for (d = 0; d < ARRAY_SIZE(dst_offs); d++) {
			for (l = 0; l < ARRAY_SIZE(lens); l++)
				verify_mfcc_prev_case(256, r_offs[r], dst_offs[d], lens[l]);
		}
	}
}

static void verify_mfcc_window_case(int start_idx, int fft_size, int input_shift)
{
	int i;

	memset(&mfcc_ref, 0, sizeof(mfcc_ref));
	memset(&mfcc_opt, 0, sizeof(mfcc_opt));

	for (i = 0; i < MAX_MFCC_FFT; i++) {
		mfcc_fft_ref[i].real = (int16_t)next_u32();
		mfcc_fft_ref[i].imag = (int32_t)next_u32();
		mfcc_win[i] = (int16_t)next_u32();
	}
	/* Boundary Q1.15 values */
	if (fft_size >= 4) {
		mfcc_fft_ref[start_idx].real = INT16_MIN;
		mfcc_win[0] = INT16_MIN;
		mfcc_fft_ref[start_idx + 1].real = INT16_MAX;
		mfcc_win[1] = INT16_MAX;
		mfcc_fft_ref[start_idx + 2].real = INT16_MIN;
		mfcc_win[2] = INT16_MAX;
		mfcc_fft_ref[start_idx + 3].real = 0;
		mfcc_win[3] = INT16_MIN;
	}
	memcpy(mfcc_fft_opt, mfcc_fft_ref, sizeof(mfcc_fft_ref));

	mfcc_ref.fft.fft_buf = mfcc_fft_ref;
	mfcc_ref.fft.fft_fill_start_idx = start_idx;
	mfcc_ref.fft.fft_size = fft_size;
	mfcc_ref.window = mfcc_win;

	mfcc_opt.fft.fft_buf = mfcc_fft_opt;
	mfcc_opt.fft.fft_fill_start_idx = start_idx;
	mfcc_opt.fft.fft_size = fft_size;
	mfcc_opt.window = mfcc_win;

	ref_mfcc_apply_window(&mfcc_ref, input_shift);
	mfcc_apply_window(&mfcc_opt, input_shift);

	for (i = 0; i < MAX_MFCC_FFT; i++) {
		zassert_equal(mfcc_fft_opt[i].real, mfcc_fft_ref[i].real,
			      "mfcc win real mismatch start=%d size=%d shift=%d idx=%d",
			      start_idx, fft_size, input_shift, i);
		zassert_equal(mfcc_fft_opt[i].imag, mfcc_fft_ref[i].imag,
			      "mfcc win imag modified start=%d size=%d shift=%d idx=%d",
			      start_idx, fft_size, input_shift, i);
	}
}

ZTEST(audio_spectral_simd, test_mfcc_apply_window_bit_exact)
{
	static const int starts[] = { 0, 1, 7, 16 };
	static const int sizes[] = { 1, 5, 16, 64, 256 };
	static const int shifts[] = { 0, 1, 2, 4 };
	size_t st, sz, sh;

	prng_state = 0xcafebabeU;
	for (st = 0; st < ARRAY_SIZE(starts); st++) {
		for (sz = 0; sz < ARRAY_SIZE(sizes); sz++) {
			for (sh = 0; sh < ARRAY_SIZE(shifts); sh++)
				verify_mfcc_window_case(starts[st], sizes[sz], shifts[sh]);
		}
	}
}

ZTEST_SUITE(audio_spectral_simd, NULL, NULL, NULL, NULL, NULL);
