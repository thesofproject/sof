// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>
#include <stdint.h>
#include <string.h>
#include <sof/common.h>
#include <sof/audio/format.h>
#include <sof/audio/buffer.h>
#include <sof/audio/source_api.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/module_adapter/module/generic.h>

#include "mixer.h"
#include "dcblock.h"
#include "level_multiplier.h"
#include "ref_kernel.h"

LOG_MODULE_REGISTER(dcblock, LOG_LEVEL_INF);

#define MAX_SAMPLES	160
#define GUARD_WORDS	8
#define GUARD_S16	((int16_t)0x5aa5)
#define GUARD_S32	((int32_t)0x5a5aa5a5)

static uint32_t rng_state;

static uint32_t next_u32(void)
{
	rng_state = rng_state * 1664525U + 1013904223U;
	return rng_state;
}

static int16_t gen_s16(size_t idx)
{
	static const int16_t corners[] = {
		0, 1, -1, 32767, -32768, 32766, -32767, 16384, -16384, 24576, -24576
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int16_t)(next_u32() >> 16);
}

static int32_t gen_s24(size_t idx)
{
	static const int32_t corners[] = {
		0, 1, -1, INT24_MAXVALUE, INT24_MINVALUE,
		INT24_MAXVALUE - 1, INT24_MINVALUE + 1,
		0x557fffff, (int32_t)0xaa800000, 0x00400000, -0x00400000
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int32_t)next_u32();
}

static int32_t gen_s32(size_t idx)
{
	static const int32_t corners[] = {
		0, 1, -1, INT32_MAX, INT32_MIN,
		INT32_MAX - 1, INT32_MIN + 1,
		0x40000000, -0x40000000, 0x7fff8000, -0x8000, -0x8001,
		0x7fffff80, -0x80, -0x81
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return (int32_t)next_u32();
}

#if CONFIG_FORMAT_FLOAT
static float gen_f32(size_t idx)
{
	static const float corners[] = {
		0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 0.999999f, -0.999999f,
		1.5f, -1.5f, 0.000123f, -0.000123f
	};

	if (idx < ARRAY_SIZE(corners))
		return corners[idx];
	return ((float)(int32_t)next_u32()) * (1.0f / 2147483648.0f);
}
#endif

/* ============================================================================
 * 1. Mixer side-by-side bit-exactness tests
 * ============================================================================
 */

static void verify_mixer_s16_case(int num_sources, size_t samples,
				  size_t s0_off, size_t s1_off, size_t d_off,
				  size_t buf_len)
{
	static int16_t src_buf[4][MAX_SAMPLES + 32];
	static int16_t dst_ref[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	static int16_t dst_opt[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	struct cir_buf_source srcs[4];
	struct cir_buf_sink snk_ref, snk_opt;
	mixer_func fn_ref = ref_mixer_get_func(SOF_IPC_FRAME_S16_LE);
	mixer_func fn_opt = mixer_get_processing_function(NULL, SOF_IPC_FRAME_S16_LE);
	size_t i;
	int j;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);

	for (j = 0; j < num_sources; j++) {
		for (i = 0; i < buf_len; i++)
			src_buf[j][i] = gen_s16(i + j * 3);
		srcs[j].buf_start = src_buf[j];
		srcs[j].buf_end = src_buf[j] + buf_len;
		srcs[j].ptr = src_buf[j] + ((j == 0) ? s0_off : (j == 1) ? s1_off : (j * 5));
	}

	for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
		dst_ref[i] = GUARD_S16;
		dst_opt[i] = GUARD_S16;
	}

	snk_ref.buf_start = dst_ref + GUARD_WORDS;
	snk_ref.buf_end = dst_ref + GUARD_WORDS + buf_len;
	snk_ref.ptr = dst_ref + GUARD_WORDS + d_off;

	snk_opt.buf_start = dst_opt + GUARD_WORDS;
	snk_opt.buf_end = dst_opt + GUARD_WORDS + buf_len;
	snk_opt.ptr = dst_opt + GUARD_WORDS + d_off;

	fn_ref(&snk_ref, srcs, num_sources, samples);
	fn_opt(&snk_opt, srcs, num_sources, samples);

	for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
		zassert_equal(dst_opt[i], dst_ref[i],
			      "mixer_s16 src=%d n=%zu off=(%zu,%zu,%zu) idx=%zu: opt=%d ref=%d",
			      num_sources, samples, s0_off, s1_off, d_off, i,
			      dst_opt[i], dst_ref[i]);
}

ZTEST(mixer_dcblock_level_simd, test_mixer_s16_bit_exact)
{
	static const int nsrc_list[] = { 1, 2, 3, 4 };
	static const size_t counts[] = { 1, 3, 7, 15, 32, 65, 96 };
	size_t s, c;

	rng_state = 0x11112222U;
	for (s = 0; s < ARRAY_SIZE(nsrc_list); s++) {
		for (c = 0; c < ARRAY_SIZE(counts); c++) {
			/* Aligned */
			verify_mixer_s16_case(nsrc_list[s], counts[c], 0, 0, 0, 128);
			/* All 2-byte misaligned */
			verify_mixer_s16_case(nsrc_list[s], counts[c], 1, 1, 1, 128);
			/* Mixed alignment + circular wrap */
			verify_mixer_s16_case(nsrc_list[s], counts[c], 3, 6, 11, 71);
		}
	}
}

static void verify_mixer_s32_fmt(enum sof_ipc_frame fmt, bool is_s24)
{
	static int32_t src_buf[4][MAX_SAMPLES + 32];
	static int32_t dst_ref[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	static int32_t dst_opt[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	static const int nsrc_list[] = { 1, 2, 3, 4 };
	static const size_t counts[] = { 1, 3, 7, 16, 47, 80 };
	mixer_func fn_ref = ref_mixer_get_func(fmt);
	mixer_func fn_opt = mixer_get_processing_function(NULL, fmt);
	size_t s, c, i;
	int j;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);

	for (s = 0; s < ARRAY_SIZE(nsrc_list); s++) {
		int nsrc = nsrc_list[s];

		for (c = 0; c < ARRAY_SIZE(counts); c++) {
			size_t buf_len = 97;
			size_t n = counts[c];
			struct cir_buf_source srcs[4];
			struct cir_buf_sink snk_ref, snk_opt;

			for (j = 0; j < nsrc; j++) {
				for (i = 0; i < buf_len; i++)
					src_buf[j][i] = is_s24 ? gen_s24(i + j * 5) :
								 gen_s32(i + j * 5);
				srcs[j].buf_start = src_buf[j];
				srcs[j].buf_end = src_buf[j] + buf_len;
				srcs[j].ptr = src_buf[j] + ((j * 13 + c * 7) % buf_len);
			}

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				dst_ref[i] = GUARD_S32;
				dst_opt[i] = GUARD_S32;
			}

			snk_ref.buf_start = dst_ref + GUARD_WORDS;
			snk_ref.buf_end = dst_ref + GUARD_WORDS + buf_len;
			snk_ref.ptr = dst_ref + GUARD_WORDS + ((c * 19) % buf_len);

			snk_opt.buf_start = dst_opt + GUARD_WORDS;
			snk_opt.buf_end = dst_opt + GUARD_WORDS + buf_len;
			snk_opt.ptr = dst_opt + GUARD_WORDS + ((c * 19) % buf_len);

			fn_ref(&snk_ref, srcs, nsrc, n);
			fn_opt(&snk_opt, srcs, nsrc, n);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "mixer fmt=%d src=%d n=%zu idx=%zu: opt=0x%x ref=0x%x",
					      fmt, nsrc, n, i, dst_opt[i], dst_ref[i]);
		}
	}
}

ZTEST(mixer_dcblock_level_simd, test_mixer_s24_s32_bit_exact)
{
	rng_state = 0x22223333U;
	verify_mixer_s32_fmt(SOF_IPC_FRAME_S24_4LE, true);
	verify_mixer_s32_fmt(SOF_IPC_FRAME_S32_LE, false);
}

#if CONFIG_FORMAT_FLOAT
ZTEST(mixer_dcblock_level_simd, test_mixer_float_bit_exact)
{
	static float src_buf[4][128];
	static float dst_ref[128];
	static float dst_opt[128];
	static const int nsrc_list[] = { 1, 2, 3, 4 };
	mixer_func fn_ref = ref_mixer_get_func(SOF_IPC_FRAME_FLOAT);
	mixer_func fn_opt = mixer_get_processing_function(NULL, SOF_IPC_FRAME_FLOAT);
	size_t s, i;
	int j;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);
	rng_state = 0x33334444U;

	for (s = 0; s < ARRAY_SIZE(nsrc_list); s++) {
		int nsrc = nsrc_list[s];
		struct cir_buf_source srcs[4];
		struct cir_buf_sink snk_ref, snk_opt;

		for (j = 0; j < nsrc; j++) {
			for (i = 0; i < 97; i++)
				src_buf[j][i] = gen_f32(i + j * 3);
			srcs[j].buf_start = src_buf[j];
			srcs[j].buf_end = src_buf[j] + 97;
			srcs[j].ptr = src_buf[j] + j * 7;
		}
		memset(dst_ref, 0, sizeof(dst_ref));
		memset(dst_opt, 0, sizeof(dst_opt));
		snk_ref.buf_start = dst_ref;
		snk_ref.buf_end = dst_ref + 97;
		snk_ref.ptr = dst_ref + 13;
		snk_opt.buf_start = dst_opt;
		snk_opt.buf_end = dst_opt + 97;
		snk_opt.ptr = dst_opt + 13;

		fn_ref(&snk_ref, srcs, nsrc, 69);
		fn_opt(&snk_opt, srcs, nsrc, 69);

		zassert_mem_equal(dst_opt, dst_ref, sizeof(dst_ref),
				  "mixer_float mismatch for nsrc=%d", nsrc);
	}
}
#endif

/* ============================================================================
 * 2. DCBlock side-by-side bit-exactness tests
 * ============================================================================
 */

static void init_dcblock_cd(struct comp_data *cd, unsigned int nch)
{
	static const int32_t coeffs[] = {
		1052266987, 1070596096, 0, 1073741823, 536870912, 1000000000
	};
	unsigned int c;

	memset(cd, 0, sizeof(*cd));
	cd->channels = nch;
	for (c = 0; c < nch; c++) {
		cd->R_coeffs[c] = coeffs[c % ARRAY_SIZE(coeffs)];
		cd->R_coeffs_f[c] = (float)cd->R_coeffs[c] / (float)ONE_Q2_30;
	}
}

ZTEST(mixer_dcblock_level_simd, test_dcblock_s16_bit_exact)
{
	static const unsigned int ch_list[] = { 1, 2, 3, 4, 6 };
	static int16_t src_buf[MAX_SAMPLES + 32];
	static int16_t dst_ref[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	static int16_t dst_opt[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	dcblock_func fn_ref = ref_dcblock_find_func(SOF_IPC_FRAME_S16_LE);
	dcblock_func fn_opt = dcblock_find_func(SOF_IPC_FRAME_S16_LE);
	size_t ci, off_idx, i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);
	rng_state = 0x44445555U;

	for (ci = 0; ci < ARRAY_SIZE(ch_list); ci++) {
		unsigned int nch = ch_list[ci];
		struct comp_data cd_ref, cd_opt;

		init_dcblock_cd(&cd_ref, nch);
		init_dcblock_cd(&cd_opt, nch);

		/* Run 4 consecutive blocks exercising non-wrap, mid-frame, and aligned wraps */
		for (off_idx = 0; off_idx < 4; off_idx++) {
			static const size_t s_rem[4] = { 130, 7, 13, 6 };
			static const size_t d_rem[4] = { 130, 11, 5, 12 };
			size_t buf_len = 131; /* prime length forces mid-frame wrap */
			size_t frames = 20;
			size_t s_off = buf_len - s_rem[off_idx];
			size_t d_off = buf_len - d_rem[off_idx];
			struct cir_buf_source src;
			struct cir_buf_sink snk_ref, snk_opt;

			for (i = 0; i < buf_len; i++)
				src_buf[i] = gen_s16(i + off_idx * 7);
			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				dst_ref[i] = GUARD_S16;
				dst_opt[i] = GUARD_S16;
			}

			src.buf_start = src_buf;
			src.buf_end = src_buf + buf_len;
			src.ptr = src_buf + (s_off % buf_len);

			snk_ref.buf_start = dst_ref + GUARD_WORDS;
			snk_ref.buf_end = dst_ref + GUARD_WORDS + buf_len;
			snk_ref.ptr = dst_ref + GUARD_WORDS + (d_off % buf_len);

			snk_opt.buf_start = dst_opt + GUARD_WORDS;
			snk_opt.buf_end = dst_opt + GUARD_WORDS + buf_len;
			snk_opt.ptr = dst_opt + GUARD_WORDS + (d_off % buf_len);

			zassert_equal(fn_ref(&cd_ref, &src, &snk_ref, frames), 0);
			zassert_equal(fn_opt(&cd_opt, &src, &snk_opt, frames), 0);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "dcblock_s16 ch=%u blk=%zu idx=%zu: opt=%d ref=%d",
					      nch, off_idx, i, dst_opt[i], dst_ref[i]);
			zassert_mem_equal(cd_opt.state, cd_ref.state,
					  nch * sizeof(struct dcblock_state),
					  "dcblock_s16 state mismatch ch=%u blk=%zu", nch, off_idx);
		}
	}
}

static void verify_dcblock_s32_fmt(enum sof_ipc_frame fmt, bool is_s24)
{
	static const unsigned int ch_list[] = { 1, 2, 3, 4, 6 };
	static int32_t src_buf[MAX_SAMPLES + 32];
	static int32_t dst_ref[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	static int32_t dst_opt[MAX_SAMPLES + 32 + 2 * GUARD_WORDS];
	dcblock_func fn_ref = ref_dcblock_find_func(fmt);
	dcblock_func fn_opt = dcblock_find_func(fmt);
	size_t ci, off_idx, i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);

	for (ci = 0; ci < ARRAY_SIZE(ch_list); ci++) {
		unsigned int nch = ch_list[ci];
		struct comp_data cd_ref, cd_opt;

		init_dcblock_cd(&cd_ref, nch);
		init_dcblock_cd(&cd_opt, nch);

		for (off_idx = 0; off_idx < 4; off_idx++) {
			static const size_t s_rem[4] = { 131, 7, 13, 6 };
			static const size_t d_rem[4] = { 131, 11, 5, 12 };
			size_t buf_len = 131;
			size_t frames = 20;
			size_t s_off = buf_len - s_rem[off_idx];
			size_t d_off = buf_len - d_rem[off_idx];
			struct cir_buf_source src;
			struct cir_buf_sink snk_ref, snk_opt;

			for (i = 0; i < buf_len; i++)
				src_buf[i] = is_s24 ? gen_s24(i + off_idx * 5) :
						      gen_s32(i + off_idx * 5);
			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				dst_ref[i] = GUARD_S32;
				dst_opt[i] = GUARD_S32;
			}

			src.buf_start = src_buf;
			src.buf_end = src_buf + buf_len;
			src.ptr = src_buf + (s_off % buf_len);

			snk_ref.buf_start = dst_ref + GUARD_WORDS;
			snk_ref.buf_end = dst_ref + GUARD_WORDS + buf_len;
			snk_ref.ptr = dst_ref + GUARD_WORDS + (d_off % buf_len);

			snk_opt.buf_start = dst_opt + GUARD_WORDS;
			snk_opt.buf_end = dst_opt + GUARD_WORDS + buf_len;
			snk_opt.ptr = dst_opt + GUARD_WORDS + (d_off % buf_len);

			zassert_equal(fn_ref(&cd_ref, &src, &snk_ref, frames), 0);
			zassert_equal(fn_opt(&cd_opt, &src, &snk_opt, frames), 0);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "dcblock fmt=%d ch=%u blk=%zu idx=%zu: opt=0x%x ref=0x%x",
					      fmt, nch, off_idx, i, dst_opt[i], dst_ref[i]);
			zassert_mem_equal(cd_opt.state, cd_ref.state,
					  nch * sizeof(struct dcblock_state),
					  "dcblock state mismatch fmt=%d ch=%u", fmt, nch);
		}
	}
}

ZTEST(mixer_dcblock_level_simd, test_dcblock_s24_s32_bit_exact)
{
	rng_state = 0x55556666U;
	verify_dcblock_s32_fmt(SOF_IPC_FRAME_S24_4LE, true);
	verify_dcblock_s32_fmt(SOF_IPC_FRAME_S32_LE, false);
}

#if CONFIG_FORMAT_FLOAT
ZTEST(mixer_dcblock_level_simd, test_dcblock_float_bit_exact)
{
	static const unsigned int ch_list[] = { 1, 2, 3, 4 };
	static float src_buf[140];
	static float dst_ref[140];
	static float dst_opt[140];
	dcblock_func fn_ref = ref_dcblock_find_func(SOF_IPC_FRAME_FLOAT);
	dcblock_func fn_opt = dcblock_find_func(SOF_IPC_FRAME_FLOAT);
	size_t ci, i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);
	rng_state = 0x66667777U;

	for (ci = 0; ci < ARRAY_SIZE(ch_list); ci++) {
		unsigned int nch = ch_list[ci];
		struct comp_data cd_ref, cd_opt;
		struct cir_buf_source src;
		struct cir_buf_sink snk_ref, snk_opt;

		init_dcblock_cd(&cd_ref, nch);
		init_dcblock_cd(&cd_opt, nch);
		for (i = 0; i < 127; i++)
			src_buf[i] = gen_f32(i);
		memset(dst_ref, 0, sizeof(dst_ref));
		memset(dst_opt, 0, sizeof(dst_opt));

		src.buf_start = src_buf;
		src.buf_end = src_buf + 127;
		src.ptr = src_buf + 11;
		snk_ref.buf_start = dst_ref;
		snk_ref.buf_end = dst_ref + 127;
		snk_ref.ptr = dst_ref + 7;
		snk_opt.buf_start = dst_opt;
		snk_opt.buf_end = dst_opt + 127;
		snk_opt.ptr = dst_opt + 7;

		zassert_equal(fn_ref(&cd_ref, &src, &snk_ref, 24), 0);
		zassert_equal(fn_opt(&cd_opt, &src, &snk_opt, 24), 0);

		zassert_mem_equal(dst_opt, dst_ref, sizeof(dst_ref),
				  "dcblock_float mismatch ch=%u", nch);
		zassert_mem_equal(cd_opt.state, cd_ref.state,
				  nch * sizeof(struct dcblock_state),
				  "dcblock_float state mismatch ch=%u", nch);
	}
}
#endif

/* ============================================================================
 * 3. Level Multiplier side-by-side bit-exactness tests
 * ============================================================================
 */

struct mock_source {
	struct sof_source base;
	const void *buf_start;
	size_t buf_bytes;
	size_t offset_bytes;
};

struct mock_sink {
	struct sof_sink base;
	void *buf_start;
	size_t buf_bytes;
	size_t offset_bytes;
};

static int mock_get_data(struct sof_source *s, size_t req_size,
			 void const **data_ptr, void const **buffer_start, size_t *buffer_size)
{
	struct mock_source *ms = CONTAINER_OF(s, struct mock_source, base);

	(void)req_size;
	*buffer_start = ms->buf_start;
	*buffer_size = ms->buf_bytes;
	*data_ptr = (const uint8_t *)ms->buf_start + ms->offset_bytes;
	return 0;
}

static int mock_release_data(struct sof_source *s, size_t free_size)
{
	struct mock_source *ms = CONTAINER_OF(s, struct mock_source, base);

	ms->offset_bytes = (ms->offset_bytes + free_size) % ms->buf_bytes;
	return 0;
}

static int mock_get_buffer(struct sof_sink *s, size_t req_size,
			   void **data_ptr, void **buffer_start, size_t *buffer_size)
{
	struct mock_sink *ms = CONTAINER_OF(s, struct mock_sink, base);

	(void)req_size;
	*buffer_start = ms->buf_start;
	*buffer_size = ms->buf_bytes;
	*data_ptr = (uint8_t *)ms->buf_start + ms->offset_bytes;
	return 0;
}

static int mock_commit_buffer(struct sof_sink *s, size_t commit_size)
{
	struct mock_sink *ms = CONTAINER_OF(s, struct mock_sink, base);

	ms->offset_bytes = (ms->offset_bytes + commit_size) % ms->buf_bytes;
	return 0;
}

static const struct source_ops mock_src_ops = {
	.get_data = mock_get_data,
	.release_data = mock_release_data,
};

static const struct sink_ops mock_snk_ops = {
	.get_buffer = mock_get_buffer,
	.commit_buffer = mock_commit_buffer,
};

static void setup_mock_mod(struct processing_module *mod,
			   struct level_multiplier_comp_data *cd,
			   int32_t gain, int channels, int sample_bytes)
{
	memset(mod, 0, sizeof(*mod));
	memset(cd, 0, sizeof(*cd));
	cd->gain = gain;
	cd->channels = channels;
	cd->frame_bytes = channels * sample_bytes;
	mod->priv.private = cd;
}

ZTEST(mixer_dcblock_level_simd, test_level_multiplier_s16_bit_exact)
{
	static const int32_t gains[] = {
		0, 1, -1, 0x400000, 0x800000, 0x1000000, 0x7fffffff, -0x800000, INT32_MIN + 1
	};
	static int16_t src_buf[128];
	static int16_t dst_ref[128 + 2 * GUARD_WORDS];
	static int16_t dst_opt[128 + 2 * GUARD_WORDS];
	level_multiplier_func fn_ref = ref_level_multiplier_find_proc_func(SOF_IPC_FRAME_S16_LE);
	level_multiplier_func fn_opt = level_multiplier_find_proc_func(SOF_IPC_FRAME_S16_LE);
	size_t g, off_case, i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);
	rng_state = 0x77778888U;

	for (g = 0; g < ARRAY_SIZE(gains); g++) {
		for (off_case = 0; off_case < 3; off_case++) {
			struct processing_module mod;
			struct level_multiplier_comp_data cd;
			struct mock_source msrc_ref = { .base = { .ops = &mock_src_ops } };
			struct mock_source msrc_opt = { .base = { .ops = &mock_src_ops } };
			struct mock_sink msnk_ref = { .base = { .ops = &mock_snk_ops } };
			struct mock_sink msnk_opt = { .base = { .ops = &mock_snk_ops } };
			size_t buf_samples = 97;
			size_t s_off = (off_case == 0) ? 0 : (off_case == 1) ? 1 : 61;
			size_t d_off = (off_case == 0) ? 0 : (off_case == 1) ? 1 : 73;

			setup_mock_mod(&mod, &cd, gains[g], 2, sizeof(int16_t));
			for (i = 0; i < buf_samples; i++)
				src_buf[i] = gen_s16(i + g * 3);
			for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
				dst_ref[i] = GUARD_S16;
				dst_opt[i] = GUARD_S16;
			}

			msrc_ref.buf_start = src_buf;
			msrc_ref.buf_bytes = buf_samples * sizeof(int16_t);
			msrc_ref.offset_bytes = s_off * sizeof(int16_t);
			msrc_opt = msrc_ref;

			msnk_ref.buf_start = dst_ref + GUARD_WORDS;
			msnk_ref.buf_bytes = buf_samples * sizeof(int16_t);
			msnk_ref.offset_bytes = d_off * sizeof(int16_t);

			msnk_opt.buf_start = dst_opt + GUARD_WORDS;
			msnk_opt.buf_bytes = buf_samples * sizeof(int16_t);
			msnk_opt.offset_bytes = d_off * sizeof(int16_t);

			zassert_equal(fn_ref(&mod, &msrc_ref.base, &msnk_ref.base, 35), 0);
			zassert_equal(fn_opt(&mod, &msrc_opt.base, &msnk_opt.base, 35), 0);

			for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
				zassert_equal(dst_opt[i], dst_ref[i],
					      "lm_s16 gain=0x%x case=%zu idx=%zu: opt=%d ref=%d",
					      gains[g], off_case, i, dst_opt[i], dst_ref[i]);
		}
	}
}

static void verify_lm_s32_fmt(enum sof_ipc_frame fmt, bool is_s24)
{
	static const int32_t gains[] = {
		0, 1, -1, 0x400000, 0x800000, 0x1000000, 0x7fffffff, -0x800000, INT32_MIN + 1
	};
	static int32_t src_buf[128];
	static int32_t dst_ref[128 + 2 * GUARD_WORDS];
	static int32_t dst_opt[128 + 2 * GUARD_WORDS];
	level_multiplier_func fn_ref = ref_level_multiplier_find_proc_func(fmt);
	level_multiplier_func fn_opt = level_multiplier_find_proc_func(fmt);
	size_t g, i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);

	for (g = 0; g < ARRAY_SIZE(gains); g++) {
		struct processing_module mod;
		struct level_multiplier_comp_data cd;
		struct mock_source msrc_ref = { .base = { .ops = &mock_src_ops } };
		struct mock_source msrc_opt = { .base = { .ops = &mock_src_ops } };
		struct mock_sink msnk_ref = { .base = { .ops = &mock_snk_ops } };
		struct mock_sink msnk_opt = { .base = { .ops = &mock_snk_ops } };
		size_t buf_samples = 97;

		setup_mock_mod(&mod, &cd, gains[g], 2, sizeof(int32_t));
		for (i = 0; i < buf_samples; i++)
			src_buf[i] = is_s24 ? gen_s24(i) : gen_s32(i);
		for (i = 0; i < ARRAY_SIZE(dst_ref); i++) {
			dst_ref[i] = GUARD_S32;
			dst_opt[i] = GUARD_S32;
		}

		msrc_ref.buf_start = src_buf;
		msrc_ref.buf_bytes = buf_samples * sizeof(int32_t);
		msrc_ref.offset_bytes = 53 * sizeof(int32_t);
		msrc_opt = msrc_ref;

		msnk_ref.buf_start = dst_ref + GUARD_WORDS;
		msnk_ref.buf_bytes = buf_samples * sizeof(int32_t);
		msnk_ref.offset_bytes = 67 * sizeof(int32_t);

		msnk_opt.buf_start = dst_opt + GUARD_WORDS;
		msnk_opt.buf_bytes = buf_samples * sizeof(int32_t);
		msnk_opt.offset_bytes = 67 * sizeof(int32_t);

		zassert_equal(fn_ref(&mod, &msrc_ref.base, &msnk_ref.base, 37), 0);
		zassert_equal(fn_opt(&mod, &msrc_opt.base, &msnk_opt.base, 37), 0);

		for (i = 0; i < ARRAY_SIZE(dst_ref); i++)
			zassert_equal(dst_opt[i], dst_ref[i],
				      "lm fmt=%d gain=0x%x idx=%zu: opt=0x%x ref=0x%x",
				      fmt, gains[g], i, dst_opt[i], dst_ref[i]);
	}
}

ZTEST(mixer_dcblock_level_simd, test_level_multiplier_s24_s32_bit_exact)
{
	rng_state = 0x88889999U;
	verify_lm_s32_fmt(SOF_IPC_FRAME_S24_4LE, true);
	verify_lm_s32_fmt(SOF_IPC_FRAME_S32_LE, false);
}

ZTEST(mixer_dcblock_level_simd, test_level_multiplier_s24_int32_min_overflow)
{
	static const int32_t in_vals[14] = {
		INT24_MINVALUE, (int32_t)0xaa800000, INT24_MAXVALUE, 0,
		INT24_MINVALUE,
		(int32_t)0xaa800000, 1, -1,
		INT24_MINVALUE, INT24_MAXVALUE, (int32_t)0x557fffff, -1,
		INT24_MINVALUE, (int32_t)0xaa800000
	};
	static const int32_t expected[14] = {
		INT24_MAXVALUE, INT24_MAXVALUE, INT24_MINVALUE, 0,
		INT24_MAXVALUE,
		INT24_MAXVALUE, -256, 256,
		INT24_MAXVALUE, INT24_MINVALUE, INT24_MINVALUE, 256,
		INT24_MAXVALUE, INT24_MAXVALUE
	};
	static int32_t src_buf[17];
	static int32_t dst_opt[17 + 2 * GUARD_WORDS];
	level_multiplier_func fn_opt = level_multiplier_find_proc_func(SOF_IPC_FRAME_S24_4LE);
	struct processing_module mod;
	struct level_multiplier_comp_data cd;
	struct mock_source msrc = { .base = { .ops = &mock_src_ops } };
	struct mock_sink msnk = { .base = { .ops = &mock_snk_ops } };
	const size_t buf_samples = ARRAY_SIZE(src_buf);
	const size_t s_off = 9;
	const size_t d_off = 12;
	size_t i;

	zassert_not_null(fn_opt);
	setup_mock_mod(&mod, &cd, INT32_MIN, 2, sizeof(int32_t));

	memset(src_buf, 0, sizeof(src_buf));
	for (i = 0; i < ARRAY_SIZE(in_vals); i++)
		src_buf[(s_off + i) % buf_samples] = in_vals[i];

	for (i = 0; i < ARRAY_SIZE(dst_opt); i++)
		dst_opt[i] = GUARD_S32;

	msrc.buf_start = src_buf;
	msrc.buf_bytes = buf_samples * sizeof(int32_t);
	msrc.offset_bytes = s_off * sizeof(int32_t);

	msnk.buf_start = dst_opt + GUARD_WORDS;
	msnk.buf_bytes = buf_samples * sizeof(int32_t);
	msnk.offset_bytes = d_off * sizeof(int32_t);

	/* 7 stereo frames = 14 samples across wraps: NEON 4-wide blocks + scalar tails */
	zassert_equal(fn_opt(&mod, &msrc.base, &msnk.base, 7), 0);

	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		int32_t got = dst_opt[GUARD_WORDS + ((d_off + i) % buf_samples)];

		zassert_equal(got, expected[i],
			      "lm_s24 INT32_MIN idx=%zu: got=0x%x expected=0x%x",
			      i, got, expected[i]);
	}

	for (i = 0; i < GUARD_WORDS; i++) {
		zassert_equal(dst_opt[i], GUARD_S32, "leading guard corrupted at %zu", i);
		zassert_equal(dst_opt[GUARD_WORDS + buf_samples + i], GUARD_S32,
			      "trailing guard corrupted at %zu", i);
	}
}

#if CONFIG_FORMAT_FLOAT
ZTEST(mixer_dcblock_level_simd, test_level_multiplier_float_bit_exact)
{
	static float src_buf[100];
	static float dst_ref[100];
	static float dst_opt[100];
	level_multiplier_func fn_ref = ref_level_multiplier_find_proc_func(SOF_IPC_FRAME_FLOAT);
	level_multiplier_func fn_opt = level_multiplier_find_proc_func(SOF_IPC_FRAME_FLOAT);
	struct processing_module mod;
	struct level_multiplier_comp_data cd;
	struct mock_source msrc_ref = { .base = { .ops = &mock_src_ops } };
	struct mock_source msrc_opt = { .base = { .ops = &mock_src_ops } };
	struct mock_sink msnk_ref = { .base = { .ops = &mock_snk_ops } };
	struct mock_sink msnk_opt = { .base = { .ops = &mock_snk_ops } };
	size_t i;

	zassert_not_null(fn_ref);
	zassert_not_null(fn_opt);
	rng_state = 0x9999aaaaU;

	setup_mock_mod(&mod, &cd, 0x00c00000, 2, sizeof(float));
	for (i = 0; i < 97; i++)
		src_buf[i] = gen_f32(i);
	memset(dst_ref, 0, sizeof(dst_ref));
	memset(dst_opt, 0, sizeof(dst_opt));

	msrc_ref.buf_start = src_buf;
	msrc_ref.buf_bytes = 97 * sizeof(float);
	msrc_ref.offset_bytes = 41 * sizeof(float);
	msrc_opt = msrc_ref;

	msnk_ref.buf_start = dst_ref;
	msnk_ref.buf_bytes = 97 * sizeof(float);
	msnk_ref.offset_bytes = 59 * sizeof(float);
	msnk_opt.buf_start = dst_opt;
	msnk_opt.buf_bytes = 97 * sizeof(float);
	msnk_opt.offset_bytes = 59 * sizeof(float);

	zassert_equal(fn_ref(&mod, &msrc_ref.base, &msnk_ref.base, 35), 0);
	zassert_equal(fn_opt(&mod, &msrc_opt.base, &msnk_opt.base, 35), 0);

	zassert_mem_equal(dst_opt, dst_ref, sizeof(dst_ref), "lm_float mismatch");
}
#endif

ZTEST_SUITE(mixer_dcblock_level_simd, NULL, NULL, NULL, NULL, NULL);
