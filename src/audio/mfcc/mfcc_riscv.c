// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/mfcc/mfcc_comp.h>

#ifdef MFCC_RISCV

#include <sof/common.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define MFCC_ESP32P4_PIE 1
#endif

#if defined(MFCC_ESP32P4_PIE)
static __always_inline void mfcc_pie_copy_32b(void *dst, const void *src, int blocks)
{
	register const void *src_a0 asm("a0") = src;
	register void *dst_a1 asm("a1") = dst;

	while (blocks--) {
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VLD_128_IP_Q1_A0();
		ESP_PIE_VST_128_IP_Q0_A1();
		ESP_PIE_VST_128_IP_Q1_A1();
	}
}
#endif

static __always_inline void mfcc_copy_s16(int16_t *dst, const int16_t *src, int n)
{
#if defined(MFCC_ESP32P4_PIE)
	if (n >= 16 && ((((uintptr_t)dst | (uintptr_t)src) & 0xfU) == 0)) {
		int blocks = n >> 4;
		int done = blocks << 4;

		mfcc_pie_copy_32b(dst, src, blocks);
		dst += done;
		src += done;
		n -= done;
	}
#endif
	if (n > 0)
		memcpy(dst, src, (size_t)n * sizeof(int16_t));
}

void mfcc_fill_prev_samples(struct mfcc_buffer *buf, int16_t *prev_data,
			    int prev_data_length)
{
	int16_t *r = buf->r_ptr;
	int16_t *p = prev_data;
	int copied;
	int nmax;
	int n;

	for (copied = 0; copied < prev_data_length; copied += n) {
		nmax = prev_data_length - copied;
		n = mfcc_buffer_samples_without_wrap(buf, r);
		n = MIN(n, nmax);
		mfcc_copy_s16(p, r, n);
		p += n;
		r += n;
		r = mfcc_buffer_wrap(buf, r);
	}

	buf->s_avail -= copied;
	buf->s_free += copied;
	buf->r_ptr = r;
}

void mfcc_apply_window(struct mfcc_state *state, int input_shift)
{
	struct mfcc_fft *fft = &state->fft;
	struct icomplex32 *buf = &fft->fft_buf[fft->fft_fill_start_idx];
	const int16_t *win = state->window;
	int fft_size = fft->fft_size;
	int s = input_shift + 1;
	int j = 0;

	for (; j + 4 <= fft_size; j += 4) {
		uint32_t p0 = (uint32_t)buf[j].real * (uint32_t)(int32_t)win[j];
		uint32_t p1 = (uint32_t)buf[j + 1].real * (uint32_t)(int32_t)win[j + 1];
		uint32_t p2 = (uint32_t)buf[j + 2].real * (uint32_t)(int32_t)win[j + 2];
		uint32_t p3 = (uint32_t)buf[j + 3].real * (uint32_t)(int32_t)win[j + 3];

		buf[j].real = (int32_t)(p0 << s);
		buf[j + 1].real = (int32_t)(p1 << s);
		buf[j + 2].real = (int32_t)(p2 << s);
		buf[j + 3].real = (int32_t)(p3 << s);
	}
	for (; j < fft_size; j++) {
		uint32_t p = (uint32_t)buf[j].real * (uint32_t)(int32_t)win[j];

		buf[j].real = (int32_t)(p << s);
	}
}

#endif /* MFCC_RISCV */
