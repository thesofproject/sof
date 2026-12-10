// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/audio/mfcc/mfcc_comp.h>

#ifdef MFCC_ARM

#include <sof/common.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define MFCC_ARM_NEON 1
#endif

static __always_inline void mfcc_copy_s16(int16_t *dst, const int16_t *src, int n)
{
#if defined(MFCC_ARM_NEON)
	int i = 0;

	for (; i + 32 <= n; i += 32) {
		int16x8_t v0 = vld1q_s16(src + i);
		int16x8_t v1 = vld1q_s16(src + i + 8);
		int16x8_t v2 = vld1q_s16(src + i + 16);
		int16x8_t v3 = vld1q_s16(src + i + 24);

		vst1q_s16(dst + i, v0);
		vst1q_s16(dst + i + 8, v1);
		vst1q_s16(dst + i + 16, v2);
		vst1q_s16(dst + i + 24, v3);
	}
	for (; i + 8 <= n; i += 8)
		vst1q_s16(dst + i, vld1q_s16(src + i));
	for (; i < n; i++)
		dst[i] = src[i];
#else
	memcpy(dst, src, (size_t)n * sizeof(int16_t));
#endif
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

#if defined(MFCC_ARM_NEON)
	{
		int32x4_t vs = vdupq_n_s32(s);

		for (; j + 4 <= fft_size; j += 4) {
			int32x4x2_t vf = vld2q_s32(&buf[j].real);
			int32x4_t vw = vmovl_s16(vld1_s16(&win[j]));
			int32x4_t prod = vmulq_s32(vf.val[0], vw);

			vf.val[0] = vshlq_s32(prod, vs);
			vst2q_s32(&buf[j].real, vf);
		}
	}
#else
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
#endif
	for (; j < fft_size; j++) {
		uint32_t p = (uint32_t)buf[j].real * (uint32_t)(int32_t)win[j];

		buf[j].real = (int32_t)(p << s);
	}
}

#endif /* MFCC_ARM */
