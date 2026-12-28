// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Google LLC. All rights reserved.
//
// Author: Sebastiano Carlucci <scarlucci@google.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/format.h>
#include <module/crossover/crossover_common.h>
#include <sof/common.h>
#include <sof/math/iir_df1.h>
#include <rtos/string.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/llext/symbol.h>
#include <user/eq.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "crossover.h"

/*
 * Crossover filter coefficient setup and split functions shared by the
 * crossover and the multiband DRC components. They are built into the
 * aux1_crossover library module when the crossover is modular.
 */

/**
 * \brief Sets the state of a single LR4 filter.
 *
 * An LR4 filter is built by cascading two biquads in series.
 *
 * \param coef struct containing the coefficients of a butterworth
 *	       high/low pass filter.
 * \param[out] lr4 initialized struct
 */
static int crossover_init_coef_lr4(struct processing_module *mod,
				   struct sof_eq_iir_biquad *coef,
				   struct iir_state_df1 *lr4)
{
	int ret;

	/* Ensure the LR4 can be processed with the simplified 4th order IIR */
	if (CROSSOVER_LR4_NUM_BIQUADS != SOF_IIR_DF1_4TH_NUM_BIQUADS)
		return -EINVAL;

	/* Only one set of coefficients is stored in config for both biquads
	 * in series due to identity. To maintain the structure of
	 * iir_state_df1, it requires two copies of coefficients in a row.
	 */
	lr4->coef = mod_zalloc(mod, sizeof(struct sof_eq_iir_biquad) * 2);
	if (!lr4->coef)
		return -ENOMEM;

	/* coefficients of the first biquad */
	ret = memcpy_s(lr4->coef, sizeof(struct sof_eq_iir_biquad),
		       coef, sizeof(struct sof_eq_iir_biquad));
	__ASSERT_NO_MSG(!ret);

	/* coefficients of the second biquad */
	ret = memcpy_s(lr4->coef + SOF_EQ_IIR_NBIQUAD,
		       sizeof(struct sof_eq_iir_biquad),
		       coef, sizeof(struct sof_eq_iir_biquad));
	__ASSERT_NO_MSG(!ret);

	/* LR4 filters are two 2nd order filters, so only need 4 delay slots
	 * delay[0..1] -> state for first biquad
	 * delay[2..3] -> state for second biquad
	 */
	lr4->delay = mod_zalloc(mod, sizeof(uint64_t) * CROSSOVER_NUM_DELAYS_LR4);
	if (!lr4->delay)
		return -ENOMEM;

	lr4->biquads = CROSSOVER_LR4_NUM_BIQUADS;
	lr4->biquads_in_series = CROSSOVER_LR4_NUM_BIQUADS;

	return 0;
}

/**
 * \brief Initializes the crossover coefficients for one channel
 */
int crossover_init_coef_ch(struct processing_module *mod,
			   struct sof_eq_iir_biquad *coef,
			   struct crossover_state *ch_state,
			   int32_t num_sinks)
{
	int32_t i;
	int32_t j = 0;
	int32_t num_lr4s = num_sinks == CROSSOVER_2WAY_NUM_SINKS ? 1 : 3;
	int err;

	for (i = 0; i < num_lr4s; i++) {
		/* Get the low pass coefficients */
		err = crossover_init_coef_lr4(mod, &coef[j],
					      &ch_state->lowpass[i]);
		if (err < 0)
			return -EINVAL;
		/* Get the high pass coefficients */
		err = crossover_init_coef_lr4(mod, &coef[j + 1],
					      &ch_state->highpass[i]);
		if (err < 0)
			return -EINVAL;
		j += 2;
	}

	return 0;
}
EXPORT_SYMBOL(crossover_init_coef_ch);

#if CONFIG_FORMAT_FLOAT
static int crossover_init_coef_lr4_float(struct processing_module *mod,
					 struct sof_eq_iir_biquad *coef,
					 struct iir_state_df1_float *lr4)
{
	const float inv_q30 = 1.0f / 1073741824.0f;
	const float inv_q14 = 1.0f / 16384.0f;
	float gain_factor;
	float b_scale;
	float b0, b1, b2, a1, a2;

	lr4->coef = mod_zalloc(mod, 2 * 5 * sizeof(float));
	if (!lr4->coef)
		return -ENOMEM;

	lr4->delay = mod_zalloc(mod, 2 * 4 * sizeof(float));
	if (!lr4->delay) {
		mod_free(mod, lr4->coef);
		lr4->coef = NULL;
		return -ENOMEM;
	}

	lr4->biquads = CROSSOVER_LR4_NUM_BIQUADS;
	lr4->biquads_in_series = CROSSOVER_LR4_NUM_BIQUADS;

	gain_factor = (float)coef->output_gain * inv_q14;
	if (coef->output_shift > 0)
		gain_factor /= (float)(1 << coef->output_shift);
	else if (coef->output_shift < 0)
		gain_factor *= (float)(1 << (-coef->output_shift));

	b_scale = gain_factor * inv_q30;

	b0 = (float)coef->b0 * b_scale;
	b1 = (float)coef->b1 * b_scale;
	b2 = (float)coef->b2 * b_scale;
	a1 = (float)coef->a1 * inv_q30;
	a2 = (float)coef->a2 * inv_q30;

	/* Biquad 1 */
	lr4->coef[0] = b0;
	lr4->coef[1] = b1;
	lr4->coef[2] = b2;
	lr4->coef[3] = a1;
	lr4->coef[4] = a2;

	/* Biquad 2 (identical coefficients in series) */
	lr4->coef[5] = b0;
	lr4->coef[6] = b1;
	lr4->coef[7] = b2;
	lr4->coef[8] = a1;
	lr4->coef[9] = a2;

	return 0;
}

int crossover_init_coef_ch_float(struct processing_module *mod,
				 struct sof_eq_iir_biquad *coef,
				 struct crossover_state_float *ch_state,
				 int32_t num_sinks)
{
	int32_t i;
	int32_t j = 0;
	int32_t num_lr4s = num_sinks == CROSSOVER_2WAY_NUM_SINKS ? 1 : 3;
	int err;

	for (i = 0; i < num_lr4s; i++) {
		err = crossover_init_coef_lr4_float(mod, &coef[j],
						    &ch_state->lowpass[i]);
		if (err < 0)
			return -EINVAL;
		err = crossover_init_coef_lr4_float(mod, &coef[j + 1],
						    &ch_state->highpass[i]);
		if (err < 0)
			return -EINVAL;
		j += 2;
	}

	return 0;
}
EXPORT_SYMBOL(crossover_init_coef_ch_float);
#endif

/*
 * \brief Splits x into two based on the coefficients set in the lp
 *        and hp filters. The output of the lp is in y1, the output of
 *        the hp is in y2.
 *
 * As a side effect, this function mutates the delay values of both
 * filters.
 */
static inline void crossover_generic_lr4_split(struct iir_state_df1 *lp,
					       struct iir_state_df1 *hp,
					       int32_t x, int32_t *y1,
					       int32_t *y2)
{
	*y1 = crossover_generic_process_lr4(x, lp);
	*y2 = crossover_generic_process_lr4(x, hp);
}

/*
 * \brief Splits input signal into two and merges it back to it's
 *        original form.
 *
 * With 3-way crossovers, one output goes through only one LR4 filter,
 * whereas the other two go through two LR4 filters. This causes the signals
 * to be out of phase. We need to pass the signal through another set of LR4
 * filters to align back the phase.
 */
static inline void crossover_generic_lr4_merge(struct iir_state_df1 *lp,
					       struct iir_state_df1 *hp,
					       int32_t x, int32_t *y)
{
	int32_t z1, z2;

	z1 = crossover_generic_process_lr4(x, lp);
	z2 = crossover_generic_process_lr4(x, hp);
	*y = sat_int32(((int64_t)z1) + z2);
}

static void crossover_generic_split_2way(int32_t in,
					 int32_t out[],
					 struct crossover_state *state)
{
	crossover_generic_lr4_split(&state->lowpass[0], &state->highpass[0],
				    in, &out[0], &out[1]);
}

static void crossover_generic_split_3way(int32_t in,
					 int32_t out[],
					 struct crossover_state *state)
{
	int32_t z1, z2;

	crossover_generic_lr4_split(&state->lowpass[0], &state->highpass[0],
				    in, &z1, &z2);
	/* Realign the phase of z1 */
	crossover_generic_lr4_merge(&state->lowpass[1], &state->highpass[1],
				    z1, &out[0]);
	crossover_generic_lr4_split(&state->lowpass[2], &state->highpass[2],
				    z2, &out[1], &out[2]);
}

static void crossover_generic_split_4way(int32_t in,
					 int32_t out[],
					 struct crossover_state *state)
{
	int32_t z1, z2;

	crossover_generic_lr4_split(&state->lowpass[1], &state->highpass[1],
				    in, &z1, &z2);
	crossover_generic_lr4_split(&state->lowpass[0], &state->highpass[0],
				    z1, &out[0], &out[1]);
	crossover_generic_lr4_split(&state->lowpass[2], &state->highpass[2],
				    z2, &out[2], &out[3]);
}

const crossover_split crossover_split_fnmap[] = {
	crossover_generic_split_2way,
	crossover_generic_split_3way,
	crossover_generic_split_4way,
};
EXPORT_SYMBOL(crossover_split_fnmap);

const size_t crossover_split_fncount = ARRAY_SIZE(crossover_split_fnmap);

#if CONFIG_FORMAT_FLOAT
static inline void crossover_generic_lr4_split_float(struct iir_state_df1_float *lp,
						     struct iir_state_df1_float *hp,
						     float x, float *y1, float *y2)
{
	*y1 = crossover_generic_process_lr4_float(x, lp);
	*y2 = crossover_generic_process_lr4_float(x, hp);
}

static inline void crossover_generic_lr4_merge_float(struct iir_state_df1_float *lp,
						     struct iir_state_df1_float *hp,
						     float x, float *y)
{
	float z1 = crossover_generic_process_lr4_float(x, lp);
	float z2 = crossover_generic_process_lr4_float(x, hp);

	*y = z1 + z2;
}

static void crossover_generic_split_2way_float(float in,
					       float out[],
					       struct crossover_state_float *state)
{
	crossover_generic_lr4_split_float(&state->lowpass[0], &state->highpass[0],
					  in, &out[0], &out[1]);
}

static void crossover_generic_split_3way_float(float in,
					       float out[],
					       struct crossover_state_float *state)
{
	float z1, z2;

	crossover_generic_lr4_split_float(&state->lowpass[0], &state->highpass[0],
					  in, &z1, &z2);
	crossover_generic_lr4_merge_float(&state->lowpass[1], &state->highpass[1],
					  z1, &out[0]);
	crossover_generic_lr4_split_float(&state->lowpass[2], &state->highpass[2],
					  z2, &out[1], &out[2]);
}

static void crossover_generic_split_4way_float(float in,
					       float out[],
					       struct crossover_state_float *state)
{
	float z1, z2;

	crossover_generic_lr4_split_float(&state->lowpass[1], &state->highpass[1],
					  in, &z1, &z2);
	crossover_generic_lr4_split_float(&state->lowpass[0], &state->highpass[0],
					  z1, &out[0], &out[1]);
	crossover_generic_lr4_split_float(&state->lowpass[2], &state->highpass[2],
					  z2, &out[2], &out[3]);
}

const crossover_split_float crossover_split_float_fnmap[] = {
	crossover_generic_split_2way_float,
	crossover_generic_split_3way_float,
	crossover_generic_split_4way_float,
};
EXPORT_SYMBOL(crossover_split_float_fnmap);
#endif /* CONFIG_FORMAT_FLOAT */
