// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>
// Author: Adrian Bonislawski <adrian.bonislawski@intel.com>

#ifndef __SOF_AUDIO_UP_DOWN_MIXER_COEF_H__
#define __SOF_AUDIO_UP_DOWN_MIXER_COEF_H__

#include "up_down_mixer_ipc4.h"
#include <stdint.h>

/* Q1.31 value of counter / denominator, rounded down */
#define COMPUTE_COEFF_32BIT(counter, denominator) \
	((int32_t)((0x7fffffffULL * (counter)) / (denominator)))

/* 1.0: rows with a single 1.0 term are copied */
#define UDM_COEF_ONE	INT32_MAX
/* exactly 0.5 */
#define UDM_COEF_HALF	0x40000000
/* 0.707, -3 dB */
#define UDM_COEF_0_707	COMPUTE_COEFF_32BIT(707, 1000)

/*
 * Default downmix weights, indexed by enum ipc4_channel_index:
 * L, C, R, Ls (Cs for 4.0), Rs, left side, right side, LFE.
 * Only the weights of the channels present in the input are used. The stereo
 * weights are the ITU-R BS.775 ones (1.0 front, 0.707 centre and surround),
 * normalised so that each output sums to at most 1.0. Each mono weight is half
 * the sum of the left and right stereo weights. LFE is not mixed down.
 */

/* stereo output from 2.1: front copied */
static const int32_t udm_stereo_2_1[UP_DOWN_MIX_COEFFS_LENGTH] = {
	UDM_COEF_ONE, 0, UDM_COEF_ONE, 0, 0, 0, 0, 0,
};

/* stereo output from 3.0, 3.1 and quatro: 1 / (1 + 0.707) = 0.586, 0.414 */
static const int32_t udm_stereo_3ch[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(586, 1000),	/* L */
	COMPUTE_COEFF_32BIT(414, 1000),	/* C */
	COMPUTE_COEFF_32BIT(586, 1000),	/* R */
	COMPUTE_COEFF_32BIT(414, 1000),	/* Ls */
	COMPUTE_COEFF_32BIT(414, 1000),	/* Rs */
	0, 0, 0,
};

/* stereo output from 4.0, 5.0 and 5.1: 1 / (1 + 2 * 0.707) = 0.414, 0.293 */
static const int32_t udm_stereo_4ch[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(414, 1000),	/* L */
	COMPUTE_COEFF_32BIT(293, 1000),	/* C */
	COMPUTE_COEFF_32BIT(414, 1000),	/* R */
	COMPUTE_COEFF_32BIT(293, 1000),	/* Ls, Cs */
	COMPUTE_COEFF_32BIT(293, 1000),	/* Rs */
	0, 0, 0,
};

/* stereo output from 7.1: the 5.1 weights plus 0.1 side, scaled by 10/11 */
static const int32_t udm_stereo_7_1[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(4140, 11000),	/* L */
	COMPUTE_COEFF_32BIT(2930, 11000),	/* C */
	COMPUTE_COEFF_32BIT(4140, 11000),	/* R */
	COMPUTE_COEFF_32BIT(2930, 11000),	/* Ls */
	COMPUTE_COEFF_32BIT(2930, 11000),	/* Rs */
	COMPUTE_COEFF_32BIT(1000, 11000),	/* left side */
	COMPUTE_COEFF_32BIT(1000, 11000),	/* right side */
	0,
};

/* mono output from stereo, dual mono and 2.1 */
static const int32_t udm_mono_2ch[UP_DOWN_MIX_COEFFS_LENGTH] = {
	UDM_COEF_HALF, 0, UDM_COEF_HALF, 0, 0, 0, 0, 0,
};

/* mono output from 3.0 and 3.1 */
static const int32_t udm_mono_3ch[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(293, 1000),	/* L */
	COMPUTE_COEFF_32BIT(414, 1000),	/* C */
	COMPUTE_COEFF_32BIT(293, 1000),	/* R */
	0, 0, 0, 0, 0,
};

/* mono output from quatro */
static const int32_t udm_mono_quatro[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(293, 1000),	/* L */
	0,
	COMPUTE_COEFF_32BIT(293, 1000),	/* R */
	COMPUTE_COEFF_32BIT(207, 1000),	/* Ls */
	COMPUTE_COEFF_32BIT(207, 1000),	/* Rs */
	0, 0, 0,
};

/* mono output from 4.0 */
static const int32_t udm_mono_4_0[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(207, 1000),	/* L */
	COMPUTE_COEFF_32BIT(293, 1000),	/* C */
	COMPUTE_COEFF_32BIT(207, 1000),	/* R */
	COMPUTE_COEFF_32BIT(293, 1000),	/* Cs */
	0, 0, 0, 0,
};

/* mono output from 5.0 and 5.1 */
static const int32_t udm_mono_5ch[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(207, 1000),		/* L */
	COMPUTE_COEFF_32BIT(293, 1000),		/* C */
	COMPUTE_COEFF_32BIT(207, 1000),		/* R */
	COMPUTE_COEFF_32BIT(1465, 10000),	/* Ls */
	COMPUTE_COEFF_32BIT(1465, 10000),	/* Rs */
	0, 0, 0,
};

/* mono output from 7.1 */
static const int32_t udm_mono_7_1[UP_DOWN_MIX_COEFFS_LENGTH] = {
	COMPUTE_COEFF_32BIT(2070, 11000),	/* L */
	COMPUTE_COEFF_32BIT(2930, 11000),	/* C */
	COMPUTE_COEFF_32BIT(2070, 11000),	/* R */
	COMPUTE_COEFF_32BIT(1465, 11000),	/* Ls */
	COMPUTE_COEFF_32BIT(1465, 11000),	/* Rs */
	COMPUTE_COEFF_32BIT(500, 11000),	/* left side */
	COMPUTE_COEFF_32BIT(500, 11000),	/* right side */
	0,
};

#endif /* __SOF_AUDIO_UP_DOWN_MIXER_COEF_H__ */
