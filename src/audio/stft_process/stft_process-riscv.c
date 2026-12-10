// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/format.h>
#include <sof/common.h>
#include "stft_process.h"
#include <assert.h>
#include <stdint.h>

#if SOF_USE_RISCV_SIMD(COMP_STFT_PROCESS)

static __always_inline int32_t stft_q31_mul_rnd(int32_t a, int32_t b)
{
	return (int32_t)(((int64_t)a * b + (1LL << 30)) >> 31);
}

static __always_inline int32_t stft_q31_mul_rnd_sat(int32_t a, int32_t b)
{
	int32_t p = (int32_t)(((int64_t)a * b + (1LL << 30)) >> 31);

	/* Only INT32_MIN * INT32_MIN overflows Q1.31 to +2^31 (wraps to INT32_MIN) */
	return (int32_t)((uint32_t)p - (uint32_t)(p == INT32_MIN));
}

static __always_inline int32_t stft_adds32(int32_t a, int32_t b)
{
	int32_t sum = (int32_t)((uint32_t)a + (uint32_t)b);

	if (((sum ^ a) & (sum ^ b)) < 0)
		return (int32_t)(0x7fffffffU ^ (uint32_t)(a >> 31));
	return sum;
}

void stft_process_overlap_add_ifft_buffer(struct stft_process_state *state, int ch)
{
	struct stft_process_buffer *obuf = &state->obuf[ch];
	struct stft_process_fft *fft = &state->fft;
	const struct icomplex32 *fft_buf = fft->fft_buf;
	int32_t gain = state->gain_comp;
	int32_t *w = obuf->w_ptr;
	int samples_remain = fft->fft_size;
	int idx = 0;

	while (samples_remain) {
		int n = stft_process_buffer_samples_without_wrap(obuf, w);
		int i = 0;

		n = MIN(samples_remain, n);
		assert(n);

		for (; i + 4 <= n; i += 4) {
			int32_t s0 = stft_q31_mul_rnd(gain, fft_buf[idx].real);
			int32_t s1 = stft_q31_mul_rnd(gain, fft_buf[idx + 1].real);
			int32_t s2 = stft_q31_mul_rnd(gain, fft_buf[idx + 2].real);
			int32_t s3 = stft_q31_mul_rnd(gain, fft_buf[idx + 3].real);

			w[0] = stft_adds32(w[0], s0);
			w[1] = stft_adds32(w[1], s1);
			w[2] = stft_adds32(w[2], s2);
			w[3] = stft_adds32(w[3], s3);
			w += 4;
			idx += 4;
		}
		for (; i < n; i++) {
			int32_t sample = stft_q31_mul_rnd(gain, fft_buf[idx].real);

			*w = stft_adds32(*w, sample);
			w++;
			idx++;
		}
		w = stft_process_buffer_wrap(obuf, w);
		samples_remain -= n;
	}

	w = obuf->w_ptr + fft->fft_hop_size;
	obuf->w_ptr = stft_process_buffer_wrap(obuf, w);
	obuf->s_avail += fft->fft_hop_size;
	obuf->s_free -= fft->fft_hop_size;
}

void stft_process_apply_window(struct stft_process_state *state)
{
	struct stft_process_fft *fft = &state->fft;
	struct icomplex32 *fft_buf = fft->fft_buf;
	const int32_t *window = state->window;
	int fft_size = fft->fft_size;
	int j = 0;

	for (; j + 4 <= fft_size; j += 4) {
		fft_buf[j].real = stft_q31_mul_rnd_sat(fft_buf[j].real, window[j]);
		fft_buf[j + 1].real = stft_q31_mul_rnd_sat(fft_buf[j + 1].real, window[j + 1]);
		fft_buf[j + 2].real = stft_q31_mul_rnd_sat(fft_buf[j + 2].real, window[j + 2]);
		fft_buf[j + 3].real = stft_q31_mul_rnd_sat(fft_buf[j + 3].real, window[j + 3]);
	}
	for (; j < fft_size; j++)
		fft_buf[j].real = stft_q31_mul_rnd_sat(fft_buf[j].real, window[j]);
}

#endif /* SOF_USE_RISCV_SIMD(COMP_STFT_PROCESS) */
