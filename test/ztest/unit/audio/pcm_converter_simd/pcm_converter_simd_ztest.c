// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Cross-architecture side-by-side bit-exactness verification for ARM and
 * RISC-V SIMD PCM converters against pcm_converter_generic.c.
 */

#include <zephyr/ztest.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/format.h>
#include <sof/audio/pcm_converter.h>
#include <ipc/stream.h>

#include <stdint.h>
#include <string.h>

#include "ref_kernel.h"

#if !defined(PCM_CONVERTER_ARM_SIMD) && !defined(PCM_CONVERTER_RISCV_SIMD)
#error "pcm_converter_simd ztest requires PCM_CONVERTER_ARM_SIMD or PCM_CONVERTER_RISCV_SIMD"
#endif

#define MAX_SAMPLES	128
#define BUF_BYTES	(MAX_SAMPLES * 4 + 64)
#define GUARD_BYTE	0xA5U

/* Standalone cir_buf_copy() used by just_copy_*() in pcm_converter.c */
void cir_buf_copy(const void *src, const void *src_addr, const void *src_end, void *dst,
		  void *dst_addr, void *dst_end, size_t byte_size)
{
	const uint8_t *in = src;
	uint8_t *out = dst;
	size_t bytes = byte_size;

	while (bytes) {
		size_t bytes_src = cir_buf_bytes_without_wrap(in, src_end);
		size_t bytes_dst = cir_buf_bytes_without_wrap(out, dst_end);
		size_t chunk = MIN(bytes, MIN(bytes_src, bytes_dst));

		memcpy(out, in, chunk);
		in = source_cir_buf_wrap(in + chunk, src_addr, src_end);
		out = cir_buf_wrap(out + chunk, dst_addr, dst_end);
		bytes -= chunk;
	}
}

static uint32_t rnd_state = 0x13579bdfU;

static uint32_t rnd_next(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return rnd_state;
}

static const int32_t edge32[] = {
	0, 1, -1, 0x7f, -0x80, 0x80, -0x81,
	0x7fff, -0x8000, 0x8000, -0x8001,
	0x007fffff, -0x00800000, 0x007fff80, 0x007fff7f,
	(int32_t)0xff800000U, (int32_t)0x017fffffU, (int32_t)0xfe800000U,
	0x7fff7fff, 0x7fff8000, 0x7fffff7f, 0x7fffff80,
	0x7ffffe80, 0x7ffffe7f, INT32_MAX, INT32_MIN, INT32_MIN + 1,
};

static size_t fmt_sample_bytes(enum sof_ipc_frame fmt)
{
	switch (fmt) {
	case SOF_IPC_FRAME_U8:
	case SOF_IPC_FRAME_A_LAW:
	case SOF_IPC_FRAME_MU_LAW:
		return 1;
	case SOF_IPC_FRAME_S16_LE:
		return 2;
	case SOF_IPC_FRAME_S24_3LE:
		return 3;
	default:
		return 4;
	}
}

static pcm_converter_func find_ref_func(enum sof_ipc_frame in, enum sof_ipc_frame out)
{
	size_t i;

	for (i = 0; i < ref_pcm_func_count; i++) {
		if (ref_pcm_func_map[i].source == in && ref_pcm_func_map[i].sink == out)
			return ref_pcm_func_map[i].func;
	}

	return NULL;
}

static pcm_converter_func find_ref_vc_func(enum sof_ipc_frame src, enum sof_ipc_frame vsrc,
					   enum sof_ipc_frame snk, enum sof_ipc_frame vsnk)
{
	size_t i;

	for (i = 0; i < ref_pcm_func_vc_count; i++) {
		if (ref_pcm_func_vc_map[i].source == src &&
		    ref_pcm_func_vc_map[i].valid_src_bits == vsrc &&
		    ref_pcm_func_vc_map[i].sink == snk &&
		    ref_pcm_func_vc_map[i].valid_sink_bits == vsnk) {
			return ref_pcm_func_vc_map[i].func;
		}
	}

	return NULL;
}

static uint8_t src_buf[BUF_BYTES] __aligned(16);
static uint8_t dst_simd[BUF_BYTES] __aligned(16);
static uint8_t dst_ref[BUF_BYTES] __aligned(16);

static void fill_source(size_t sample_bytes, size_t buf_samples)
{
	size_t i;

	if (sample_bytes == 4) {
		int32_t *p = (int32_t *)src_buf;

		for (i = 0; i < buf_samples; i++)
			p[i] = (i < ARRAY_SIZE(edge32)) ? edge32[i] : (int32_t)rnd_next();
	} else if (sample_bytes == 2) {
		int16_t *p = (int16_t *)src_buf;

		for (i = 0; i < buf_samples; i++) {
			p[i] = (i < ARRAY_SIZE(edge32)) ? (int16_t)edge32[i] :
				(int16_t)rnd_next();
		}
	} else {
		for (i = 0; i < buf_samples * sample_bytes; i++)
			src_buf[i] = (uint8_t)rnd_next();
	}
}

static void compare_conversion(pcm_converter_func simd_fn, pcm_converter_func ref_fn,
			       size_t in_bytes, size_t out_bytes, const char *label)
{
	static const size_t lengths[] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 63, 64 };
	static const size_t offsets[] = { 0, 1, 2, 3, 59 };
	const size_t ring_samples = 64;
	const size_t src_ring_bytes = ring_samples * in_bytes;
	const size_t dst_ring_bytes = ring_samples * out_bytes;
	size_t li, oi;

	zassert_not_null(simd_fn, "%s: missing SIMD converter", label);
	zassert_not_null(ref_fn, "%s: missing generic converter", label);

	fill_source(in_bytes, ring_samples);

	for (li = 0; li < ARRAY_SIZE(lengths); li++) {
		const size_t n = lengths[li];

		for (oi = 0; oi < ARRAY_SIZE(offsets); oi++) {
			const size_t s_off = offsets[oi] % ring_samples;
			const size_t d_off = offsets[(oi + 1) % ARRAY_SIZE(offsets)] % ring_samples;
			struct cir_buf_source csrc = {
				.buf_start = src_buf,
				.buf_end = src_buf + src_ring_bytes,
				.ptr = src_buf + s_off * in_bytes,
			};
			struct cir_buf_sink csnk_ref = {
				.buf_start = dst_ref,
				.buf_end = dst_ref + dst_ring_bytes,
				.ptr = dst_ref + d_off * out_bytes,
			};
			struct cir_buf_sink csnk_simd = {
				.buf_start = dst_simd,
				.buf_end = dst_simd + dst_ring_bytes,
				.ptr = dst_simd + d_off * out_bytes,
			};
			int rc_ref, rc_simd;

			memset(dst_ref, GUARD_BYTE, sizeof(dst_ref));
			memset(dst_simd, GUARD_BYTE, sizeof(dst_simd));

			rc_ref = ref_fn(&csrc, 1, &csnk_ref, 1, n, DUMMY_CHMAP);
			rc_simd = simd_fn(&csrc, 1, &csnk_simd, 1, n, DUMMY_CHMAP);

			zassert_equal(rc_simd, rc_ref, "%s n=%zu off=%zu/%zu: rc mismatch",
				      label, n, s_off, d_off);
			zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
					  "%s n=%zu off=%zu/%zu: output mismatch",
					  label, n, s_off, d_off);
		}
	}
}

ZTEST(pcm_converter_simd_suite, test_pcm_func_map_bit_exact)
{
	static const struct {
		enum sof_ipc_frame src;
		enum sof_ipc_frame dst;
		const char *name;
	} pairs[] = {
		{ SOF_IPC_FRAME_U8, SOF_IPC_FRAME_S32_LE, "u8->s32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_U8, "s32->u8" },
		{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S24_4LE, "s16->s24" },
		{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S16_LE, "s24->s16" },
		{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE, "s16->s32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, "s32->s16" },
		{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_S32_LE, "s24->s32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, "s32->s24" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE_MSB, "s32->s24_msb" },
		{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, "s16->s16" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, "s32->s32" },
	};
	size_t i;

	rnd_state = 0x13579bdfU;

	for (i = 0; i < ARRAY_SIZE(pairs); i++) {
		pcm_converter_func simd_fn = pcm_get_conversion_function(pairs[i].src,
									 pairs[i].dst);
		pcm_converter_func ref_fn = find_ref_func(pairs[i].src, pairs[i].dst);

		compare_conversion(simd_fn, ref_fn, fmt_sample_bytes(pairs[i].src),
				   fmt_sample_bytes(pairs[i].dst), pairs[i].name);
	}
}

ZTEST(pcm_converter_simd_suite, test_pcm_vc_map_bit_exact)
{
	static const struct {
		enum sof_ipc_frame src;
		enum sof_ipc_frame vsrc;
		enum sof_ipc_frame dst;
		enum sof_ipc_frame vdst;
		const char *name;
	} pairs[] = {
		{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, "s16_c16->s16_c32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		  SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE, "s16_c32->s16_c16" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE, "s16_c32->s32_c32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S32_LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, "s32_c32->s16_c32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, "s16_c32->s24_c32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S16_LE, "s24_c32->s16_c32" },
		{ SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_3LE,
		  SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE, "s24_c24->s24_c32" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		  SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_4LE, "s24_c32->s24_c24" },
	};
	size_t i;

	rnd_state = 0x2468ace1U;

	for (i = 0; i < ARRAY_SIZE(pairs); i++) {
		pcm_converter_func simd_fn = pcm_get_conversion_vc_function(
			pairs[i].src, pairs[i].vsrc, pairs[i].dst, pairs[i].vdst, 0, 0);
		pcm_converter_func ref_fn = find_ref_vc_func(
			pairs[i].src, pairs[i].vsrc, pairs[i].dst, pairs[i].vdst);

		compare_conversion(simd_fn, ref_fn, fmt_sample_bytes(pairs[i].src),
				   fmt_sample_bytes(pairs[i].dst), pairs[i].name);
	}
}

#if CONFIG_PCM_CONVERTER_FORMAT_FLOAT
ZTEST(pcm_converter_simd_suite, test_pcm_float_conversions)
{
	/*
	 * Include rounding-boundary inputs just below +-0.5 LSB for s16, s24,
	 * and s32 (e.g. 0x1.fffffep-17f * 32768.0f = 0x1.fffffep-2f where
	 * binary32 +0.5f rounds to 1.0f) across both vector blocks and tails.
	 */
	static const float f_in[21] = {
		0.0f, -0.0f, 0.25f, -0.25f, 0.5f, -0.5f, 0.75f, -0.75f,
		0.9999f, -0.9999f, 1.0f, -1.0f, 1.5f, -1.5f,
		0x1.fffffep-17f, -0x1.fffffep-17f,
		0x1.fffffep-25f, -0x1.fffffep-25f,
		0x1.fffffep-33f, -0x1.fffffep-33f,
		0x1.fffffep-17f,
	};
	static const struct {
		enum sof_ipc_frame src;
		enum sof_ipc_frame dst;
		const char *name;
	} int_to_f[] = {
		{ SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_FLOAT, "s16->f" },
		{ SOF_IPC_FRAME_S24_4LE, SOF_IPC_FRAME_FLOAT, "s24->f" },
		{ SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_FLOAT, "s32->f" },
	};
	static const struct {
		enum sof_ipc_frame dst;
		const char *name;
	} f_to_int[] = {
		{ SOF_IPC_FRAME_S16_LE, "f->s16" },
		{ SOF_IPC_FRAME_S24_4LE, "f->s24" },
		{ SOF_IPC_FRAME_S32_LE, "f->s32" },
	};
	size_t i, off;

	rnd_state = 0x55aa33ccU;
	for (i = 0; i < ARRAY_SIZE(int_to_f); i++) {
		pcm_converter_func simd_fn = pcm_get_conversion_function(int_to_f[i].src,
									 int_to_f[i].dst);
		pcm_converter_func ref_fn = find_ref_func(int_to_f[i].src, int_to_f[i].dst);

		compare_conversion(simd_fn, ref_fn, fmt_sample_bytes(int_to_f[i].src),
				   sizeof(float), int_to_f[i].name);
	}

	for (i = 0; i < ARRAY_SIZE(f_to_int); i++) {
		const size_t out_bytes = fmt_sample_bytes(f_to_int[i].dst);
		pcm_converter_func simd_fn = pcm_get_conversion_function(SOF_IPC_FRAME_FLOAT,
									 f_to_int[i].dst);
		pcm_converter_func ref_fn = find_ref_func(SOF_IPC_FRAME_FLOAT, f_to_int[i].dst);

		zassert_not_null(simd_fn, "%s: missing SIMD converter", f_to_int[i].name);
		zassert_not_null(ref_fn, "%s: missing ref converter", f_to_int[i].name);

		for (off = 0; off < 4; off++) {
			struct cir_buf_source csrc = {
				.buf_start = f_in,
				.buf_end = f_in + ARRAY_SIZE(f_in),
				.ptr = f_in + off,
			};
			struct cir_buf_sink csnk_ref = {
				.buf_start = dst_ref,
				.buf_end = dst_ref + ARRAY_SIZE(f_in) * out_bytes,
				.ptr = dst_ref + off * out_bytes,
			};
			struct cir_buf_sink csnk_simd = {
				.buf_start = dst_simd,
				.buf_end = dst_simd + ARRAY_SIZE(f_in) * out_bytes,
				.ptr = dst_simd + off * out_bytes,
			};
			int rc_ref, rc_simd;

			memset(dst_ref, GUARD_BYTE, sizeof(dst_ref));
			memset(dst_simd, GUARD_BYTE, sizeof(dst_simd));
			rc_ref = ref_fn(&csrc, 1, &csnk_ref, 1, ARRAY_SIZE(f_in), DUMMY_CHMAP);
			rc_simd = simd_fn(&csrc, 1, &csnk_simd, 1, ARRAY_SIZE(f_in), DUMMY_CHMAP);
			zassert_equal(rc_ref, (int)ARRAY_SIZE(f_in),
				      "%s off=%zu: ref rc=%d", f_to_int[i].name, off, rc_ref);
			zassert_equal(rc_simd, rc_ref,
				      "%s off=%zu: simd rc=%d ref=%d",
				      f_to_int[i].name, off, rc_simd, rc_ref);
			zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
					  "%s off=%zu: output mismatch", f_to_int[i].name, off);
		}
#if CONFIG_FPU
		/* Verify positive/negative overflow, +/-inf, and NaN saturation */
		{
			static const float f_ovf[7] = {
				2.0f, -2.0f, 1e20f, -1e20f,
				__builtin_inff(), -__builtin_inff(), 1e30f
			};
			struct cir_buf_source csrc = {
				.buf_start = f_ovf,
				.buf_end = f_ovf + ARRAY_SIZE(f_ovf),
				.ptr = f_ovf,
			};
			struct cir_buf_sink csnk_ref = {
				.buf_start = dst_ref,
				.buf_end = dst_ref + ARRAY_SIZE(f_ovf) * out_bytes,
				.ptr = dst_ref,
			};
			struct cir_buf_sink csnk_simd = {
				.buf_start = dst_simd,
				.buf_end = dst_simd + ARRAY_SIZE(f_ovf) * out_bytes,
				.ptr = dst_simd,
			};
			int rc_ref, rc_simd;

			memset(dst_ref, GUARD_BYTE, sizeof(dst_ref));
			memset(dst_simd, GUARD_BYTE, sizeof(dst_simd));
			rc_ref = ref_fn(&csrc, 1, &csnk_ref, 1, ARRAY_SIZE(f_ovf), DUMMY_CHMAP);
			rc_simd = simd_fn(&csrc, 1, &csnk_simd, 1, ARRAY_SIZE(f_ovf), DUMMY_CHMAP);
			zassert_equal(rc_ref, (int)ARRAY_SIZE(f_ovf),
				      "%s ovf: ref rc=%d", f_to_int[i].name, rc_ref);
			zassert_equal(rc_simd, rc_ref,
				      "%s ovf: simd rc=%d ref=%d",
				      f_to_int[i].name, rc_simd, rc_ref);
			zassert_mem_equal(dst_simd, dst_ref, sizeof(dst_ref),
					  "%s ovf: saturation mismatch", f_to_int[i].name);
		}
#if defined(PCM_CONVERTER_ARM_SIMD) || defined(PCM_CONVERTER_RISCV_SIMD)
		{
			const float f_nan[5] = {
				__builtin_nanf(""), __builtin_nanf(""), __builtin_nanf(""),
				__builtin_nanf(""), __builtin_nanf("")
			};
			uint8_t zeros[5 * 4];
			struct cir_buf_source csrc = {
				.buf_start = f_nan,
				.buf_end = f_nan + ARRAY_SIZE(f_nan),
				.ptr = f_nan,
			};
			struct cir_buf_sink csnk_simd = {
				.buf_start = dst_simd,
				.buf_end = dst_simd + ARRAY_SIZE(f_nan) * out_bytes,
				.ptr = dst_simd,
			};
			int rc_simd;

			memset(zeros, 0, sizeof(zeros));
			memset(dst_simd, GUARD_BYTE, sizeof(dst_simd));
			rc_simd = simd_fn(&csrc, 1, &csnk_simd, 1, ARRAY_SIZE(f_nan), DUMMY_CHMAP);
			zassert_equal(rc_simd, (int)ARRAY_SIZE(f_nan),
				      "%s nan: simd rc=%d", f_to_int[i].name, rc_simd);
			zassert_mem_equal(dst_simd, zeros, ARRAY_SIZE(f_nan) * out_bytes,
					  "%s nan: expected 0 output", f_to_int[i].name);
		}
#endif
#endif
	}
}
#endif

#if CONFIG_PCM_CONVERTER_FORMAT_S24_C24_AND_S24_C32
ZTEST(pcm_converter_simd_suite, test_pcm_link_gtw_wrap)
{
	pcm_converter_func simd_fn = pcm_get_conversion_vc_function(
		SOF_IPC_FRAME_S32_LE, SOF_IPC_FRAME_S24_4LE,
		SOF_IPC_FRAME_S24_3LE, SOF_IPC_FRAME_S24_3LE, 0, 0);
	static const int32_t s24_ring[4] = {
		0x00112233, 0x00445566, 0x00778899, 0x00aabbcc
	};
	uint16_t out_ring[6];
	struct cir_buf_source csrc = {
		.buf_start = s24_ring,
		.buf_end = s24_ring + ARRAY_SIZE(s24_ring),
		.ptr = s24_ring + 3,
	};
	struct cir_buf_sink csnk = {
		.buf_start = out_ring,
		.buf_end = out_ring + 3,
		.ptr = out_ring,
	};
	int rc;

	zassert_not_null(simd_fn, "link_gtw: missing converter");

#if defined(PCM_CONVERTER_ARM_SIMD) || defined(PCM_CONVERTER_RISCV_SIMD)
	/* Odd sample count must fail before writing any bytes */
	memset(out_ring, GUARD_BYTE, sizeof(out_ring));
	rc = simd_fn(&csrc, 1, &csnk, 1, 1, DUMMY_CHMAP);
	zassert_true(rc < 0, "link_gtw: odd sample count must return error");
	zassert_equal(out_ring[0], (uint16_t)((GUARD_BYTE << 8) | GUARD_BYTE),
		      "link_gtw: odd request must not write sink");

	/*
	 * Two samples with one sample before source wrap and exact 6-byte sink:
	 * s0 = 0x00aabbcc (ring[3]), s1 = 0x00112233 (ring[0]).
	 */
	memset(out_ring, GUARD_BYTE, sizeof(out_ring));
	rc = simd_fn(&csrc, 1, &csnk, 1, 2, DUMMY_CHMAP);
	zassert_equal(rc, 2, "link_gtw: src-wrap pair rc mismatch");
	zassert_equal(out_ring[0], 0xaabbU, "link_gtw: word 0 mismatch");
	zassert_equal(out_ring[1], 0xcc11U, "link_gtw: word 1 mismatch");
	zassert_equal(out_ring[2], 0x2233U, "link_gtw: word 2 mismatch");
	zassert_equal(out_ring[3], (uint16_t)((GUARD_BYTE << 8) | GUARD_BYTE),
		      "link_gtw: wrote past buf_end");

	/* Two samples wrapping sink mid-pair (2 bytes before sink end) */
	memset(out_ring, GUARD_BYTE, sizeof(out_ring));
	csrc.ptr = s24_ring;
	csnk.ptr = out_ring + 2;
	rc = simd_fn(&csrc, 1, &csnk, 1, 2, DUMMY_CHMAP);
	zassert_equal(rc, 2, "link_gtw: dst-wrap pair rc mismatch");
	zassert_equal(out_ring[2], 0x1122U, "link_gtw: dst-wrap word 0 mismatch");
	zassert_equal(out_ring[0], 0x3344U, "link_gtw: dst-wrap word 1 mismatch");
	zassert_equal(out_ring[1], 0x5566U, "link_gtw: dst-wrap word 2 mismatch");
	zassert_equal(out_ring[3], (uint16_t)((GUARD_BYTE << 8) | GUARD_BYTE),
		      "link_gtw: dst-wrap wrote past buf_end");
#else
	/* Contiguous pair check on generic target */
	memset(out_ring, GUARD_BYTE, sizeof(out_ring));
	csrc.ptr = s24_ring;
	rc = simd_fn(&csrc, 1, &csnk, 1, 2, DUMMY_CHMAP);
	zassert_equal(rc, 2, "link_gtw: generic pair rc mismatch");
	zassert_equal(out_ring[0], 0x1122U, "link_gtw: generic word 0 mismatch");
	zassert_equal(out_ring[1], 0x3344U, "link_gtw: generic word 1 mismatch");
	zassert_equal(out_ring[2], 0x5566U, "link_gtw: generic word 2 mismatch");
#endif
}
#endif

ZTEST_SUITE(pcm_converter_simd_suite, NULL, NULL, NULL, NULL, NULL);
