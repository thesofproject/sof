// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * Up/down mixer unit tests: the default matrices of all 44 conversions, the
 * generic mix kernel against an independent reference, saturation and
 * rounding, 16-bit input, channel maps, custom coefficients, and the module
 * processing frames that wrap around the circular buffers.
 */

#include <zephyr/ztest.h>

#include <rtos/sof.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/lib/uuid.h>
#include <ipc/stream.h>
#include <ipc4/base-config.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "up_down_mixer.h"
#include "up_down_mixer_expected.h"

#define TEST_RATE	48000
#define MAX_FRAMES	64

static const enum ipc4_channel_config in_cfgs[] = {
	IPC4_CHANNEL_CONFIG_MONO, IPC4_CHANNEL_CONFIG_DUAL_MONO, IPC4_CHANNEL_CONFIG_STEREO,
	IPC4_CHANNEL_CONFIG_2_POINT_1, IPC4_CHANNEL_CONFIG_3_POINT_0,
	IPC4_CHANNEL_CONFIG_3_POINT_1, IPC4_CHANNEL_CONFIG_QUATRO,
	IPC4_CHANNEL_CONFIG_4_POINT_0, IPC4_CHANNEL_CONFIG_5_POINT_0,
	IPC4_CHANNEL_CONFIG_5_POINT_1, IPC4_CHANNEL_CONFIG_7_POINT_1,
};

static const enum ipc4_channel_config out_cfgs[] = {
	IPC4_CHANNEL_CONFIG_MONO, IPC4_CHANNEL_CONFIG_STEREO,
	IPC4_CHANNEL_CONFIG_5_POINT_1, IPC4_CHANNEL_CONFIG_7_POINT_1,
};

static uint32_t channels_of(enum ipc4_channel_config cfg)
{
	switch (cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		return 1;
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
	case IPC4_CHANNEL_CONFIG_STEREO:
		return 2;
	case IPC4_CHANNEL_CONFIG_2_POINT_1:
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
		return 3;
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
	case IPC4_CHANNEL_CONFIG_QUATRO:
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		return 4;
	case IPC4_CHANNEL_CONFIG_5_POINT_0:
		return 5;
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		return 6;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return 8;
	default:
		return 0;
	}
}

static struct ipc4_audio_format test_fmt(enum ipc4_channel_config cfg, uint32_t depth,
					 channel_map map)
{
	return (struct ipc4_audio_format){
		.sampling_frequency = TEST_RATE,
		.depth = depth,
		.ch_map = map,
		.ch_cfg = cfg,
		.interleaving_style = IPC4_CHANNELS_INTERLEAVED,
		.channels_count = channels_of(cfg),
		.valid_bit_depth = depth,
		.s_type = IPC4_TYPE_SIGNED_INTEGER,
	};
}

static int build_default(struct up_down_mixer_matrix *m, enum ipc4_channel_config in,
			 uint32_t depth, enum ipc4_channel_config out)
{
	struct ipc4_audio_format fmt = test_fmt(in, depth, create_channel_map(in));

	return up_down_mixer_build_matrix(m, &fmt, out, create_channel_map(out), NULL);
}

static uint32_t rnd_state = 0x2545f491;

static uint32_t rnd(void)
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
	return (rnd() & 3) ? (int32_t)rnd() : edge32[rnd() % ARRAY_SIZE(edge32)];
}

/* 64-bit saturating add */
static int64_t ref_sat_add(int64_t a, int64_t b)
{
	int64_t r;

	if (__builtin_add_overflow(a, b, &r)) {
		return b > 0 ? INT64_MAX : INT64_MIN;
	}

	return r;
}

/*
 * Independent reference of one output sample: each exact product x * c * 2
 * is added to a 64-bit saturating accumulator (as x * c, twice, which
 * saturates the same way and cannot overflow on its own), then the sum is
 * rounded to 32 bits half away from zero and saturated.
 */
static int32_t ref_sample(const struct up_down_mixer_row *row, const int32_t *x)
{
	int64_t acc = 0;
	uint64_t mag;
	int64_t r;
	int t;

	if (row->copy) {
		return x[row->in_slot[0]];
	}

	for (t = 0; t < row->num_terms; t++) {
		const int64_t p = (int64_t)x[row->in_slot[t]] * row->coef[t];

		acc = ref_sat_add(ref_sat_add(acc, p), p);
	}

	if (acc >= 0) {
		mag = (uint64_t)acc;
		r = (int64_t)((mag >> 32) + ((mag >> 31) & 1));
	} else {
		mag = (uint64_t)(-(acc + 1)) + 1;
		r = -(int64_t)((mag >> 32) + ((mag >> 31) & 1));
	}

	if (r > INT32_MAX) {
		return INT32_MAX;
	}
	if (r < INT32_MIN) {
		return INT32_MIN;
	}

	return (int32_t)r;
}

static void ref_mix(const struct up_down_mixer_matrix *m, const int32_t *in, int32_t *out,
		    uint32_t frames)
{
	uint32_t n, r;

	for (n = 0; n < frames; n++) {
		for (r = 0; r < m->out_channels; r++) {
			out[n * m->out_channels + r] =
				ref_sample(&m->rows[r], in + n * m->in_channels);
		}
	}
}

/* Check a mix of random and edge input against the reference, 16, 24 and 32-bit */
static void check_kernel(const struct up_down_mixer_matrix *m, uint32_t frames)
{
	static int32_t in32[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	static int32_t in24[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	static int16_t in16[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	static int32_t wide[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	static int32_t wide24[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	static int32_t out[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS + 1];
	static int32_t ref[MAX_FRAMES * UP_DOWN_MIXER_MAX_CHANNELS];
	const uint32_t n_in = frames * m->in_channels;
	const uint32_t n_out = frames * m->out_channels;
	uint32_t i;

	for (i = 0; i < n_in; i++) {
		in32[i] = rnd_sample();
		in16[i] = (int16_t)(rnd_sample() >> 16);
		wide[i] = in16[i] * 65536;
		/* random top byte: the 24-bit kernel ignores it */
		in24[i] = rnd_sample();
		wide24[i] = (int32_t)((uint32_t)in24[i] << 8);
	}

	out[n_out] = 0x5a5a5a5a;
	up_down_mixer_mix_s32(m, in32, out, frames);
	ref_mix(m, in32, ref, frames);
	zassert_mem_equal(out, ref, n_out * sizeof(int32_t), "32-bit mix differs");
	zassert_equal(out[n_out], 0x5a5a5a5a, "32-bit mix wrote past the output");

	up_down_mixer_mix_s24(m, in24, out, frames);
	ref_mix(m, wide24, ref, frames);
	zassert_mem_equal(out, ref, n_out * sizeof(int32_t), "24-bit mix differs");
	zassert_equal(out[n_out], 0x5a5a5a5a, "24-bit mix wrote past the output");

	up_down_mixer_mix_s16(m, in16, out, frames);
	ref_mix(m, wide, ref, frames);
	zassert_mem_equal(out, ref, n_out * sizeof(int32_t), "16-bit mix differs");
	zassert_equal(out[n_out], 0x5a5a5a5a, "16-bit mix wrote past the output");
}

/* Slot of an expected-table channel in the default map of a configuration */
static int exp_slot(enum ipc4_channel_config cfg, int ch)
{
	if (ch == POS0) {
		return 0;
	}
	if (ch == POS1) {
		return 1;
	}

	return get_channel_location(create_channel_map(cfg), ch);
}

/* Check one row of a default matrix against the expected terms */
static void check_row(const struct exp_pair *e, const struct up_down_mixer_matrix *m, int r)
{
	const struct up_down_mixer_row *row = &m->rows[r];
	int64_t sum = 0;
	int expected = 0;
	size_t k;
	int t;

	for (k = 0; e->terms[k].w != 0.0; k++) {
		const struct exp_term *x = &e->terms[k];
		const int in_slot = exp_slot(e->in, x->in);
		const int64_t want = (int64_t)(x->w * 2147483648.0);
		bool found = false;

		if (exp_slot(e->out, x->out) != r) {
			continue;
		}
		expected++;

		for (t = 0; t < row->num_terms; t++) {
			const int64_t diff = (int64_t)row->coef[t] - want;

			if (row->in_slot[t] == in_slot && diff < 8192 && diff > -8192) {
				found = true;
			}
		}
		zassert_true(found, "in %d out %d: no term %d -> slot %d", e->in, e->out, x->in, r);
		if (x->w == 1.0) {
			zassert_true(row->copy, "in %d out %d slot %d: no copy", e->in, e->out, r);
			zassert_equal(row->coef[0], INT32_MAX);
		}
	}

	zassert_equal(row->num_terms, expected, "in %d out %d slot %d: %d terms, expected %d",
		      e->in, e->out, r, row->num_terms, expected);

	/* no output can overflow before the final saturation */
	for (t = 0; t < row->num_terms; t++) {
		sum += row->coef[t] < 0 ? -(int64_t)row->coef[t] : row->coef[t];
	}
	zassert_true(sum <= 0x80000000LL, "in %d out %d slot %d: row sum %lld above 1.0",
		     e->in, e->out, r, (long long)sum);
}

ZTEST(up_down_mixer_suite, test_default_matrices)
{
	struct up_down_mixer_matrix m;
	uint32_t depth;
	size_t p;
	int r;

	zassert_equal(ARRAY_SIZE(exp_pairs), ARRAY_SIZE(in_cfgs) * ARRAY_SIZE(out_cfgs));

	for (depth = 16; depth <= 32; depth += 16) {
		for (p = 0; p < ARRAY_SIZE(exp_pairs); p++) {
			const struct exp_pair *e = &exp_pairs[p];

			zassert_ok(build_default(&m, e->in, depth, e->out),
				   "in %d out %d depth %u", e->in, e->out, depth);
			zassert_equal(m.in_channels, channels_of(e->in));
			zassert_equal(m.out_channels, channels_of(e->out));

			for (r = 0; r < UP_DOWN_MIXER_MAX_CHANNELS; r++) {
				check_row(e, &m, r);
			}
		}
	}
}

ZTEST(up_down_mixer_suite, test_kernel_against_reference)
{
	static const uint32_t frames[] = { 1, 2, 3, 5, 8, 17, 32, 47, MAX_FRAMES };
	struct up_down_mixer_matrix m;
	size_t i, o, f;
	int k, r, t;

	/* the default matrices */
	for (i = 0; i < ARRAY_SIZE(in_cfgs); i++) {
		for (o = 0; o < ARRAY_SIZE(out_cfgs); o++) {
			zassert_ok(build_default(&m, in_cfgs[i], 32, out_cfgs[o]));
			for (f = 0; f < ARRAY_SIZE(frames); f++) {
				check_kernel(&m, frames[f]);
			}
		}
	}

	/* random matrices with edge coefficients: saturation inside the sum */
	for (k = 0; k < 200; k++) {
		memset(&m, 0, sizeof(m));
		m.in_channels = 1 + rnd() % UP_DOWN_MIXER_MAX_CHANNELS;
		m.out_channels = 1 + rnd() % UP_DOWN_MIXER_MAX_CHANNELS;
		for (r = 0; r < (int)m.out_channels; r++) {
			struct up_down_mixer_row *row = &m.rows[r];

			row->num_terms = rnd() % (UP_DOWN_MIXER_MAX_CHANNELS + 1);
			for (t = 0; t < row->num_terms; t++) {
				row->in_slot[t] = rnd() % m.in_channels;
				row->coef[t] = rnd_sample();
			}
			row->copy = row->num_terms == 1 && (rnd() & 1);
		}
		check_kernel(&m, 1 + rnd() % MAX_FRAMES);
	}
}

/* Mix in[] to out[] with a one-row matrix: term t reads input slot t */
static void mix_one_row(const int32_t *coef, int num_terms, const int32_t *in,
			uint32_t in_channels, int32_t *out, uint32_t frames)
{
	struct up_down_mixer_matrix m = {
		.in_channels = in_channels,
		.out_channels = 1,
	};
	int t;

	m.rows[0].num_terms = num_terms;
	for (t = 0; t < num_terms; t++) {
		m.rows[0].in_slot[t] = t;
		m.rows[0].coef[t] = coef[t];
	}
	up_down_mixer_mix_s32(&m, in, out, frames);
}

ZTEST(up_down_mixer_suite, test_rounding_and_saturation)
{
	static const int32_t half_in[] = { 1, -1, 3, -3, INT32_MAX, INT32_MIN, 2, -2 };
	static const int32_t half_out[] = { 1, -1, 2, -2, 0x40000000, -0x40000000, 1, -1 };
	const int32_t half = 0x40000000;
	int32_t in[4], out[2];
	int32_t coef[2];
	size_t i;

	/* x * 0.5: ties round away from zero */
	for (i = 0; i < ARRAY_SIZE(half_in); i++) {
		mix_one_row(&half, 1, &half_in[i], 1, out, 1);
		zassert_equal(out[0], half_out[i], "%d * 0.5 = %d", half_in[i], out[0]);
	}

	/* 1 * 0.4999999995 rounds to 0 */
	coef[0] = 0x3fffffff;
	in[0] = 1;
	mix_one_row(coef, 1, in, 1, out, 1);
	zassert_equal(out[0], 0);

	/* 1.0 + 1.0 saturates both ways */
	coef[0] = INT32_MAX;
	coef[1] = INT32_MAX;
	in[0] = INT32_MAX;
	in[1] = INT32_MAX;
	in[2] = INT32_MIN;
	in[3] = INT32_MIN;
	mix_one_row(coef, 2, in, 2, out, 2);
	zassert_equal(out[0], INT32_MAX);
	zassert_equal(out[1], INT32_MIN);

	/* (-1) x (-1) terms */
	coef[0] = INT32_MIN;
	coef[1] = INT32_MIN;
	mix_one_row(coef, 2, in, 2, out, 2);
	zassert_equal(out[0], INT32_MIN);
	zassert_equal(out[1], INT32_MAX);

	/* (-1) x (-1) adds exactly 2^63 before the next term */
	coef[0] = INT32_MIN;
	coef[1] = -0x40000000;
	in[0] = INT32_MIN;
	in[1] = INT32_MAX;
	mix_one_row(coef, 2, in, 2, out, 1);
	zassert_equal(out[0], 0x40000000);
}

ZTEST(up_down_mixer_suite, test_copy_is_exact)
{
	static const int32_t x[] = { INT32_MAX, INT32_MIN, 0x40000001, -0x40000001, 1, -1 };
	static const int16_t x16[] = { INT16_MAX, INT16_MIN, 1, -1, 0x1234, 0 };
	struct up_down_mixer_matrix m;
	int32_t out[2 * ARRAY_SIZE(x)];
	size_t i;

	/* mono to stereo copies; a multiply by 0x7fffffff would lose an LSB here */
	zassert_ok(build_default(&m, IPC4_CHANNEL_CONFIG_MONO, 32, IPC4_CHANNEL_CONFIG_STEREO));
	up_down_mixer_mix_s32(&m, x, out, ARRAY_SIZE(x));
	for (i = 0; i < ARRAY_SIZE(x); i++) {
		zassert_equal(out[2 * i], x[i]);
		zassert_equal(out[2 * i + 1], x[i]);
	}

	/* 16-bit input is widened to Q1.31 */
	up_down_mixer_mix_s16(&m, x16, out, ARRAY_SIZE(x16));
	for (i = 0; i < ARRAY_SIZE(x16); i++) {
		zassert_equal(out[2 * i], x16[i] * 65536);
		zassert_equal(out[2 * i + 1], x16[i] * 65536);
	}
}

ZTEST(up_down_mixer_suite, test_known_values)
{
	struct up_down_mixer_matrix m;
	int32_t in[6], out[6];
	int i;

	/* 5.1 to stereo, all channels at 0.5: L = 0.5 * (0.414 + 0.293 + 0.293) */
	for (i = 0; i < 6; i++) {
		in[i] = 0x40000000;
	}
	zassert_ok(build_default(&m, IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
				 IPC4_CHANNEL_CONFIG_STEREO));
	up_down_mixer_mix_s32(&m, in, out, 1);
	/* (889058229 + 2 * 629212708) / 2, rounded */
	zassert_equal(out[0], 1073741823);
	zassert_equal(out[1], 1073741823);

	/* 4.0 to 5.1: the centre surround goes to Ls and Rs at 0.707 */
	in[0] = 1;
	in[1] = 2;
	in[2] = 3;
	in[3] = INT32_MAX;
	zassert_ok(build_default(&m, IPC4_CHANNEL_CONFIG_4_POINT_0, 32,
				 IPC4_CHANNEL_CONFIG_5_POINT_1));
	up_down_mixer_mix_s32(&m, in, out, 1);
	zassert_equal(out[0], 1);
	zassert_equal(out[1], 2);
	zassert_equal(out[2], 3);
	zassert_equal(out[3], 1518270937);
	zassert_equal(out[4], 1518270937);
	zassert_equal(out[5], 0);
}

ZTEST(up_down_mixer_suite, test_channel_maps)
{
	struct up_down_mixer_matrix m;
	struct ipc4_audio_format fmt;
	channel_map map;

	/* reversed 5.1 output map: stereo left goes to slots 5 (L) and 2 (Ls) */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32,
		       create_channel_map(IPC4_CHANNEL_CONFIG_STEREO));
	map = 0xff012347;	/* LFE Rs Ls R C L */
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_5_POINT_1, map, NULL));
	zassert_true(m.rows[5].copy && m.rows[5].in_slot[0] == 0);
	zassert_true(m.rows[2].copy && m.rows[2].in_slot[0] == 0);
	zassert_true(m.rows[3].copy && m.rows[3].in_slot[0] == 1);
	zassert_true(m.rows[1].copy && m.rows[1].in_slot[0] == 1);
	zassert_equal(m.rows[0].num_terms, 0);
	zassert_equal(m.rows[4].num_terms, 0);

	/* a 5.1 output map naming the side pair gets the surround pair */
	map = 0xff765210;	/* L C R Lsd Rsd LFE */
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_5_POINT_1, map, NULL));
	zassert_true(m.rows[3].copy && m.rows[3].in_slot[0] == 0);
	zassert_true(m.rows[4].copy && m.rows[4].in_slot[0] == 1);

	/* host stereo output map R, L swaps the outputs */
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO,
					      0xffffff02, NULL));
	zassert_equal(m.rows[0].in_slot[0], 1);
	zassert_equal(m.rows[1].in_slot[0], 0);

	/* permuted 5.1 input map: L, C and Ls in slots 5, 4 and 2 */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, 0xff012347);
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO,
					      create_channel_map(IPC4_CHANNEL_CONFIG_STEREO),
					      NULL));
	zassert_equal(m.rows[0].num_terms, 3);
	zassert_equal(m.rows[0].in_slot[0], 5);
	zassert_equal(m.rows[0].in_slot[1], 4);
	zassert_equal(m.rows[0].in_slot[2], 2);

	/* a 5.1 input map naming the side pair: used as the surround pair */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, 0xff765210);
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO,
					      create_channel_map(IPC4_CHANNEL_CONFIG_STEREO),
					      NULL));
	zassert_equal(m.rows[0].in_slot[2], 3);
	zassert_equal(m.rows[1].in_slot[2], 4);
}

ZTEST(up_down_mixer_suite, test_invalid_formats_and_maps)
{
	const channel_map stereo = create_channel_map(IPC4_CHANNEL_CONFIG_STEREO);
	const channel_map map_5_1 = create_channel_map(IPC4_CHANNEL_CONFIG_5_POINT_1);
	struct up_down_mixer_matrix m;
	struct ipc4_audio_format fmt;

	/* 5.1 input map without LFE */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, 0xfff43210);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);

	/* input channel beyond the channel count */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, 0xffff2f0f);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);

	/* channel count that does not match the configuration */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, map_5_1);
	fmt.channels_count = 5;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);

	/* unsupported depth, valid bits, sample types, interleaving and configurations */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 24, stereo);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	fmt.valid_bit_depth = IPC4_DEPTH_16BIT;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 16, stereo);
	fmt.valid_bit_depth = IPC4_DEPTH_8BIT;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	fmt.s_type = IPC4_TYPE_FLOAT;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt.s_type = IPC4_TYPE_UNSIGNED_INTEGER;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	fmt.interleaving_style = IPC4_CHANNELS_NONINTERLEAVED;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_3_POINT_0,
						 create_channel_map(IPC4_CHANNEL_CONFIG_3_POINT_0),
						 NULL), -EINVAL);
	fmt.ch_cfg = IPC4_CHANNEL_CONFIG_I2S_DUAL_STEREO_0;
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						 NULL), -EINVAL);

	/* 24 valid bits in 32 and every integer sample type are accepted */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	fmt.valid_bit_depth = IPC4_DEPTH_24BIT;
	fmt.s_type = IPC4_TYPE_MSB_INTEGER;
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
					      NULL));
	fmt.s_type = IPC4_TYPE_LSB_INTEGER;
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
					      NULL));

	/* output maps missing a channel */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO,
						 0xffffff00, NULL), -EINVAL);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_5_POINT_1,
						 0xff743f10, NULL), -EINVAL);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_7_POINT_1,
						 0x05743210, NULL), -EINVAL);

	/* 5.1 output channel mapped beyond slot 5 */
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_5_POINT_1,
						 0x7f143210, NULL), -EINVAL);
}

ZTEST(up_down_mixer_suite, test_custom_coefficients)
{
	static const int32_t c[UP_DOWN_MIX_COEFFS_LENGTH] = {
		101, 102, 103, 104, 105, 106, 107, 108,
	};
	static const int32_t c_zero_c[UP_DOWN_MIX_COEFFS_LENGTH] = {
		101, 0, 103, 104, 105, 106, 107, 108,
	};
	/* channel index in each slot of the default 7.1 map */
	static const int ch_7_1[] = { 0, 1, 2, 3, 4, 7, 5, 6 };
	const channel_map stereo = create_channel_map(IPC4_CHANNEL_CONFIG_STEREO);
	const channel_map mono = create_channel_map(IPC4_CHANNEL_CONFIG_MONO);
	const struct up_down_mixer_row *l, *r;
	struct up_down_mixer_matrix m;
	struct ipc4_audio_format fmt;
	int t;

	/* 5.1 to stereo: side channels to their side, C and LFE to both */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
		       create_channel_map(IPC4_CHANNEL_CONFIG_5_POINT_1));
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo, c));
	l = &m.rows[0];
	r = &m.rows[1];
	zassert_equal(l->num_terms, 4);
	zassert_equal(r->num_terms, 4);
	zassert_true(l->in_slot[0] == 0 && l->coef[0] == 101);	/* L */
	zassert_true(l->in_slot[1] == 1 && l->coef[1] == 102);	/* C */
	zassert_true(l->in_slot[2] == 3 && l->coef[2] == 104);	/* Ls */
	zassert_true(l->in_slot[3] == 5 && l->coef[3] == 108);	/* LFE */
	zassert_true(r->in_slot[0] == 1 && r->coef[0] == 102);	/* C */
	zassert_true(r->in_slot[1] == 2 && r->coef[1] == 103);	/* R */
	zassert_true(r->in_slot[2] == 4 && r->coef[2] == 105);	/* Rs */
	zassert_true(r->in_slot[3] == 5 && r->coef[3] == 108);	/* LFE */

	/* 5.1 input mapped with the side pair: the side weights c[5] and c[6] */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, 0xff765210);
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo, c));
	l = &m.rows[0];
	r = &m.rows[1];
	zassert_true(l->in_slot[2] == 3 && l->coef[2] == 106);	/* left side */
	zassert_true(r->in_slot[2] == 4 && r->coef[2] == 107);	/* right side */
	zassert_true(l->in_slot[3] == 5 && l->coef[3] == 108);	/* LFE */
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_MONO, mono, c));
	zassert_equal(m.rows[0].num_terms, 6);
	zassert_true(m.rows[0].in_slot[3] == 3 && m.rows[0].coef[3] == 106);
	zassert_true(m.rows[0].in_slot[4] == 4 && m.rows[0].coef[4] == 107);

	/* the default weights of a side pair are the surround ones */
	{
		struct up_down_mixer_matrix d;

		zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
						      NULL));
		zassert_ok(build_default(&d, IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
					 IPC4_CHANNEL_CONFIG_STEREO));
		zassert_mem_equal(&m, &d, sizeof(m));
	}

	/* zero coefficients add no term */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
		       create_channel_map(IPC4_CHANNEL_CONFIG_5_POINT_1));
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo,
					      c_zero_c));
	zassert_equal(m.rows[0].num_terms, 3);

	/* 4.0 to stereo: the centre surround, c[3], goes to both outputs */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_4_POINT_0, 32,
		       create_channel_map(IPC4_CHANNEL_CONFIG_4_POINT_0));
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo, c));
	zassert_true(m.rows[0].in_slot[2] == 3 && m.rows[0].coef[2] == 104);
	zassert_true(m.rows[1].in_slot[2] == 3 && m.rows[1].coef[2] == 104);

	/* 7.1 to mono: every channel with its own weight */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_7_POINT_1, 32,
		       create_channel_map(IPC4_CHANNEL_CONFIG_7_POINT_1));
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_MONO, mono, c));
	zassert_equal(m.rows[0].num_terms, 8);
	for (t = 0; t < 8; t++) {
		zassert_equal(m.rows[0].coef[t], c[ch_7_1[m.rows[0].in_slot[t]]]);
	}

	/* stereo to mono: c[L] and c[R] */
	fmt = test_fmt(IPC4_CHANNEL_CONFIG_STEREO, 32, stereo);
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_MONO, mono, c));
	zassert_equal(m.rows[0].num_terms, 2);
	zassert_equal(m.rows[0].coef[0], 101);
	zassert_equal(m.rows[0].coef[1], 103);

	/* stereo to stereo is a copy: custom coefficients are not used */
	zassert_ok(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_STEREO, stereo, c));
	zassert_true(m.rows[0].copy && m.rows[1].copy);

	/* custom coefficients are rejected for 5.1 and 7.1 outputs */
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_5_POINT_1,
						 create_channel_map(IPC4_CHANNEL_CONFIG_5_POINT_1),
						 c), -EINVAL);
	zassert_equal(up_down_mixer_build_matrix(&m, &fmt, IPC4_CHANNEL_CONFIG_7_POINT_1,
						 create_channel_map(IPC4_CHANNEL_CONFIG_7_POINT_1),
						 c), -EINVAL);
}

/* ---- module tests ---- */

struct udm_fixture {
	struct comp_dev *dev;
	struct comp_buffer *source;
	struct comp_buffer *sink;
	struct sof_source *sources[1];
	struct sof_sink *sinks[1];
};

static struct comp_buffer *create_buffer(struct comp_dev *dev, bool source, size_t size)
{
	struct sof_ipc_buffer desc = {
		.size = size,
	};
	struct comp_buffer *buffer = buffer_new(NULL, &desc, BUFFER_USAGE_NOT_SHARED);

	zassert_not_null(buffer);
	memset(audio_stream_get_addr(&buffer->stream), 0, audio_stream_get_size(&buffer->stream));
	audio_stream_set_rate(&buffer->stream, TEST_RATE);

	if (source) {
		buffer->source = calloc(1, sizeof(*buffer->source));
		zassert_not_null(buffer->source);
		buffer->source->state = COMP_STATE_PREPARE;
		list_item_append(&buffer->sink_list, &dev->bsource_list);
	} else {
		buffer->sink = calloc(1, sizeof(*buffer->sink));
		zassert_not_null(buffer->sink);
		buffer->sink->state = COMP_STATE_PREPARE;
		list_item_append(&buffer->source_list, &dev->bsink_list);
	}

	return buffer;
}

static struct comp_dev *create_module(const struct ipc4_up_down_mixer_module_cfg *cfg)
{
	const struct sof_uuid uuid = SOF_REG_UUID(up_down_mixer);
	const struct comp_driver *driver = comp_driver_find(&uuid, SOF_COMP_MODULE_ADAPTER);
	struct ipc_config_process spec = {
		.size = sizeof(*cfg),
		.data = (const uint8_t *)cfg,
	};
	struct comp_ipc_config ipc_cfg = {
		.id = 1,
		.proc_domain = COMP_PROCESSING_DOMAIN_LL,
		.type = SOF_COMP_MODULE_ADAPTER,
		.ipc_config_size = spec.size,
	};
	struct comp_dev *dev;

	zassert_not_null(driver, "up/down mixer driver not registered");
	dev = driver->ops.create(driver, &ipc_cfg, &spec);
	if (dev) {
		dev->frames = MAX_FRAMES;
		dev->period = 1000;
		dev->direction = SOF_IPC_STREAM_PLAYBACK;
	}

	return dev;
}

static struct ipc4_up_down_mixer_module_cfg module_cfg(enum ipc4_channel_config in,
						       uint32_t depth,
						       enum ipc4_channel_config out,
						       enum up_down_mix_coeff_select sel)
{
	struct ipc4_up_down_mixer_module_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.base_cfg.ibs = 1024;
	cfg.base_cfg.obs = 1024;
	cfg.base_cfg.audio_fmt = test_fmt(in, depth, create_channel_map(in));
	cfg.out_channel_config = out;
	cfg.coefficients_select = sel;
	return cfg;
}

static struct udm_fixture *create_fixture(const struct ipc4_up_down_mixer_module_cfg *cfg,
					  size_t source_size, size_t sink_size)
{
	struct udm_fixture *fx = calloc(1, sizeof(*fx));

	zassert_not_null(fx);
	fx->dev = create_module(cfg);
	zassert_not_null(fx->dev, "failed to create the module");
	fx->source = create_buffer(fx->dev, true, source_size);
	fx->sink = create_buffer(fx->dev, false, sink_size);
	fx->sources[0] = audio_buffer_get_source(&fx->source->audio_buffer);
	fx->sinks[0] = audio_buffer_get_sink(&fx->sink->audio_buffer);

	return fx;
}

static void destroy_fixture(struct udm_fixture *fx)
{
	free(fx->source->source);
	buffer_free(fx->source);
	free(fx->sink->sink);
	buffer_free(fx->sink);
	fx->dev->drv->ops.free(fx->dev);
	free(fx);
}

/* Move the read and write positions of an empty stream on by offset bytes */
static void advance(struct audio_stream *s, size_t offset)
{
	audio_stream_produce(s, offset);
	audio_stream_consume(s, offset);
}

static void cir_write_bytes(struct audio_stream *s, const void *data, size_t n)
{
	uint8_t *p = audio_stream_get_wptr(s);
	uint8_t *start = audio_stream_get_addr(s);
	uint8_t *end = start + audio_stream_get_size(s);
	const uint8_t *src = data;

	while (n--) {
		*p++ = *src++;
		if (p >= end) {
			p = start;
		}
	}
}

static void cir_read_bytes(struct audio_stream *s, void *data, size_t n)
{
	const uint8_t *p = audio_stream_get_rptr(s);
	const uint8_t *start = audio_stream_get_addr(s);
	const uint8_t *end = start + audio_stream_get_size(s);
	uint8_t *dst = data;

	while (n--) {
		*dst++ = *p++;
		if (p >= end) {
			p = start;
		}
	}
}

ZTEST(up_down_mixer_suite, test_module_process_wraps)
{
	struct ipc4_up_down_mixer_module_cfg cfg =
		module_cfg(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, IPC4_CHANNEL_CONFIG_STEREO,
			   DEFAULT_COEFFICIENTS);
	/* 40 frames of 5.1 and 25 frames of stereo */
	struct udm_fixture *fx = create_fixture(&cfg, 960, 200);
	struct processing_module *mod = comp_mod(fx->dev);
	const struct module_interface *ops = fx->dev->drv->adapter_ops;
	struct up_down_mixer_matrix m;
	const uint32_t frames = 20;
	int32_t in[20 * 6], out[20 * 2], ref[20 * 2];
	size_t i;

	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_channels(&fx->sink->stream), 2);
	zassert_equal(audio_stream_get_frm_fmt(&fx->sink->stream), SOF_IPC_FRAME_S32_LE);
	zassert_equal(audio_stream_get_valid_fmt(&fx->sink->stream), SOF_IPC_FRAME_S32_LE);
	zassert_equal(audio_stream_get_channels(&fx->source->stream), 6);
	zassert_true(audio_stream_get_size(&fx->sink->stream) >= sizeof(out));
	zassert_equal(audio_stream_get_size(&fx->source->stream) % 24, 0);
	zassert_equal(audio_stream_get_size(&fx->sink->stream) % 8, 0);

	/* the input wraps after 2 frames, the output after 10 */
	advance(&fx->source->stream, audio_stream_get_size(&fx->source->stream) - 48);
	advance(&fx->sink->stream, audio_stream_get_size(&fx->sink->stream) - 80);

	for (i = 0; i < ARRAY_SIZE(in); i++) {
		in[i] = rnd_sample();
	}
	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));

	zassert_ok(ops->process(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_avail_bytes(&fx->source->stream), 0);
	zassert_equal(audio_stream_get_avail_bytes(&fx->sink->stream), sizeof(out));

	cir_read_bytes(&fx->sink->stream, out, sizeof(out));
	zassert_ok(build_default(&m, IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
				 IPC4_CHANNEL_CONFIG_STEREO));
	up_down_mixer_mix_s32(&m, in, ref, frames);
	zassert_mem_equal(out, ref, sizeof(out));

	destroy_fixture(fx);
}

ZTEST(up_down_mixer_suite, test_module_frame_straddles_wrap)
{
	struct ipc4_up_down_mixer_module_cfg cfg =
		module_cfg(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, IPC4_CHANNEL_CONFIG_STEREO,
			   DEFAULT_COEFFICIENTS);
	/* a 1000-byte source does not hold whole 24-byte 5.1 frames */
	struct udm_fixture *fx = create_fixture(&cfg, 1000, 200);
	struct processing_module *mod = comp_mod(fx->dev);
	const struct module_interface *ops = fx->dev->drv->adapter_ops;
	struct up_down_mixer_matrix m;
	int32_t in[4 * 6], out[2], ref[4 * 2];
	size_t i;

	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	zassert_not_equal(audio_stream_get_size(&fx->source->stream) % 24, 0);

	/* one whole frame before the wrap point, then a frame that straddles it */
	advance(&fx->source->stream, audio_stream_get_size(&fx->source->stream) - 40);

	for (i = 0; i < ARRAY_SIZE(in); i++) {
		in[i] = rnd_sample();
	}
	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));

	/* the frame before the wrap point is mixed, then process() fails */
	zassert_equal(ops->process(mod, fx->sources, 1, fx->sinks, 1), -EINVAL);
	zassert_equal(audio_stream_get_avail_bytes(&fx->source->stream), sizeof(in) - 24);
	zassert_equal(audio_stream_get_avail_bytes(&fx->sink->stream), sizeof(out));

	cir_read_bytes(&fx->sink->stream, out, sizeof(out));
	zassert_ok(build_default(&m, IPC4_CHANNEL_CONFIG_5_POINT_1, 32,
				 IPC4_CHANNEL_CONFIG_STEREO));
	up_down_mixer_mix_s32(&m, in, ref, 4);
	zassert_mem_equal(out, ref, sizeof(out));

	destroy_fixture(fx);
}

ZTEST(up_down_mixer_suite, test_module_s24_input)
{
	struct ipc4_up_down_mixer_module_cfg cfg =
		module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_STEREO,
			   DEFAULT_COEFFICIENTS);
	/* LSB-aligned 24-bit samples; the top byte is not used */
	const int32_t in[4] = {
		0x00123456, (int32_t)0xff876543, (int32_t)0xa5000001, 0x7f800000,
	};
	const int32_t expected[4] = {
		0x12345600, (int32_t)0x87654300, 0x00000100, (int32_t)0x80000000,
	};
	const struct module_interface *ops;
	struct processing_module *mod;
	struct udm_fixture *fx;
	int32_t out[4];

	cfg.base_cfg.audio_fmt.valid_bit_depth = IPC4_DEPTH_24BIT;
	fx = create_fixture(&cfg, 256, 256);
	mod = comp_mod(fx->dev);
	ops = fx->dev->drv->adapter_ops;
	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_valid_fmt(&fx->source->stream), SOF_IPC_FRAME_S24_4LE);
	zassert_equal(audio_stream_get_valid_fmt(&fx->sink->stream), SOF_IPC_FRAME_S32_LE);

	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));
	zassert_ok(ops->process(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_avail_bytes(&fx->sink->stream), sizeof(out));
	cir_read_bytes(&fx->sink->stream, out, sizeof(out));
	zassert_mem_equal(out, expected, sizeof(out));

	destroy_fixture(fx);
}

ZTEST(up_down_mixer_suite, test_module_limits_to_free_space)
{
	struct ipc4_up_down_mixer_module_cfg cfg =
		module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 16, IPC4_CHANNEL_CONFIG_7_POINT_1,
			   DEFAULT_COEFFICIENTS);
	struct udm_fixture *fx = create_fixture(&cfg, 256, 6 * 32);
	struct processing_module *mod = comp_mod(fx->dev);
	const struct module_interface *ops = fx->dev->drv->adapter_ops;
	int16_t in[10 * 2];
	int32_t out[10 * 8];
	uint32_t frames;
	size_t i;

	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_channels(&fx->sink->stream), 8);

	/* fewer free output frames than input frames */
	frames = audio_stream_get_size(&fx->sink->stream) / 32;
	zassert_true(frames < 10);

	for (i = 0; i < ARRAY_SIZE(in); i++) {
		in[i] = (int16_t)(i * 1000 - 5000);
	}
	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));

	zassert_ok(ops->process(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_avail_bytes(&fx->source->stream),
		      (10 - frames) * 2 * sizeof(int16_t));
	zassert_equal(audio_stream_get_avail_bytes(&fx->sink->stream), frames * 32);

	cir_read_bytes(&fx->sink->stream, out, frames * 32);
	for (i = 0; i < frames; i++) {
		/* L, C, R, Ls, Rs, LFE, left side, right side */
		zassert_equal(out[i * 8 + 0], in[i * 2] * 65536);
		zassert_equal(out[i * 8 + 1], 0);
		zassert_equal(out[i * 8 + 2], in[i * 2 + 1] * 65536);
		zassert_equal(out[i * 8 + 3], in[i * 2] * 65536);
		zassert_equal(out[i * 8 + 4], in[i * 2 + 1] * 65536);
		zassert_equal(out[i * 8 + 5], 0);
		zassert_equal(out[i * 8 + 6], 0);
		zassert_equal(out[i * 8 + 7], 0);
	}

	destroy_fixture(fx);
}

ZTEST(up_down_mixer_suite, test_module_host_map_and_custom)
{
	struct ipc4_up_down_mixer_module_cfg cfg =
		module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_MONO,
			   CUSTOM_COEFFICIENTS);
	const int32_t in[2] = { 1000, 3000 };
	const struct module_interface *ops;
	struct processing_module *mod;
	struct udm_fixture *fx;
	int32_t out[2];

	/* custom stereo to mono: 0.25 L + 0.75 R */
	cfg.coefficients[CHANNEL_LEFT] = 0x20000000;
	cfg.coefficients[CHANNEL_RIGHT] = 0x60000000;
	fx = create_fixture(&cfg, 256, 256);
	mod = comp_mod(fx->dev);
	ops = fx->dev->drv->adapter_ops;
	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_channels(&fx->sink->stream), 1);
	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));
	zassert_ok(ops->process(mod, fx->sources, 1, fx->sinks, 1));
	zassert_equal(audio_stream_get_avail_bytes(&fx->sink->stream), sizeof(int32_t));
	cir_read_bytes(&fx->sink->stream, out, sizeof(int32_t));
	zassert_equal(out[0], 2500);
	destroy_fixture(fx);

	/* host stereo output map R, L */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_STEREO,
			 DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP);
	cfg.channel_map = 0xffffff02;
	fx = create_fixture(&cfg, 256, 256);
	mod = comp_mod(fx->dev);
	ops = fx->dev->drv->adapter_ops;
	zassert_ok(ops->prepare(mod, fx->sources, 1, fx->sinks, 1));
	cir_write_bytes(&fx->source->stream, in, sizeof(in));
	audio_stream_produce(&fx->source->stream, sizeof(in));
	zassert_ok(ops->process(mod, fx->sources, 1, fx->sinks, 1));
	cir_read_bytes(&fx->sink->stream, out, sizeof(out));
	zassert_equal(out[0], 3000);
	zassert_equal(out[1], 1000);
	destroy_fixture(fx);
}

ZTEST(up_down_mixer_suite, test_module_init_rejects)
{
	struct ipc4_up_down_mixer_module_cfg cfg;

	/* custom coefficients with a 5.1 output */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_5_POINT_1,
			 CUSTOM_COEFFICIENTS);
	zassert_is_null(create_module(&cfg));

	/* host 7.1 output map missing a channel */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_7_POINT_1,
			 DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP);
	cfg.channel_map = 0x05743210;
	zassert_is_null(create_module(&cfg));

	/* input map that does not match the 5.1 configuration */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_5_POINT_1, 32, IPC4_CHANNEL_CONFIG_STEREO,
			 DEFAULT_COEFFICIENTS);
	cfg.base_cfg.audio_fmt.ch_map = 0xfff43210;
	zassert_is_null(create_module(&cfg));

	/* float input */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_MONO,
			 DEFAULT_COEFFICIENTS);
	cfg.base_cfg.audio_fmt.s_type = IPC4_TYPE_FLOAT;
	zassert_is_null(create_module(&cfg));

	/* unknown coefficient selection */
	cfg = module_cfg(IPC4_CHANNEL_CONFIG_STEREO, 32, IPC4_CHANNEL_CONFIG_MONO,
			 DEFAULT_COEFFICIENTS);
	cfg.coefficients_select = 4;
	zassert_is_null(create_module(&cfg));
}

static void *up_down_mixer_suite_setup(void)
{
	sys_comp_init(sof_get());
	sys_comp_module_up_down_mixer_interface_init();
	return NULL;
}

ZTEST_SUITE(up_down_mixer_suite, NULL, up_down_mixer_suite_setup, NULL, NULL, NULL);
