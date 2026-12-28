// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Google LLC. All rights reserved.
//
// Author: Sebastiano Carlucci <scarlucci@google.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/format.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/ipc-config.h>
#include <module/crossover/crossover_common.h>
#include <sof/common.h>
#include <zephyr/sys/__assert.h>
#include <sof/ipc/msg.h>
#include <module/module/init.h>
#include <sof/lib/uuid.h>
#include <sof/math/iir_df1.h>
#include <zephyr/sys/dlist.h>
#include <sof/lib/string.h>
#include <zephyr/logging/log.h>
#include <sof/ut.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <user/trace.h>
#include <user/eq.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>

#include "crossover_user.h"
#include "crossover.h"

LOG_MODULE_REGISTER(crossover, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(crossover);

/**
 * \brief Reset the state (coefficients and delay) of the crossover filter
 *	  across all channels
 */
static void crossover_reset_state(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);
	int i;

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++) {
		crossover_reset_state_ch(mod, &cd->state[i]);
#if CONFIG_FORMAT_FLOAT
		crossover_reset_state_ch_float(mod, &cd->state_f[i]);
#endif
	}
}

/**
 * \brief Returns the index i such that assign_sink[i] = pipe_id.
 *
 * The assign_sink array in the configuration maps to the pipeline ids.
 *
 * \return the position at which pipe_id is found in config->assign_sink.
 *	   -EINVAL if not found.
 */
int crossover_get_stream_index(struct processing_module *mod,
			       struct sof_crossover_config *config, uint32_t pipe_id)
{
	int i;
	uint32_t *assign_sink = config->assign_sink;

	for (i = 0; i < config->num_sinks; i++)
		if (assign_sink[i] == pipe_id)
			return i;

	LOG_ERR_COMP(mod->dev, "error: couldn't find any assignment for connected pipeline %u",
		 pipe_id);

	return -EINVAL;
}

/*
 * \brief Aligns the sinks with their respective assignments in the configuration.
 *
 * Refer to sof/src/include/sof/crossover.h for more information on assigning
 * sinks to an output.
 *
 * \param[in] sinks array of sink handles passed to the module .process op
 * \param[in] num_of_sinks number of entries in the sinks array
 * \param[out] assigned_sinks array where the sinks are assigned, indexed by
 *	   the configured band (stream) index
 * \return number of sinks assigned. This number should be equal to
 *	   config->num_sinks if no errors were found.
 */
static unsigned int crossover_assign_sinks(struct processing_module *mod,
				       struct sof_sink **sinks, int num_of_sinks,
				       struct sof_sink **assigned_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_crossover_config *config = cd->config;
	struct comp_dev *dev = mod->dev;
	unsigned int num_sinks = 0;
	int i;
	int j;

	for (j = 0; j < num_of_sinks; j++) {
		struct sof_sink *snk = sinks[j];
		unsigned int sink_id, state;

		sink_id = crossover_get_sink_id(cd, sink_get_pipeline_id(snk), j);
		state = sink_get_comp_state(snk);
		if (state != dev->state)
			continue;

		/* If no config is set, then assign the sinks in order */
		if (!config) {
			assigned_sinks[num_sinks++] = snk;
			continue;
		}

		i = crossover_get_stream_index(mod, config, sink_id);

		/* If this sink buffer is not assigned
		 * in the configuration.
		 */
		if (i < 0) {
			LOG_ERR_COMP(dev,
				 "could not find sink %d in config",
				 sink_id);
			break;
		}

		if (assigned_sinks[i]) {
			LOG_ERR_COMP(dev,
				 "multiple sinks with id %d are assigned",
				 sink_id);
			break;
		}

		assigned_sinks[i] = snk;
		num_sinks++;
	}

	return num_sinks;
}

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
#endif

/**
 * \brief Initializes the coefficients of the crossover filter
 *	  and assign them to the first nch channels.
 *
 * \param nch number of channels in the audio stream.
 */
static int crossover_init_coef(struct processing_module *mod, unsigned int nch)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_eq_iir_biquad *crossover;
	struct sof_crossover_config *config = cd->config;
	unsigned int ch;
	int err;

	if (!config) {
		LOG_ERR_COMP(mod->dev, "no config is set");
		return -EINVAL;
	}

	/* Sanity checks */
	if (nch > CONFIG_PLATFORM_MAX_CHANNELS) {
		LOG_ERR_COMP(mod->dev, "invalid channels count (%u)", nch);
		return -EINVAL;
	}

	LOG_INF_COMP(mod->dev, "initializing %i-way crossover",
		  config->num_sinks);

	/* Collect the coef array and assign it to every channel */
	crossover = config->coef;
	for (ch = 0; ch < nch; ch++) {
#if CONFIG_FORMAT_FLOAT
		if (cd->source_format == SOF_IPC_FRAME_FLOAT)
			err = crossover_init_coef_ch_float(mod, crossover, &cd->state_f[ch],
							   config->num_sinks);
		else
#endif
			err = crossover_init_coef_ch(mod, crossover, &cd->state[ch],
						     config->num_sinks);
		/* Free all previously allocated blocks in case of an error */
		if (err < 0) {
			LOG_ERR_COMP(mod->dev, "could not assign coefficients to ch %d",
				 ch);
			crossover_reset_state(mod);
			return err;
		}
	}

	return 0;
}

/**
 * \brief Setup the state, coefficients and processing functions for crossover.
 */
static int crossover_setup(struct processing_module *mod, unsigned int nch)
{
	int ret = 0;

	/* Reset any previous state */
	crossover_reset_state(mod);

	/* Assign LR4 coefficients from config */
	ret = crossover_init_coef(mod, nch);

	return ret;
}

static int crossover_validator(struct comp_dev *dev, void *new_data, uint32_t new_data_size);

/**
 * \brief Creates a Crossover Filter component.
 * \return Pointer to Crossover Filter component device.
 */
static int crossover_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct comp_data *cd;
	int ret;

	LOG_INF_COMP(dev, "entry");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;

	/* Handler for configuration data */
	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		LOG_ERR_COMP(dev, "comp_data_blob_handler_new() failed.");
		ret = -ENOMEM;
		goto cd_fail;
	}

	/* Reject malformed blobs at IPC time so a bad run-time update cannot
	 * replace the working configuration.
	 */
	comp_data_blob_set_validator(cd->model_handler, crossover_validator);

	ret = crossover_output_pin_init(mod);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "failed.");
		goto cd_fail;
	}

	crossover_reset_state(mod);
	return 0;

cd_fail:
	mod_data_blob_handler_free(mod, cd->model_handler);
	mod_free(mod, cd);
	return ret;
}

/**
 * \brief Frees Crossover Filter component.
 */
static int crossover_free(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "entry");

	mod_data_blob_handler_free(mod, cd->model_handler);

	crossover_reset_state(mod);

	mod_free(mod, cd);
	return 0;
}

/**
 * \brief Verifies that the sizes and the sink count of a blob are sane.
 *
 * Only looks at the blob, so unlike crossover_validate_config() this can run
 * before the buffers have been initialized.
 *
 * \param[in] dev      Component device, used for logging.
 * \param[in] config   Blob under validation.
 * \param[in] new_size Size in bytes reported by the framework for the blob;
 *                     must match the size field embedded in the blob header.
 * \return 0 on success, negative errno on invalid configuration.
 */
static int crossover_validate_blob(struct comp_dev *dev, const struct sof_crossover_config *config,
				   size_t new_size)
{
	size_t required_size;
	int32_t num_lr4s;
	uint32_t size;

	/* Reject truncated blobs before touching config->size: the framework-
	 * reported new_size must cover at least the fixed header.
	 */
	if (new_size < sizeof(*config)) {
		LOG_ERR_COMP(dev, "size %u is smaller than header", (uint32_t)new_size);
		return -EINVAL;
	}

	size = config->size;
	if (size > SOF_CROSSOVER_MAX_SIZE || size != new_size) {
		LOG_ERR_COMP(dev, "size %u is invalid", size);
		return -EINVAL;
	}

	if (config->num_sinks > SOF_CROSSOVER_MAX_STREAMS ||
	    config->num_sinks < 2) {
		LOG_ERR_COMP(dev, "invalid num_sinks %i, expected number between 2 and %i",
			 config->num_sinks, SOF_CROSSOVER_MAX_STREAMS);
		return -EINVAL;
	}

	/* Each channel reads 2 * num_lr4s biquads from config->coef[]; the
	 * runtime uses 1 LR4 pair for 2-way and 3 LR4 pairs otherwise.
	 * See tune/sof_crossover_generate_config.m script.
	 */
	num_lr4s = (config->num_sinks == CROSSOVER_2WAY_NUM_SINKS) ? 1 : 3;
	required_size = sizeof(*config) + (size_t)num_lr4s * 2 * sizeof(struct sof_eq_iir_biquad);
	if (size < required_size) {
		LOG_ERR_COMP(dev, "size %u too small for num_sinks %u", size, config->num_sinks);
		return -EINVAL;
	}

	return 0;
}

/**
 * \brief Rejects a blob that the running component could not switch to.
 *
 * comp_get_data_blob() frees the blob in use when it hands out a new one, so
 * crossover_process() has nothing to fall back to once it has fetched a blob.
 * This runs at IPC time, while the blob in use is still intact.
 *
 * \param[in] dev           Component device.
 * \param[in] new_data      New blob.
 * \param[in] new_data_size Size in bytes of the new blob.
 * \return 0 on success, negative errno on invalid configuration.
 */
static int crossover_validator(struct comp_dev *dev, void *new_data, uint32_t new_data_size)
{
	struct comp_data *cd = module_get_private_data(comp_mod(dev));
	const struct sof_crossover_config *config = new_data;
	int ret;

	ret = crossover_validate_blob(dev, config, new_data_size);
	if (ret < 0)
		return ret;

	/* num_sinks must not change at runtime: cd->crossover_split was
	 * selected for the current count, and a smaller value would cause
	 * the split function to write past the sink array.
	 */
	if (cd->crossover_split &&
	    crossover_find_split_func(config->num_sinks) != cd->crossover_split) {
		LOG_ERR_COMP(dev, "runtime change to num_sinks %u not supported", config->num_sinks);
		return -EINVAL;
	}

	return 0;
}

/**
 * \brief Verifies that the config is formatted correctly.
 *
 * The function can only be called after the buffers have been initialized.
 *
 * \param[in] mod      Processing module owning the configuration. The blob
 *                     under validation is read from the module's private data
 *                     (\c cd->config); callers must store it there beforehand.
 * \param[in] new_size Size in bytes reported by the framework for the blob;
 *                     must match the size field embedded in the blob header.
 * \return 0 on success, negative errno on invalid configuration.
 */
static int crossover_validate_config(struct processing_module *mod, size_t new_size)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_crossover_config *config = cd->config;
	struct comp_dev *dev = mod->dev;
	int32_t num_assigned_sinks;
	int ret;

	if (!config) {
		LOG_ERR_COMP(dev, "NULL config blob");
		return -EINVAL;
	}

	ret = crossover_validate_blob(dev, config, new_size);
	if (ret < 0)
		return ret;

	/* Align the crossover's sinks, to their respective configuration in
	 * the config.
	 */
	num_assigned_sinks = crossover_check_sink_assign(mod, config);

	/* Config is invalid if the number of assigned sinks
	 * is different than what is configured.
	 */
	if (num_assigned_sinks != config->num_sinks) {
		LOG_ERR_COMP(dev, "number of assigned sinks %d, expected from config %d",
			 num_assigned_sinks, config->num_sinks);
		return -EINVAL;
	}

	return 0;
}

/* used to pass standard and bespoke commands (with data) to component */
static int crossover_set_config(struct processing_module *mod, uint32_t config_id,
				enum module_cfg_fragment_position pos, uint32_t data_offset_size,
				const uint8_t *fragment, size_t fragment_size, uint8_t *response,
				size_t response_size)
{
	struct comp_data *cd = module_get_private_data(mod);
	int ret;

	LOG_INF_COMP(mod->dev, "entry");

	ret = crossover_check_config(mod, fragment);
	if (ret < 0)
		return ret;

	return comp_data_blob_set(cd->model_handler, pos, data_offset_size, fragment,
				  fragment_size);
}

static int crossover_get_config(struct processing_module *mod,
				uint32_t config_id, uint32_t *data_offset_size,
				uint8_t *fragment, size_t fragment_size)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	int ret;

	LOG_INF_COMP(mod->dev, "entry");

	ret = crossover_check_config(mod, fragment);
	if (ret < 0)
		return ret;

	return comp_data_blob_get_cmd(cd->model_handler, cdata, fragment_size);
}

/**
 * \brief Copies and processes stream data.
 * \param[in,out] mod Crossover Filter processing module.
 * \return Error code.
 */
static int crossover_process(struct processing_module *mod,
				  struct sof_source **sources,
				  int num_of_sources,
				  struct sof_sink **sinks,
				  int num_of_sinks)
{
	struct sof_sink *assigned_sinks[SOF_CROSSOVER_MAX_STREAMS] = { NULL };
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_source *source = sources[0];
	unsigned int num_sinks, i;
	unsigned int num_assigned_sinks = 0;
	size_t frames, cfg_size;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	/* Check for changed configuration. The IPC-time validator installed
	 * in crossover_init() has already rejected any blob that is unsafe to
	 * process with. The previous blob is freed by comp_get_data_blob(), so
	 * only the sink assignment can be refused from here on.
	 */
	if (comp_is_new_data_blob_available(cd->model_handler)) {
		cd->config = comp_get_data_blob(cd->model_handler, &cfg_size, NULL);
		ret = crossover_validate_config(mod, cfg_size);
		if (ret < 0)
			return ret;

		ret = crossover_setup(mod, source_get_channels(source));
		if (ret < 0) {
			LOG_ERR_COMP(dev, "failed Crossover setup");
			return ret;
		}
	}

	/* Use the assign_sink array from the config to route
	 * the output to the corresponding sinks.
	 * It is possible for an assigned sink to be in a different
	 * state than the component. Therefore not all sinks are guaranteed
	 * to be assigned: assigned_sinks[i] can be NULL, 0 <= i < config->num_sinks
	 */
	num_assigned_sinks = crossover_assign_sinks(mod, sinks, num_of_sinks, assigned_sinks);
	if (cd->config && num_assigned_sinks != cd->config->num_sinks)
		LOG_DBG_COMP(dev, "number of assigned sinks (%i) does not match number of sinks in config (%i).",
			 num_assigned_sinks, cd->config->num_sinks);

	/* If no config is set then assign the number of sinks to the number
	 * of sinks that were assigned.
	 */
	if (cd->config)
		num_sinks = cd->config->num_sinks;
	else
		num_sinks = num_assigned_sinks;

	/* The number of frames to process is bound by the source data available
	 * and the free space in every assigned sink.
	 */
	frames = source_get_data_frames_available(source);
	for (i = 0; i < num_sinks; i++) {
		if (assigned_sinks[i])
			frames = MIN(frames, sink_get_free_frames(assigned_sinks[i]));
	}
	frames = MIN(frames, dev->frames);

	/* Process crossover */
	if (!frames)
		return 0;

	return cd->crossover_process(cd, source, assigned_sinks, num_sinks, frames);
}

/**
 * \brief Prepares Crossover Filter component for processing.
 * \param[in,out] dev Crossover Filter base component device.
 * \return Error code.
 */
static int crossover_prepare(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd =  module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	size_t data_size;
	unsigned int channels;
	int i, ret;

	LOG_INF_COMP(dev, "entry");

	if (num_of_sources != 1) {
		LOG_ERR_COMP(dev, "expected 1 source, got %d", num_of_sources);
		return -ENOTCONN;
	}

	crossover_params(mod, sources[0], sinks, num_of_sinks);

	/* Crossover has a variable number of sinks */
	mod->max_sinks = SOF_CROSSOVER_MAX_STREAMS;

	/* Get source data format */
	cd->source_format = source_get_frm_fmt(sources[0]);
	channels = source_get_channels(sources[0]);

	/* Validate frame format of sinks */
	for (i = 0; i < num_of_sinks; i++) {
		if (cd->source_format != sink_get_frm_fmt(sinks[i])) {
			LOG_ERR_COMP(dev, "Source fmt %d and sink fmt %d are different.",
				 cd->source_format, sink_get_frm_fmt(sinks[i]));
			return -EINVAL;
		}
	}

	LOG_INF_COMP(dev, "source_format=%d, sink_formats=%d, nch=%u",
		  cd->source_format, cd->source_format, channels);

	cd->config = comp_get_data_blob(cd->model_handler, &data_size, NULL);

	/* A NULL cd->config is a supported operating mode: the component runs
	 * in passthrough (see the else-branch below), so only validate when a
	 * blob is actually present.
	 */
	if (cd->config) {
		ret = crossover_validate_config(mod, data_size);
		if (ret < 0)
			return ret;

		ret = crossover_setup(mod, channels);
		if (ret < 0) {
			LOG_ERR_COMP(dev, "setup failed");
			return ret;
		}

		cd->crossover_process = crossover_find_proc_func(cd->source_format);
		if (!cd->crossover_process) {
			LOG_ERR_COMP(dev, "No processing function matching frame_fmt %i",
				 cd->source_format);
			return -EINVAL;
		}

#if CONFIG_FORMAT_FLOAT
		if (cd->source_format == SOF_IPC_FRAME_FLOAT) {
			cd->crossover_split_f = crossover_find_split_func_float(cd->config->num_sinks);
			if (!cd->crossover_split_f) {
				LOG_ERR_COMP(dev, "No float split function matching num_sinks %i",
					 cd->config->num_sinks);
				return -EINVAL;
			}
		} else {
#endif
			cd->crossover_split = crossover_find_split_func(cd->config->num_sinks);
			if (!cd->crossover_split) {
				LOG_ERR_COMP(dev, "No split function matching num_sinks %i",
					 cd->config->num_sinks);
				return -EINVAL;
			}
#if CONFIG_FORMAT_FLOAT
		}
#endif
	} else {
		LOG_INF_COMP(dev, "setting crossover to passthrough mode");

		cd->crossover_process = crossover_find_proc_func_pass(cd->source_format);
		if (!cd->crossover_process) {
			LOG_ERR_COMP(dev, "No passthrough function matching frame_fmt %i",
				 cd->source_format);
			return -EINVAL;
		}
	}

	return 0;
}

/**
 * \brief Resets Crossover Filter component.
 * \param[in,out] dev Crossover Filter base component device.
 * \return Error code.
 */
static int crossover_reset(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "entry");

	crossover_reset_state(mod);

	cd->crossover_process = NULL;
	cd->crossover_split = NULL;

	return 0;
}

/** \brief Crossover Filter component definition. */
static const struct module_interface crossover_interface = {
	.init = crossover_init,
	.prepare = crossover_prepare,
	.process = crossover_process,
	.set_configuration = crossover_set_config,
	.get_configuration = crossover_get_config,
	.reset = crossover_reset,
	.free = crossover_free
};

#if CONFIG_COMP_CROSSOVER_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("XOVER", &crossover_interface, 1, SOF_REG_UUID(crossover), 40);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(crossover_interface, crossover_uuid, crossover_tr);
SOF_MODULE_INIT(crossover, sys_comp_module_crossover_interface_init);

#endif
