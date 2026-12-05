/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 *
 * Expected default mix matrices of the up/down mixer, written independently
 * of the matrix builder. Each term is (output channel, input channel, weight).
 * POS0/POS1 stand for the slot of a mono or dual mono channel and for the
 * mono output slot. A weight of 1.0 is a copy. Each list ends with a zero
 * weight.
 */

#ifndef __UP_DOWN_MIXER_EXPECTED_H__
#define __UP_DOWN_MIXER_EXPECTED_H__

#define POS0	(-1)
#define POS1	(-2)

struct exp_term {
	int out;
	int in;
	double w;
};

struct exp_pair {
	enum ipc4_channel_config in;
	enum ipc4_channel_config out;
	const struct exp_term *terms;
};

static const struct exp_term exp_mono_mono[] = {
	{ POS0, POS0, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_dual_mono_mono[] = {
	{ POS0, POS0, 0.5 },
	{ POS0, POS1, 0.5 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_stereo_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.5 },
	{ POS0, CHANNEL_RIGHT, 0.5 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_2_point_1_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.5 },
	{ POS0, CHANNEL_RIGHT, 0.5 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_0_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.293 },
	{ POS0, CHANNEL_CENTER, 0.414 },
	{ POS0, CHANNEL_RIGHT, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_1_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.293 },
	{ POS0, CHANNEL_CENTER, 0.414 },
	{ POS0, CHANNEL_RIGHT, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_quatro_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.293 },
	{ POS0, CHANNEL_RIGHT, 0.293 },
	{ POS0, CHANNEL_LEFT_SURROUND, 0.207 },
	{ POS0, CHANNEL_RIGHT_SURROUND, 0.207 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_4_point_0_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.207 },
	{ POS0, CHANNEL_CENTER, 0.293 },
	{ POS0, CHANNEL_RIGHT, 0.207 },
	{ POS0, CHANNEL_CENTER_SURROUND, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_0_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.207 },
	{ POS0, CHANNEL_CENTER, 0.293 },
	{ POS0, CHANNEL_RIGHT, 0.207 },
	{ POS0, CHANNEL_LEFT_SURROUND, 0.1465 },
	{ POS0, CHANNEL_RIGHT_SURROUND, 0.1465 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_1_mono[] = {
	{ POS0, CHANNEL_LEFT, 0.207 },
	{ POS0, CHANNEL_CENTER, 0.293 },
	{ POS0, CHANNEL_RIGHT, 0.207 },
	{ POS0, CHANNEL_LEFT_SURROUND, 0.1465 },
	{ POS0, CHANNEL_RIGHT_SURROUND, 0.1465 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_7_point_1_mono[] = {
	{ POS0, CHANNEL_LEFT, (0.207 * 10 / 11) },
	{ POS0, CHANNEL_CENTER, (0.293 * 10 / 11) },
	{ POS0, CHANNEL_RIGHT, (0.207 * 10 / 11) },
	{ POS0, CHANNEL_LEFT_SURROUND, (0.1465 * 10 / 11) },
	{ POS0, CHANNEL_RIGHT_SURROUND, (0.1465 * 10 / 11) },
	{ POS0, CHANNEL_LEFT_SIDE, (0.05 * 10 / 11) },
	{ POS0, CHANNEL_RIGHT_SIDE, (0.05 * 10 / 11) },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_mono_stereo[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS0, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_dual_mono_stereo[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS1, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_stereo_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_2_point_1_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_0_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.586 },
	{ CHANNEL_LEFT, CHANNEL_CENTER, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.586 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_1_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.586 },
	{ CHANNEL_LEFT, CHANNEL_CENTER, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.586 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_quatro_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.586 },
	{ CHANNEL_LEFT, CHANNEL_LEFT_SURROUND, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.586 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT_SURROUND, 0.414 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_4_point_0_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.414 },
	{ CHANNEL_LEFT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_LEFT, CHANNEL_CENTER_SURROUND, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER_SURROUND, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_0_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.414 },
	{ CHANNEL_LEFT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_LEFT, CHANNEL_LEFT_SURROUND, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT_SURROUND, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_1_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 0.414 },
	{ CHANNEL_LEFT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_LEFT, CHANNEL_LEFT_SURROUND, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, 0.293 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 0.414 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT_SURROUND, 0.293 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_7_point_1_stereo[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, (0.414 * 10 / 11) },
	{ CHANNEL_LEFT, CHANNEL_CENTER, (0.293 * 10 / 11) },
	{ CHANNEL_LEFT, CHANNEL_LEFT_SURROUND, (0.293 * 10 / 11) },
	{ CHANNEL_LEFT, CHANNEL_LEFT_SIDE, (0.1 * 10 / 11) },
	{ CHANNEL_RIGHT, CHANNEL_CENTER, (0.293 * 10 / 11) },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, (0.414 * 10 / 11) },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT_SURROUND, (0.293 * 10 / 11) },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT_SIDE, (0.1 * 10 / 11) },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_mono_5_point_1[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS0, 1.0 },
	{ CHANNEL_LEFT_SURROUND, POS0, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, POS0, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_dual_mono_5_point_1[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS1, 1.0 },
	{ CHANNEL_LEFT_SURROUND, POS0, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, POS1, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_stereo_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_2_point_1_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_0_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_1_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_quatro_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_4_point_0_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_CENTER_SURROUND, 0.707 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_CENTER_SURROUND, 0.707 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_0_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_1_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_7_point_1_5_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 0.5 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SIDE, 0.5 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 0.5 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SIDE, 0.5 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_mono_7_point_1[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS0, 1.0 },
	{ CHANNEL_LEFT_SURROUND, POS0, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, POS0, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_dual_mono_7_point_1[] = {
	{ CHANNEL_LEFT, POS0, 1.0 },
	{ CHANNEL_RIGHT, POS1, 1.0 },
	{ CHANNEL_LEFT_SURROUND, POS0, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, POS1, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_stereo_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_2_point_1_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_0_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_3_point_1_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_quatro_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_4_point_0_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_CENTER_SURROUND, 0.707 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_CENTER_SURROUND, 0.707 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_0_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_5_point_1_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ 0, 0, 0.0 },
};

static const struct exp_term exp_7_point_1_7_point_1[] = {
	{ CHANNEL_LEFT, CHANNEL_LEFT, 1.0 },
	{ CHANNEL_CENTER, CHANNEL_CENTER, 1.0 },
	{ CHANNEL_RIGHT, CHANNEL_RIGHT, 1.0 },
	{ CHANNEL_LEFT_SURROUND, CHANNEL_LEFT_SURROUND, 1.0 },
	{ CHANNEL_RIGHT_SURROUND, CHANNEL_RIGHT_SURROUND, 1.0 },
	{ CHANNEL_LFE, CHANNEL_LFE, 1.0 },
	{ CHANNEL_LEFT_SIDE, CHANNEL_LEFT_SIDE, 1.0 },
	{ CHANNEL_RIGHT_SIDE, CHANNEL_RIGHT_SIDE, 1.0 },
	{ 0, 0, 0.0 },
};

#define EXP(in, out, terms) { IPC4_CHANNEL_CONFIG_##in, IPC4_CHANNEL_CONFIG_##out, terms }

static const struct exp_pair exp_pairs[] = {
	EXP(MONO, MONO, exp_mono_mono),
	EXP(DUAL_MONO, MONO, exp_dual_mono_mono),
	EXP(STEREO, MONO, exp_stereo_mono),
	EXP(2_POINT_1, MONO, exp_2_point_1_mono),
	EXP(3_POINT_0, MONO, exp_3_point_0_mono),
	EXP(3_POINT_1, MONO, exp_3_point_1_mono),
	EXP(QUATRO, MONO, exp_quatro_mono),
	EXP(4_POINT_0, MONO, exp_4_point_0_mono),
	EXP(5_POINT_0, MONO, exp_5_point_0_mono),
	EXP(5_POINT_1, MONO, exp_5_point_1_mono),
	EXP(7_POINT_1, MONO, exp_7_point_1_mono),
	EXP(MONO, STEREO, exp_mono_stereo),
	EXP(DUAL_MONO, STEREO, exp_dual_mono_stereo),
	EXP(STEREO, STEREO, exp_stereo_stereo),
	EXP(2_POINT_1, STEREO, exp_2_point_1_stereo),
	EXP(3_POINT_0, STEREO, exp_3_point_0_stereo),
	EXP(3_POINT_1, STEREO, exp_3_point_1_stereo),
	EXP(QUATRO, STEREO, exp_quatro_stereo),
	EXP(4_POINT_0, STEREO, exp_4_point_0_stereo),
	EXP(5_POINT_0, STEREO, exp_5_point_0_stereo),
	EXP(5_POINT_1, STEREO, exp_5_point_1_stereo),
	EXP(7_POINT_1, STEREO, exp_7_point_1_stereo),
	EXP(MONO, 5_POINT_1, exp_mono_5_point_1),
	EXP(DUAL_MONO, 5_POINT_1, exp_dual_mono_5_point_1),
	EXP(STEREO, 5_POINT_1, exp_stereo_5_point_1),
	EXP(2_POINT_1, 5_POINT_1, exp_2_point_1_5_point_1),
	EXP(3_POINT_0, 5_POINT_1, exp_3_point_0_5_point_1),
	EXP(3_POINT_1, 5_POINT_1, exp_3_point_1_5_point_1),
	EXP(QUATRO, 5_POINT_1, exp_quatro_5_point_1),
	EXP(4_POINT_0, 5_POINT_1, exp_4_point_0_5_point_1),
	EXP(5_POINT_0, 5_POINT_1, exp_5_point_0_5_point_1),
	EXP(5_POINT_1, 5_POINT_1, exp_5_point_1_5_point_1),
	EXP(7_POINT_1, 5_POINT_1, exp_7_point_1_5_point_1),
	EXP(MONO, 7_POINT_1, exp_mono_7_point_1),
	EXP(DUAL_MONO, 7_POINT_1, exp_dual_mono_7_point_1),
	EXP(STEREO, 7_POINT_1, exp_stereo_7_point_1),
	EXP(2_POINT_1, 7_POINT_1, exp_2_point_1_7_point_1),
	EXP(3_POINT_0, 7_POINT_1, exp_3_point_0_7_point_1),
	EXP(3_POINT_1, 7_POINT_1, exp_3_point_1_7_point_1),
	EXP(QUATRO, 7_POINT_1, exp_quatro_7_point_1),
	EXP(4_POINT_0, 7_POINT_1, exp_4_point_0_7_point_1),
	EXP(5_POINT_0, 7_POINT_1, exp_5_point_0_7_point_1),
	EXP(5_POINT_1, 7_POINT_1, exp_5_point_1_7_point_1),
	EXP(7_POINT_1, 7_POINT_1, exp_7_point_1_7_point_1),
};

#endif /* __UP_DOWN_MIXER_EXPECTED_H__ */
