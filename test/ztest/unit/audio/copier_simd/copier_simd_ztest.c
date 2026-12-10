// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/format.h>
#include <ipc/stream.h>
#include "copier.h"
#include "copier_gain.h"
#include "ref_kernel.h"

LOG_MODULE_REGISTER(copier, CONFIG_SOF_LOG_LEVEL);

static uint32_t lcg_state = 0x2468ace1U;

static uint32_t next_rand32(void)
{
	lcg_state = lcg_state * 1664525U + 1013904223U;
	return lcg_state;
}

static void init_stream_buf(struct comp_buffer *buf, void *mem, uint32_t size,
			    enum sof_ipc_frame fmt, uint16_t channels,
			    uint32_t rptr_off, uint32_t wptr_off)
{
	memset(buf, 0, sizeof(*buf));
	audio_stream_set_addr(&buf->stream, mem);
	audio_stream_set_end_addr(&buf->stream, (uint8_t *)mem + size);
	audio_stream_set_size(&buf->stream, size);
	audio_stream_set_avail(&buf->stream, size);
	audio_stream_set_free(&buf->stream, size);
	buf->stream.runtime_stream_params.frame_fmt = fmt;
	buf->stream.runtime_stream_params.valid_sample_fmt = fmt;
	buf->stream.runtime_stream_params.channels = channels;
	buf->stream.runtime_stream_params.rate = 48000;
	audio_stream_set_rptr(&buf->stream, (uint8_t *)mem + rptr_off);
	audio_stream_set_wptr(&buf->stream, (uint8_t *)mem + wptr_off);
}

static void fill_s32_pair(int32_t *a, int32_t *b, uint32_t count)
{
	for (uint32_t k = 0; k < count; k++) {
		int32_t v = (int32_t)next_rand32();

		if (k == 0)
			v = INT32_MIN;
		else if (k == 1)
			v = INT32_MAX;
		else if (k == 2)
			v = -1;
		else if (k == 3)
			v = -1024;
		a[k] = v;
		b[k] = v;
	}
}

static void fill_s16_pair(int16_t *a, int16_t *b, uint32_t count)
{
	for (uint32_t k = 0; k < count; k++) {
		int16_t v = (int16_t)(next_rand32() >> 16);

		if (k == 0)
			v = INT16_MIN;
		else if (k == 1)
			v = INT16_MAX;
		else if (k == 2)
			v = -1;
		a[k] = v;
		b[k] = v;
	}
}

static void run_attenuation_case(struct comp_dev *dev, enum sof_ipc_frame fmt,
				 uint16_t nch, uint32_t att, int frames)
{
	int32_t mem_ref[320];
	int32_t mem_simd[320];
	struct copier_data cd;
	struct comp_buffer buf_ref;
	struct comp_buffer buf_simd;
	uint32_t ring_samples = 72U * nch;
	uint32_t ring_bytes = ring_samples * sizeof(int32_t);
	uint32_t woff = (5U * nch) * sizeof(int32_t);

	memset(&cd, 0, sizeof(cd));
	cd.attenuation = att;
	fill_s32_pair(mem_ref, mem_simd, ring_samples);

	init_stream_buf(&buf_ref, mem_ref, ring_bytes, fmt, nch, 0, woff);
	init_stream_buf(&buf_simd, mem_simd, ring_bytes, fmt, nch, 0, woff);

	zassert_equal(ref_apply_attenuation(dev, &cd, &buf_ref, frames), 0);
	zassert_equal(apply_attenuation(dev, &cd, &buf_simd, frames), 0);
	zassert_mem_equal(mem_simd, mem_ref, ring_bytes,
			  "att mismatch fmt=%d ch=%u att=%u f=%d",
			  fmt, nch, att, frames);

	/* Regression check: negative samples remain negative under arithmetic right shift */
	if (att > 0 && frames >= 5) {
		zassert_true(mem_simd[0] < 0, "sign bit lost on INT32_MIN");
		zassert_equal(mem_simd[2], -1, "-1 arithmetic shift must be -1");
	}
}

ZTEST(copier_simd, test_attenuation_bit_exact)
{
	static const uint32_t atts[] = { 0, 1, 2, 7, 15, 23, 31 };
	static const uint16_t chs[] = { 1, 2, 3, 4 };
	static const int frame_cnts[] = { 1, 3, 7, 15, 16, 33, 64 };
	static const enum sof_ipc_frame fmts[] = {
		SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE
	};
	int32_t mem_s16[64];
	struct comp_dev dev;
	struct copier_data cd;
	struct comp_buffer buf_s16;

	memset(&dev, 0, sizeof(dev));
	memset(&cd, 0, sizeof(cd));

	/* Verify S16_LE rejection */
	cd.attenuation = 3;
	init_stream_buf(&buf_s16, mem_s16, 256, SOF_IPC_FRAME_S16_LE, 2, 0, 64);
	zassert_equal(apply_attenuation(&dev, &cd, &buf_s16, 8), -EINVAL);

	for (size_t fi = 0; fi < ARRAY_SIZE(fmts); fi++) {
		for (size_t ci = 0; ci < ARRAY_SIZE(chs); ci++) {
			for (size_t ai = 0; ai < ARRAY_SIZE(atts); ai++) {
				for (size_t li = 0; li < ARRAY_SIZE(frame_cnts); li++) {
					run_attenuation_case(&dev, fmts[fi], chs[ci],
							     atts[ai], frame_cnts[li]);
				}
			}
		}
	}
}

ZTEST(copier_simd, test_gain_params_and_unity)
{
	struct comp_dev dev;
	struct ipc4_base_module_cfg cfg;
	struct copier_gain_params gp_ref;
	struct copier_gain_params gp_simd;
	static const uint32_t periods[] = {
		GAIN_DEFAULT_FADE_PERIOD, GAIN_ZERO_TRANS_MS, 50, 200
	};
	static const uint32_t rates[] = { 16000, 48000 };

	memset(&dev, 0, sizeof(dev));

	for (uint16_t ch = 1; ch <= MAX_GAIN_COEFFS_CNT; ch++) {
		for (size_t ri = 0; ri < ARRAY_SIZE(rates); ri++) {
			memset(&cfg, 0, sizeof(cfg));
			cfg.audio_fmt.channels_count = ch;
			cfg.audio_fmt.sampling_frequency = rates[ri];

			memset(&gp_ref, 0, sizeof(gp_ref));
			memset(&gp_simd, 0, sizeof(gp_simd));
			ref_copier_gain_set_basic_params(&dev, &gp_ref, &cfg);
			copier_gain_set_basic_params(&dev, &gp_simd, &cfg);
			zassert_mem_equal(&gp_simd, &gp_ref, sizeof(gp_ref));
			zassert_true(copier_is_unity_gain(&gp_simd));
			zassert_equal(copier_is_unity_gain(&gp_simd),
				      ref_copier_is_unity_gain(&gp_ref));

			gp_simd.gain_coeffs[ch - 1] = 512;
			gp_ref.gain_coeffs[ch - 1] = 512;
			zassert_false(copier_is_unity_gain(&gp_simd));
			zassert_equal(copier_is_unity_gain(&gp_simd),
				      ref_copier_is_unity_gain(&gp_ref));

			for (size_t pi = 0; pi < ARRAY_SIZE(periods); pi++) {
				zassert_equal(ref_copier_gain_set_fade_params(&dev, &gp_ref,
									      &cfg, periods[pi],
									      48), 0);
				zassert_equal(copier_gain_set_fade_params(&dev, &gp_simd,
									  &cfg, periods[pi],
									  48), 0);
				zassert_mem_equal(&gp_simd, &gp_ref, sizeof(gp_ref));
			}

			/* Zero frames -> fade_sg_length == 0 guard */
			zassert_equal(ref_copier_gain_set_fade_params(&dev, &gp_ref,
								      &cfg, 100, 0), 0);
			zassert_equal(copier_gain_set_fade_params(&dev, &gp_simd,
								  &cfg, 100, 0), 0);
			zassert_mem_equal(&gp_simd, &gp_ref, sizeof(gp_ref));
		}
	}
}

static void run_gain16_modes(struct comp_dev *dev, struct ipc4_base_module_cfg *cfg,
			     const int16_t *gains, bool unity, uint16_t nch, uint32_t frames)
{
	int16_t mem_ref[320];
	int16_t mem_simd[320];
	struct comp_buffer buf_ref;
	struct comp_buffer buf_simd;
	struct copier_gain_params gp_ref;
	struct copier_gain_params gp_simd;
	uint32_t ring_samples = 72U * nch;
	uint32_t ring_bytes = ring_samples * sizeof(int16_t);
	uint32_t roff = (59U * nch) * sizeof(int16_t);

	memset(&gp_ref, 0, sizeof(gp_ref));
	ref_copier_gain_set_basic_params(dev, &gp_ref, cfg);
	memcpy(gp_ref.gain_coeffs, gains, sizeof(gp_ref.gain_coeffs));
	gp_ref.unity_gain = unity;
	ref_copier_gain_set_fade_params(dev, &gp_ref, cfg, 100, 48);
	gp_ref.gain_env = (uint64_t)12000 << I64_TO_I16_SHIFT;

	for (int mode = 0; mode < 4; mode++) {
		enum copier_gain_state st;
		enum copier_gain_envelope_dir dir = GAIN_ADD;

		if (mode == 0) {
			st = STATIC_GAIN;
		} else if (mode == 1) {
			st = MUTE;
		} else if (mode == 2) {
			st = TRANS_GAIN;
			dir = GAIN_ADD;
		} else {
			st = TRANS_GAIN;
			dir = GAIN_SUBTRACT;
		}

		gp_simd = gp_ref;
		fill_s16_pair(mem_ref, mem_simd, ring_samples);
		init_stream_buf(&buf_ref, mem_ref, ring_bytes,
				SOF_IPC_FRAME_S16_LE, nch, roff, 0);
		init_stream_buf(&buf_simd, mem_simd, ring_bytes,
				SOF_IPC_FRAME_S16_LE, nch, roff, 0);

		zassert_equal(ref_copier_gain_input16(&buf_ref, st, dir, &gp_ref, frames), 0);
		zassert_equal(copier_gain_input16(&buf_simd, st, dir, &gp_simd, frames), 0);
		zassert_mem_equal(mem_simd, mem_ref, ring_bytes,
				  "gain16 mismatch ch=%u mode=%d f=%u", nch, mode, frames);
		zassert_mem_equal(&gp_simd, &gp_ref, sizeof(gp_ref),
				  "gain16 params mismatch");
	}
}

ZTEST(copier_simd, test_gain_input16_bit_exact)
{
	static const int16_t gain_sets[][MAX_GAIN_COEFFS_CNT] = {
		{ 1024, 1024, 1024, 1024 },   /* unity */
		{ 0, 512, 1023, 1024 },       /* non-saturating attenuation */
		{ 2048, 4096, 16384, 32767 }, /* saturating boost */
		{ -512, -1024, -4096, 3000 }, /* negative & mixed */
	};
	static const uint32_t frame_cnts[] = { 1, 3, 7, 15, 16, 33, 64 };
	struct comp_dev dev;
	struct ipc4_base_module_cfg cfg;

	memset(&dev, 0, sizeof(dev));

	for (uint16_t nch = 1; nch <= MAX_GAIN_COEFFS_CNT; nch++) {
		memset(&cfg, 0, sizeof(cfg));
		cfg.audio_fmt.channels_count = nch;
		cfg.audio_fmt.sampling_frequency = 48000;

		for (size_t gi = 0; gi < ARRAY_SIZE(gain_sets); gi++) {
			for (size_t li = 0; li < ARRAY_SIZE(frame_cnts); li++) {
				run_gain16_modes(&dev, &cfg, gain_sets[gi], gi == 0,
						 nch, frame_cnts[li]);
			}
		}
	}
}

static void run_gain32_modes(struct comp_dev *dev, struct ipc4_base_module_cfg *cfg,
			     const int16_t *gains, bool unity, uint16_t nch, uint32_t frames)
{
	int32_t mem_ref[320];
	int32_t mem_simd[320];
	struct comp_buffer buf_ref;
	struct comp_buffer buf_simd;
	struct copier_gain_params gp_ref;
	struct copier_gain_params gp_simd;
	uint32_t ring_samples = 72U * nch;
	uint32_t ring_bytes = ring_samples * sizeof(int32_t);
	uint32_t roff = (59U * nch) * sizeof(int32_t);

	memset(&gp_ref, 0, sizeof(gp_ref));
	ref_copier_gain_set_basic_params(dev, &gp_ref, cfg);
	memcpy(gp_ref.gain_coeffs, gains, sizeof(gp_ref.gain_coeffs));
	gp_ref.unity_gain = unity;
	ref_copier_gain_set_fade_params(dev, &gp_ref, cfg, 100, 48);
	gp_ref.gain_env = (uint64_t)12000 << I64_TO_I16_SHIFT;

	for (int mode = 0; mode < 4; mode++) {
		enum copier_gain_state st;
		enum copier_gain_envelope_dir dir = GAIN_ADD;

		if (mode == 0) {
			st = STATIC_GAIN;
		} else if (mode == 1) {
			st = MUTE;
		} else if (mode == 2) {
			st = TRANS_GAIN;
			dir = GAIN_ADD;
		} else {
			st = TRANS_GAIN;
			dir = GAIN_SUBTRACT;
		}

		gp_simd = gp_ref;
		fill_s32_pair(mem_ref, mem_simd, ring_samples);
		init_stream_buf(&buf_ref, mem_ref, ring_bytes,
				SOF_IPC_FRAME_S32_LE, nch, roff, 0);
		init_stream_buf(&buf_simd, mem_simd, ring_bytes,
				SOF_IPC_FRAME_S32_LE, nch, roff, 0);

		zassert_equal(ref_copier_gain_input32(&buf_ref, st, dir, &gp_ref, frames), 0);
		zassert_equal(copier_gain_input32(&buf_simd, st, dir, &gp_simd, frames), 0);
		zassert_mem_equal(mem_simd, mem_ref, ring_bytes,
				  "gain32 mismatch ch=%u mode=%d f=%u", nch, mode, frames);
		zassert_mem_equal(&gp_simd, &gp_ref, sizeof(gp_ref),
				  "gain32 params mismatch");
	}
}

ZTEST(copier_simd, test_gain_input32_bit_exact)
{
	static const int16_t gain_sets[][MAX_GAIN_COEFFS_CNT] = {
		{ 1024, 1024, 1024, 1024 },   /* unity */
		{ 0, 512, 1023, 1024 },       /* non-saturating attenuation */
		{ 2048, 4096, 16384, 32767 }, /* saturating boost */
		{ -512, -1024, -4096, 3000 }, /* negative & mixed */
	};
	static const uint32_t frame_cnts[] = { 1, 3, 7, 15, 16, 33, 64 };
	struct comp_dev dev;
	struct ipc4_base_module_cfg cfg;

	memset(&dev, 0, sizeof(dev));

	for (uint16_t nch = 1; nch <= MAX_GAIN_COEFFS_CNT; nch++) {
		memset(&cfg, 0, sizeof(cfg));
		cfg.audio_fmt.channels_count = nch;
		cfg.audio_fmt.sampling_frequency = 48000;

		for (size_t gi = 0; gi < ARRAY_SIZE(gain_sets); gi++) {
			for (size_t li = 0; li < ARRAY_SIZE(frame_cnts); li++) {
				run_gain32_modes(&dev, &cfg, gain_sets[gi], gi == 0,
						 nch, frame_cnts[li]);
			}
		}
	}
}

static void ref_cir_buf_copy_bytes(const uint8_t *src, const uint8_t *src_addr,
				   const uint8_t *src_end, uint8_t *dst,
				   uint8_t *dst_addr, uint8_t *dst_end, size_t n)
{
	const uint8_t *in = src;
	uint8_t *out = dst;

	for (size_t i = 0; i < n; i++) {
		*out++ = *in++;
		if (in >= src_end)
			in = src_addr;
		if (out >= dst_end)
			out = dst_addr;
	}
}

ZTEST(copier_simd, test_stream_and_cir_buf_copy)
{
	static const size_t lengths[] = {
		0, 1, 2, 7, 15, 16, 17, 31, 32, 33, 47, 63, 64, 65, 127, 128, 129, 240
	};
	static const size_t offsets[] = { 0, 1, 2, 4, 8, 15, 16, 200, 244 };
	static const uint32_t sample_cnts[] = { 0, 1, 3, 8, 15, 16, 33, 64, 96 };
	__aligned(16) uint8_t src_buf[256];
	__aligned(16) uint8_t dst_ref[256];
	__aligned(16) uint8_t dst_simd[256];
	__aligned(16) uint8_t lin_ref[256];
	__aligned(16) uint8_t lin_simd[256];
	struct comp_buffer src_c;
	struct comp_buffer dst_c;

	for (size_t i = 0; i < sizeof(src_buf); i++)
		src_buf[i] = (uint8_t)(next_rand32() & 0xffU);

	/* Test cir_buf_copy across aligned, misaligned, and wrapped ranges */
	for (size_t si = 0; si < ARRAY_SIZE(offsets); si++) {
		for (size_t di = 0; di < ARRAY_SIZE(offsets); di++) {
			for (size_t li = 0; li < ARRAY_SIZE(lengths); li++) {
				size_t len = lengths[li];

				memset(dst_ref, 0xa5, sizeof(dst_ref));
				memset(dst_simd, 0xa5, sizeof(dst_simd));

				ref_cir_buf_copy_bytes(src_buf + offsets[si], src_buf,
						       src_buf + sizeof(src_buf),
						       dst_ref + offsets[di], dst_ref,
						       dst_ref + sizeof(dst_ref), len);
				cir_buf_copy(src_buf + offsets[si], src_buf,
					     src_buf + sizeof(src_buf),
					     dst_simd + offsets[di], dst_simd,
					     dst_simd + sizeof(dst_simd), len);
				zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
						  "cir_buf_copy mismatch si=%zu di=%zu len=%zu",
						  offsets[si], offsets[di], len);
			}
		}
	}

	/* Test audio_stream_copy, from_linear, and to_linear */
	for (size_t li = 0; li < ARRAY_SIZE(sample_cnts); li++) {
		uint32_t samples = sample_cnts[li];
		uint32_t bytes = samples * sizeof(int16_t);

		memset(dst_ref, 0x5a, sizeof(dst_ref));
		memset(dst_simd, 0x5a, sizeof(dst_simd));
		init_stream_buf(&src_c, src_buf, sizeof(src_buf),
				SOF_IPC_FRAME_S16_LE, 2, 220, 0);
		init_stream_buf(&dst_c, dst_simd, sizeof(dst_simd),
				SOF_IPC_FRAME_S16_LE, 2, 0, 232);

		ref_cir_buf_copy_bytes(src_buf + 220, src_buf, src_buf + sizeof(src_buf),
				       dst_ref + 232, dst_ref, dst_ref + sizeof(dst_ref), bytes);
		zassert_equal(audio_stream_copy(&src_c.stream, 0, &dst_c.stream, 0, samples),
			      (int)samples);
		zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
				  "audio_stream_copy mismatch samples=%u", samples);

		memset(dst_ref, 0x3c, sizeof(dst_ref));
		memset(dst_simd, 0x3c, sizeof(dst_simd));
		init_stream_buf(&dst_c, dst_simd, sizeof(dst_simd),
				SOF_IPC_FRAME_S16_LE, 2, 0, 224);
		ref_cir_buf_copy_bytes(src_buf + 4, src_buf, src_buf + sizeof(src_buf),
				       dst_ref + 224, dst_ref, dst_ref + sizeof(dst_ref), bytes);
		audio_stream_copy_from_linear(src_buf, 2, &dst_c.stream, 0, samples);
		zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
				  "copy_from_linear mismatch samples=%u", samples);

		memset(lin_ref, 0xc3, sizeof(lin_ref));
		memset(lin_simd, 0xc3, sizeof(lin_simd));
		init_stream_buf(&src_c, src_buf, sizeof(src_buf),
				SOF_IPC_FRAME_S16_LE, 2, 224, 0);
		ref_cir_buf_copy_bytes(src_buf + 224, src_buf, src_buf + sizeof(src_buf),
				       lin_ref + 6, lin_ref, lin_ref + sizeof(lin_ref), bytes);
		audio_stream_copy_to_linear(&src_c.stream, 0, lin_simd, 3, samples);
		zassert_mem_equal(lin_simd, lin_ref, sizeof(lin_ref),
				  "copy_to_linear mismatch samples=%u", samples);
	}
}

ZTEST_SUITE(copier_simd, NULL, NULL, NULL, NULL, NULL);
