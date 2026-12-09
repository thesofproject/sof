// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Cross-architecture side-by-side bit-exactness verification for the ARM and
 * RISC-V SIMD up/down mixer kernels against up_down_mixer_generic.c.
 */

#include <zephyr/ztest.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "up_down_mixer.h"
#include "up_down_mixer_coef.h"
#include "ref_kernel.h"

#if !SOF_USE_ARM_SIMD(UP_DOWN_MIXER) && !SOF_USE_RISCV_SIMD(UP_DOWN_MIXER)
#error "up_down_mixer_simd ztest requires ARM or RISC-V SIMD kernel enabled"
#endif

#define VERIFY_MAX_FRAMES	64
#define VERIFY_GUARD_BASE	4
#define VERIFY_GUARD_WORD	0x5a5a5a5a

static uint32_t rnd_state = 0x2545f491U;

static uint32_t rnd_next(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return rnd_state;
}

static const int32_t edge32[] = {
	0, 1, -1, INT32_MIN, INT32_MAX, 0x8000, -0x8000, 0x40000000, -0x40000000,
	0x3fffffff, INT32_MIN + 1, 0x7ffffffe, 0x40000001, -0x40000001,
};

static int32_t rnd_sample(void)
{
	return (rnd_next() & 3U) ? (int32_t)rnd_next() :
		edge32[rnd_next() % ARRAY_SIZE(edge32)];
}

/* Standalone default matrix builder matching up_down_mixer.c for all 44 conversions */
static const struct {
	enum ipc4_channel_config cfg;
	uint8_t channels;
	uint8_t set;
} in_cfgs[] = {
	{ IPC4_CHANNEL_CONFIG_MONO, 1, 1U << CHANNEL_CENTER },
	{ IPC4_CHANNEL_CONFIG_DUAL_MONO, 2, (1U << CHANNEL_LEFT) | (1U << CHANNEL_RIGHT) },
	{ IPC4_CHANNEL_CONFIG_STEREO, 2, (1U << CHANNEL_LEFT) | (1U << CHANNEL_RIGHT) },
	{ IPC4_CHANNEL_CONFIG_2_POINT_1, 3,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_RIGHT) | (1U << CHANNEL_LFE) },
	{ IPC4_CHANNEL_CONFIG_3_POINT_0, 3,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_CENTER) | (1U << CHANNEL_RIGHT) },
	{ IPC4_CHANNEL_CONFIG_3_POINT_1, 4,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_CENTER) | (1U << CHANNEL_RIGHT) |
	  (1U << CHANNEL_LFE) },
	{ IPC4_CHANNEL_CONFIG_QUATRO, 4,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_RIGHT) |
	  (1U << CHANNEL_LEFT_SURROUND) | (1U << CHANNEL_RIGHT_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_4_POINT_0, 4,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_CENTER) | (1U << CHANNEL_RIGHT) |
	  (1U << CHANNEL_CENTER_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_5_POINT_0, 5,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_CENTER) | (1U << CHANNEL_RIGHT) |
	  (1U << CHANNEL_LEFT_SURROUND) | (1U << CHANNEL_RIGHT_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_5_POINT_1, 6,
	  (1U << CHANNEL_LEFT) | (1U << CHANNEL_CENTER) | (1U << CHANNEL_RIGHT) |
	  (1U << CHANNEL_LEFT_SURROUND) | (1U << CHANNEL_RIGHT_SURROUND) |
	  (1U << CHANNEL_LFE) },
	{ IPC4_CHANNEL_CONFIG_7_POINT_1, 8, 0xff },
};

static const enum ipc4_channel_config out_cfgs[] = {
	IPC4_CHANNEL_CONFIG_MONO,
	IPC4_CHANNEL_CONFIG_STEREO,
	IPC4_CHANNEL_CONFIG_5_POINT_1,
	IPC4_CHANNEL_CONFIG_7_POINT_1,
};

static void add_term(struct up_down_mixer_matrix *m, uint8_t out_slot, uint8_t in_slot,
		     int32_t coef)
{
	struct up_down_mixer_row *row = &m->rows[out_slot];

	if (!coef) {
		return;
	}
	row->in_slot[row->num_terms] = in_slot;
	row->coef[row->num_terms] = coef;
	row->num_terms++;
}

static const int32_t *mono_weights_for(enum ipc4_channel_config in_cfg)
{
	switch (in_cfg) {
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
		return udm_mono_3ch;
	case IPC4_CHANNEL_CONFIG_QUATRO:
		return udm_mono_quatro;
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		return udm_mono_4_0;
	case IPC4_CHANNEL_CONFIG_5_POINT_0:
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		return udm_mono_5ch;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return udm_mono_7_1;
	default:
		return udm_mono_2ch;
	}
}

static const int32_t *stereo_weights_for(enum ipc4_channel_config in_cfg)
{
	switch (in_cfg) {
	case IPC4_CHANNEL_CONFIG_2_POINT_1:
		return udm_stereo_2_1;
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
	case IPC4_CHANNEL_CONFIG_QUATRO:
		return udm_stereo_3ch;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return udm_stereo_7_1;
	default:
		return udm_stereo_4ch;
	}
}

static void build_default_matrix(struct up_down_mixer_matrix *m, size_t in_idx,
				 enum ipc4_channel_config out_cfg)
{
	const enum ipc4_channel_config in_cfg = in_cfgs[in_idx].cfg;
	const uint8_t in_set = in_cfgs[in_idx].set;
	uint8_t in_slot[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t out_slot[UP_DOWN_MIXER_MAX_CHANNELS];
	channel_map imap;
	channel_map omap;
	int ch;

	imap = create_channel_map(in_cfg);
	omap = create_channel_map(out_cfg);
	memset(m, 0, sizeof(*m));
	memset(in_slot, 0xff, sizeof(in_slot));
	memset(out_slot, 0xff, sizeof(out_slot));
	m->in_channels = in_cfgs[in_idx].channels;

	if (in_cfg == IPC4_CHANNEL_CONFIG_MONO) {
		in_slot[CHANNEL_CENTER] = 0;
	} else if (in_cfg == IPC4_CHANNEL_CONFIG_DUAL_MONO) {
		in_slot[CHANNEL_LEFT] = 0;
		in_slot[CHANNEL_RIGHT] = 1;
	} else {
		for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
			if (in_set & (1U << ch)) {
				in_slot[ch] = get_channel_location(imap, ch);
			}
		}
	}

	if (out_cfg == IPC4_CHANNEL_CONFIG_MONO) {
		m->out_channels = 1;
		out_slot[CHANNEL_CENTER] = 0;
	} else if (out_cfg == IPC4_CHANNEL_CONFIG_STEREO) {
		m->out_channels = 2;
		out_slot[CHANNEL_LEFT] = get_channel_location(omap, CHANNEL_LEFT);
		out_slot[CHANNEL_RIGHT] = get_channel_location(omap, CHANNEL_RIGHT);
	} else if (out_cfg == IPC4_CHANNEL_CONFIG_5_POINT_1) {
		m->out_channels = 6;
		for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
			if (ch != CHANNEL_LEFT_SIDE && ch != CHANNEL_RIGHT_SIDE) {
				out_slot[ch] = get_channel_location(omap, ch);
			}
		}
	} else {
		m->out_channels = 8;
		for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
			out_slot[ch] = get_channel_location(omap, ch);
		}
	}

	if (out_cfg == IPC4_CHANNEL_CONFIG_MONO) {
		if (in_cfg == IPC4_CHANNEL_CONFIG_MONO) {
			add_term(m, 0, 0, UDM_COEF_ONE);
		} else {
			const int32_t *w = mono_weights_for(in_cfg);

			for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
				if (in_set & (1U << ch)) {
					add_term(m, 0, in_slot[ch], w[ch]);
				}
			}
		}
	} else if (out_cfg == IPC4_CHANNEL_CONFIG_STEREO) {
		if (in_cfg == IPC4_CHANNEL_CONFIG_MONO) {
			add_term(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
			add_term(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		} else if (in_cfg == IPC4_CHANNEL_CONFIG_DUAL_MONO ||
			   in_cfg == IPC4_CHANNEL_CONFIG_STEREO) {
			add_term(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
			add_term(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		} else {
			const int32_t *w = stereo_weights_for(in_cfg);

			for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
				if (!(in_set & (1U << ch))) {
					continue;
				}
				if (ch == CHANNEL_LEFT || ch == CHANNEL_LEFT_SIDE) {
					add_term(m, out_slot[CHANNEL_LEFT], in_slot[ch], w[ch]);
				} else if (ch == CHANNEL_RIGHT || ch == CHANNEL_RIGHT_SURROUND ||
					   ch == CHANNEL_RIGHT_SIDE) {
					add_term(m, out_slot[CHANNEL_RIGHT], in_slot[ch], w[ch]);
				} else if (ch == CHANNEL_LEFT_SURROUND) {
					add_term(m, out_slot[CHANNEL_LEFT], in_slot[ch], w[ch]);
					if (in_cfg == IPC4_CHANNEL_CONFIG_4_POINT_0) {
						add_term(m, out_slot[CHANNEL_RIGHT],
							 in_slot[ch], w[ch]);
					}
				} else {
					add_term(m, out_slot[CHANNEL_LEFT], in_slot[ch], w[ch]);
					add_term(m, out_slot[CHANNEL_RIGHT], in_slot[ch], w[ch]);
				}
			}
		}
	} else if (in_cfg == IPC4_CHANNEL_CONFIG_MONO) {
		add_term(m, out_slot[CHANNEL_LEFT], 0, UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT], 0, UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_LEFT_SURROUND], 0, UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT_SURROUND], 0, UDM_COEF_ONE);
	} else if (in_cfg == IPC4_CHANNEL_CONFIG_DUAL_MONO ||
		   in_cfg == IPC4_CHANNEL_CONFIG_STEREO) {
		add_term(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
	} else if (in_cfg == IPC4_CHANNEL_CONFIG_4_POINT_0) {
		add_term(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_CENTER], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_LEFT_SURROUND],
			 in_slot[CHANNEL_CENTER_SURROUND], UDM_COEF_0_707);
		add_term(m, out_slot[CHANNEL_RIGHT_SURROUND],
			 in_slot[CHANNEL_CENTER_SURROUND], UDM_COEF_0_707);
	} else if (in_cfg == IPC4_CHANNEL_CONFIG_7_POINT_1 &&
		   out_cfg == IPC4_CHANNEL_CONFIG_5_POINT_1) {
		add_term(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_CENTER], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_LFE], in_slot[CHANNEL_LFE], UDM_COEF_ONE);
		add_term(m, out_slot[CHANNEL_LEFT_SURROUND],
			 in_slot[CHANNEL_LEFT_SURROUND], UDM_COEF_HALF);
		add_term(m, out_slot[CHANNEL_LEFT_SURROUND],
			 in_slot[CHANNEL_LEFT_SIDE], UDM_COEF_HALF);
		add_term(m, out_slot[CHANNEL_RIGHT_SURROUND],
			 in_slot[CHANNEL_RIGHT_SURROUND], UDM_COEF_HALF);
		add_term(m, out_slot[CHANNEL_RIGHT_SURROUND],
			 in_slot[CHANNEL_RIGHT_SIDE], UDM_COEF_HALF);
	} else {
		for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
			if (out_slot[ch] != 0xff && in_slot[ch] != 0xff) {
				add_term(m, out_slot[ch], in_slot[ch], UDM_COEF_ONE);
			}
		}
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		m->rows[ch].copy = m->rows[ch].num_terms == 1 &&
				   m->rows[ch].coef[0] == UDM_COEF_ONE;
	}
}

static int32_t in32[VERIFY_MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 8] __aligned(16);
static int32_t in24[VERIFY_MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 8] __aligned(16);
static int16_t in16[VERIFY_MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 8] __aligned(16);
static int32_t out_simd[VERIFY_GUARD_BASE + VERIFY_MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 8]
	__aligned(16);
static int32_t out_ref[VERIFY_GUARD_BASE + VERIFY_MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 8]
	__aligned(16);

static void check_output(const struct up_down_mixer_matrix *m, uint32_t frames,
			 uint32_t out_idx, uint32_t n_out, const char *fmt_name)
{
	uint32_t i;

	zassert_equal(out_simd[out_idx - 1], VERIFY_GUARD_WORD,
		      "%s %luch->%luch frames=%lu: leading guard overwritten",
		      fmt_name, (unsigned long)m->in_channels,
		      (unsigned long)m->out_channels, (unsigned long)frames);
	zassert_equal(out_simd[out_idx + n_out], VERIFY_GUARD_WORD,
		      "%s %luch->%luch frames=%lu: trailing guard overwritten",
		      fmt_name, (unsigned long)m->in_channels,
		      (unsigned long)m->out_channels, (unsigned long)frames);

	for (i = 0; i < n_out; i++) {
		zassert_equal(out_simd[out_idx + i], out_ref[out_idx + i],
			      "%s %luch->%luch frames=%lu idx=%lu: got=%ld exp=%ld",
			      fmt_name, (unsigned long)m->in_channels,
			      (unsigned long)m->out_channels, (unsigned long)frames,
			      (unsigned long)i, (long)out_simd[out_idx + i],
			      (long)out_ref[out_idx + i]);
	}
}

static void check_matrix(const struct up_down_mixer_matrix *m, uint32_t frames,
			 uint32_t in_off, uint32_t out_off)
{
	const uint32_t n_in = frames * m->in_channels;
	const uint32_t n_out = frames * m->out_channels;
	const uint32_t out_idx = VERIFY_GUARD_BASE + out_off;
	uint32_t i;

	for (i = 0; i < n_in; i++) {
		in32[in_off + i] = rnd_sample();
		in24[in_off + i] = rnd_sample();
		in16[in_off + i] = (int16_t)(rnd_sample() >> 16);
	}

	out_simd[out_idx - 1] = VERIFY_GUARD_WORD;
	out_simd[out_idx + n_out] = VERIFY_GUARD_WORD;
	ref_mix_s32(m, in32 + in_off, out_ref + out_idx, frames);
	up_down_mixer_mix_s32(m, in32 + in_off, out_simd + out_idx, frames);
	check_output(m, frames, out_idx, n_out, "s32");

	out_simd[out_idx - 1] = VERIFY_GUARD_WORD;
	out_simd[out_idx + n_out] = VERIFY_GUARD_WORD;
	ref_mix_s24(m, in24 + in_off, out_ref + out_idx, frames);
	up_down_mixer_mix_s24(m, in24 + in_off, out_simd + out_idx, frames);
	check_output(m, frames, out_idx, n_out, "s24");

	out_simd[out_idx - 1] = VERIFY_GUARD_WORD;
	out_simd[out_idx + n_out] = VERIFY_GUARD_WORD;
	ref_mix_s16(m, in16 + in_off, out_ref + out_idx, frames);
	up_down_mixer_mix_s16(m, in16 + in_off, out_simd + out_idx, frames);
	check_output(m, frames, out_idx, n_out, "s16");
}

ZTEST(up_down_mixer_simd_suite, test_default_matrices_bit_exact)
{
	static const uint32_t frame_lens[] = {
		1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 47, 64,
	};
	struct up_down_mixer_matrix m;
	size_t i, o, f;

	rnd_state = 0x2545f491U;

	for (i = 0; i < ARRAY_SIZE(in_cfgs); i++) {
		for (o = 0; o < ARRAY_SIZE(out_cfgs); o++) {
			build_default_matrix(&m, i, out_cfgs[o]);
			for (f = 0; f < ARRAY_SIZE(frame_lens); f++) {
				const uint32_t in_off = (f & 1U) ? 1U : 0U;
				const uint32_t out_off = (f & 2U) ? 1U : 0U;

				check_matrix(&m, frame_lens[f], in_off, out_off);
			}
		}
	}
}

ZTEST(up_down_mixer_simd_suite, test_random_saturating_matrices_bit_exact)
{
	struct up_down_mixer_matrix m;
	int k, r, t;

	rnd_state = 0x9e3779b9U;

	for (k = 0; k < 200; k++) {
		memset(&m, 0, sizeof(m));
		m.in_channels = 1 + (rnd_next() % UP_DOWN_MIXER_MAX_CHANNELS);
		m.out_channels = 1 + (rnd_next() % UP_DOWN_MIXER_MAX_CHANNELS);
		for (r = 0; r < (int)m.out_channels; r++) {
			struct up_down_mixer_row *row = &m.rows[r];

			row->num_terms = rnd_next() % (UP_DOWN_MIXER_MAX_CHANNELS + 1);
			for (t = 0; t < row->num_terms; t++) {
				row->in_slot[t] = rnd_next() % m.in_channels;
				row->coef[t] = rnd_sample();
			}
			row->copy = (row->num_terms == 1) && (rnd_next() & 1U);
		}
		check_matrix(&m, 1 + (rnd_next() % VERIFY_MAX_FRAMES),
			     (k & 1) ? 1U : 0U, (k & 2) ? 1U : 0U);
	}
}

ZTEST(up_down_mixer_simd_suite, test_rounding_ties_and_saturation_edges)
{
	static const int32_t ties[] = {
		1, -1, 3, -3, INT32_MAX, INT32_MIN, 2, -2,
	};
	struct up_down_mixer_matrix m;

	/* Exact half-away-from-zero tie breaking on x * 0.5 */
	memset(&m, 0, sizeof(m));
	m.in_channels = 1;
	m.out_channels = 1;
	m.rows[0].num_terms = 1;
	m.rows[0].in_slot[0] = 0;
	m.rows[0].coef[0] = 0x40000000;
	memcpy(in32, ties, sizeof(ties));
	ref_mix_s32(&m, in32, out_ref, ARRAY_SIZE(ties));
	up_down_mixer_mix_s32(&m, in32, out_simd, ARRAY_SIZE(ties));
	zassert_mem_equal(out_simd, out_ref, sizeof(ties),
			  "rounding ties mismatch against generic reference");

	/* (-1) x (-1) followed by -0.5 * INT32_MAX / INT32_MIN */
	memset(&m, 0, sizeof(m));
	m.in_channels = 2;
	m.out_channels = 1;
	m.rows[0].num_terms = 2;
	m.rows[0].in_slot[0] = 0;
	m.rows[0].coef[0] = INT32_MIN;
	m.rows[0].in_slot[1] = 1;
	m.rows[0].coef[1] = -0x40000000;
	in32[0] = INT32_MIN;
	in32[1] = INT32_MAX;
	in32[2] = INT32_MIN;
	in32[3] = INT32_MIN;
	ref_mix_s32(&m, in32, out_ref, 2);
	up_down_mixer_mix_s32(&m, in32, out_simd, 2);
	zassert_mem_equal(out_simd, out_ref, 2 * sizeof(int32_t),
			  "(-1)x(-1) saturation edge mismatch");

	/* Zero-frame calls must not write to the output buffer */
	out_simd[0] = VERIFY_GUARD_WORD;
	up_down_mixer_mix_s32(&m, in32, out_simd, 0);
	up_down_mixer_mix_s24(&m, in24, out_simd, 0);
	up_down_mixer_mix_s16(&m, in16, out_simd, 0);
	zassert_equal(out_simd[0], VERIFY_GUARD_WORD,
		      "zero-frame mix modified output buffer");
}

ZTEST_SUITE(up_down_mixer_simd_suite, NULL, NULL, NULL, NULL, NULL);
