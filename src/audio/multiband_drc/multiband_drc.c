// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Google LLC. All rights reserved.
//
// Author: Pin-chih Lin <johnylin@google.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/format.h>
#include <sof/audio/ipc-config.h>
#include <sof/ipc/msg.h>
#include <sof/lib/cold.h>
#include <sof/lib/uuid.h>
#include <sof/math/numbers.h>
#include <module/crossover/crossover_common.h>
#include <zephyr/logging/log.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <sof/lib/alloc.h>
#include <module/module/init.h>
#include <zephyr/sys/__assert.h>
#include <sof/lib/string.h>
#include <sof/common.h>
#include <zephyr/sys/dlist.h>
#include <sof/ut.h>
#include <user/eq.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "../drc/drc_algorithm.h"
#include "multiband_drc.h"

LOG_MODULE_REGISTER(multiband_drc, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(multiband_drc);

/* Called from multiband_drc_setup() from multiband_drc_process(), so cannot be __cold */
static void multiband_drc_reset_state(struct processing_module *mod,
				      struct multiband_drc_state *state)
{
	int i;

	/* Reset emphasis eq-iir state */
	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		multiband_drc_iir_reset_state_ch(mod, &state->emphasis[i]);

	/* Reset crossover state */
	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		crossover_reset_state_ch(mod, &state->crossover[i]);

	/* Reset drc kernel state */
	for (i = 0; i < SOF_MULTIBAND_DRC_MAX_BANDS; i++)
		drc_reset_state(mod, &state->drc[i]);

	/* Reset deemphasis eq-iir state */
	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		multiband_drc_iir_reset_state_ch(mod, &state->deemphasis[i]);
}

static int multiband_drc_eq_init_coef_ch(struct processing_module *mod,
					 struct sof_eq_iir_biquad *coef,
					 struct iir_state_df1 *eq)
{
	int ret;

	/* Ensure the LR4 can be processed with the simplified 4th order IIR */
	if (SOF_EMP_DEEMP_BIQUADS != SOF_IIR_DF1_4TH_NUM_BIQUADS)
		return -EINVAL;

	eq->coef = mod_zalloc(mod, sizeof(struct sof_eq_iir_biquad) * SOF_EMP_DEEMP_BIQUADS);
	if (!eq->coef)
		return -ENOMEM;

	/* Coefficients of the first biquad and second biquad */
	ret = memcpy_s(eq->coef, sizeof(struct sof_eq_iir_biquad) * SOF_EMP_DEEMP_BIQUADS,
		       coef, sizeof(struct sof_eq_iir_biquad) * SOF_EMP_DEEMP_BIQUADS);
	__ASSERT_NO_MSG(!ret);

	/* EQ filters are two 2nd order filters, so only need 4 delay slots
	 * delay[0..1] -> state for first biquad
	 * delay[2..3] -> state for second biquad
	 */
	eq->delay = mod_zalloc(mod, sizeof(uint64_t) * CROSSOVER_NUM_DELAYS_LR4);
	if (!eq->delay)
		return -ENOMEM;

	eq->biquads = SOF_EMP_DEEMP_BIQUADS;
	eq->biquads_in_series = SOF_EMP_DEEMP_BIQUADS;

	return 0;
}

#if CONFIG_FORMAT_FLOAT
static void multiband_drc_reset_state_float(struct processing_module *mod,
					    struct multiband_drc_state_float *state)
{
	int i;

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		multiband_drc_iir_reset_state_ch_float(mod, &state->emphasis[i]);

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		crossover_reset_state_ch_float(mod, &state->crossover[i]);

	for (i = 0; i < SOF_MULTIBAND_DRC_MAX_BANDS; i++)
		drc_reset_state(mod, &state->drc[i]);

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++)
		multiband_drc_iir_reset_state_ch_float(mod, &state->deemphasis[i]);
}

static int multiband_drc_eq_init_coef_ch_float(struct processing_module *mod,
					       struct sof_eq_iir_biquad *coef,
					       struct iir_state_df1_float *eq)
{
	const float inv_q30 = 1.0f / 1073741824.0f;
	const float inv_q14 = 1.0f / 16384.0f;
	float gain_factor;
	float b_scale;
	int b;

	eq->coef = mod_zalloc(mod, sizeof(float) * 5 * SOF_EMP_DEEMP_BIQUADS);
	if (!eq->coef)
		return -ENOMEM;

	eq->delay = mod_zalloc(mod, sizeof(float) * 4 * SOF_EMP_DEEMP_BIQUADS);
	if (!eq->delay) {
		mod_free(mod, eq->coef);
		eq->coef = NULL;
		return -ENOMEM;
	}

	eq->biquads = SOF_EMP_DEEMP_BIQUADS;
	eq->biquads_in_series = SOF_EMP_DEEMP_BIQUADS;

	for (b = 0; b < SOF_EMP_DEEMP_BIQUADS; b++) {
		struct sof_eq_iir_biquad *c = &coef[b];
		float *c_out = &eq->coef[b * 5];

		gain_factor = (float)c->output_gain * inv_q14;
		if (c->output_shift > 0)
			gain_factor /= (float)(1 << c->output_shift);
		else if (c->output_shift < 0)
			gain_factor *= (float)(1 << (-c->output_shift));

		b_scale = gain_factor * inv_q30;

		c_out[0] = (float)c->b0 * b_scale;
		c_out[1] = (float)c->b1 * b_scale;
		c_out[2] = (float)c->b2 * b_scale;
		c_out[3] = (float)c->a1 * inv_q30;
		c_out[4] = (float)c->a2 * inv_q30;
	}

	return 0;
}
#endif

static int multiband_drc_init_coef(struct processing_module *mod, int16_t nch, uint32_t rate)
{
	struct comp_dev *dev = mod->dev;
	struct multiband_drc_comp_data *cd = module_get_private_data(mod);
	struct sof_eq_iir_biquad *crossover;
	struct sof_eq_iir_biquad *emphasis;
	struct sof_eq_iir_biquad *deemphasis;
	struct sof_multiband_drc_config *config = cd->config;
	struct multiband_drc_state *state = &cd->state;
	uint32_t sample_bytes = get_sample_bytes(cd->source_format);
	int i, ch, ret, num_bands;

	if (!config) {
		LOG_ERR_COMP(dev, "no config is set");
		return -EINVAL;
	}

	num_bands = config->num_bands;

	/* Sanity checks */
	if (nch > CONFIG_PLATFORM_MAX_CHANNELS) {
		LOG_ERR_COMP(dev,
			 "invalid channels count(%i)", nch);
		return -EINVAL;
	}
	if (config->num_bands > SOF_MULTIBAND_DRC_MAX_BANDS) {
		LOG_ERR_COMP(dev, "invalid bands count(%i)",
			 config->num_bands);
		return -EINVAL;
	}

#if CONFIG_FORMAT_FLOAT
	if (cd->source_format == SOF_IPC_FRAME_FLOAT) {
		struct multiband_drc_state_float *state_f = &cd->state_f;

		LOG_INF_COMP(dev, "initializing %i-way crossover float",
			  config->num_bands);

		/* Crossover: determine the split function */
		cd->crossover_split_f = crossover_find_split_func_float(config->num_bands);
		if (!cd->crossover_split_f) {
			LOG_ERR_COMP(dev, "No crossover_split_f for band count(%i)",
				 config->num_bands);
			return -EINVAL;
		}

		/* Crossover: collect the coef array and assign it to every channel */
		crossover = config->crossover_coef;
		for (ch = 0; ch < nch; ch++) {
			ret = crossover_init_coef_ch_float(mod, crossover, &state_f->crossover[ch],
							   config->num_bands);
			/* Free all previously allocated blocks in case of an error */
			if (ret < 0) {
				LOG_ERR_COMP(dev,
					 "could not assign coeffs to ch %d", ch);
				goto err_f;
			}
		}

		LOG_INF_COMP(dev, "initializing emphasis_eq float");

		/* Emphasis: collect the coef array and assign it to every channel */
		emphasis = config->emp_coef;
		for (ch = 0; ch < nch; ch++) {
			ret = multiband_drc_eq_init_coef_ch_float(mod, emphasis, &state_f->emphasis[ch]);
			/* Free all previously allocated blocks in case of an error */
			if (ret < 0) {
				LOG_ERR_COMP(dev, "could not assign coeffs to ch %d",
					 ch);
				goto err_f;
			}
		}

		LOG_INF_COMP(dev, "initializing deemphasis_eq float");

		/* Deemphasis: collect the coef array and assign it to every channel */
		deemphasis = config->deemp_coef;
		for (ch = 0; ch < nch; ch++) {
			ret = multiband_drc_eq_init_coef_ch_float(mod, deemphasis, &state_f->deemphasis[ch]);
			/* Free all previously allocated blocks in case of an error */
			if (ret < 0) {
				LOG_ERR_COMP(dev, "could not assign coeffs to ch %d",
					 ch);
				goto err_f;
			}
		}

		/* Allocate all DRC pre-delay buffers and set delay time with band number */
		for (i = 0; i < num_bands; i++) {
			LOG_INF_COMP(dev, "initializing drc band %d float", i);

			ret = drc_init_pre_delay_buffers(mod, &state_f->drc[i],
							 sizeof(float), (int)nch);
			if (ret < 0) {
				LOG_ERR_COMP(dev,
					 "could not init pre delay buffers");
				goto err_f;
			}

			ret = drc_set_pre_delay_time(&state_f->drc[i],
						     cd->config->drc_coef[i].pre_delay_time, rate);
			if (ret < 0) {
				LOG_ERR_COMP(dev, "could not set pre delay time");
				goto err_f;
			}
		}

		return 0;

err_f:
		multiband_drc_reset_state_float(mod, state_f);
		return ret;
	}
#endif

	LOG_INF_COMP(dev, "initializing %i-way crossover",
		  config->num_bands);

	/* Crossover: determine the split function */
	cd->crossover_split = crossover_find_split_func(config->num_bands);
	if (!cd->crossover_split) {
		LOG_ERR_COMP(dev, "No crossover_split for band count(%i)",
			 config->num_bands);
		return -EINVAL;
	}

	/* Crossover: collect the coef array and assign it to every channel */
	crossover = config->crossover_coef;
	for (ch = 0; ch < nch; ch++) {
		ret = crossover_init_coef_ch(mod, crossover, &state->crossover[ch],
					     config->num_bands);
		/* Free all previously allocated blocks in case of an error */
		if (ret < 0) {
			LOG_ERR_COMP(dev,
				 "could not assign coeffs to ch %d", ch);
			goto err;
		}
	}

	LOG_INF_COMP(dev, "initializing emphasis_eq");

	/* Emphasis: collect the coef array and assign it to every channel */
	emphasis = config->emp_coef;
	for (ch = 0; ch < nch; ch++) {
		ret = multiband_drc_eq_init_coef_ch(mod, emphasis, &state->emphasis[ch]);
		/* Free all previously allocated blocks in case of an error */
		if (ret < 0) {
			LOG_ERR_COMP(dev, "could not assign coeffs to ch %d",
				 ch);
			goto err;
		}
	}

	LOG_INF_COMP(dev, "initializing deemphasis_eq");

	/* Deemphasis: collect the coef array and assign it to every channel */
	deemphasis = config->deemp_coef;
	for (ch = 0; ch < nch; ch++) {
		ret = multiband_drc_eq_init_coef_ch(mod, deemphasis, &state->deemphasis[ch]);
		/* Free all previously allocated blocks in case of an error */
		if (ret < 0) {
			LOG_ERR_COMP(dev, "could not assign coeffs to ch %d",
				 ch);
			goto err;
		}
	}

	/* Allocate all DRC pre-delay buffers and set delay time with band number */
	for (i = 0; i < num_bands; i++) {
		LOG_INF_COMP(dev, "initializing drc band %d", i);

		ret = drc_init_pre_delay_buffers(mod, &state->drc[i],
						 (size_t)sample_bytes, (int)nch);
		if (ret < 0) {
			LOG_ERR_COMP(dev,
				 "could not init pre delay buffers");
			goto err;
		}

		ret = drc_set_pre_delay_time(&state->drc[i],
					     cd->config->drc_coef[i].pre_delay_time, rate);
		if (ret < 0) {
			LOG_ERR_COMP(dev, "could not set pre delay time");
			goto err;
		}
	}

	return 0;

err:
	multiband_drc_reset_state(mod, state);
	return ret;
}

/* Called from multiband_drc_process(), so cannot be __cold */
static int multiband_drc_setup(struct processing_module *mod, int16_t channels,
			       uint32_t rate)
{
	struct multiband_drc_comp_data *cd = module_get_private_data(mod);

	/* Reset any previous state */
#if CONFIG_FORMAT_FLOAT
	if (cd->source_format == SOF_IPC_FRAME_FLOAT)
		multiband_drc_reset_state_float(mod, &cd->state_f);
	else
#endif
		multiband_drc_reset_state(mod, &cd->state);

	/* Setup Crossover, Emphasis EQ, Deemphasis EQ, and DRC */
	return multiband_drc_init_coef(mod, channels, rate);
}

static int multiband_drc_validator(struct comp_dev *dev, void *new_data, uint32_t new_data_size)
{
	struct sof_multiband_drc_config *config = new_data;
	size_t expected;

	if (new_data_size < sizeof(struct sof_multiband_drc_config) ||
	    new_data_size > SOF_MULTIBAND_DRC_MAX_BLOB_SIZE) {
		LOG_ERR_COMP(dev, "invalid configuration blob, size %u", new_data_size);
		return -EINVAL;
	}

	if (new_data_size != config->size) {
		LOG_ERR_COMP(dev, "blob size %u does not match header size %u",
			 new_data_size, config->size);
		return -EINVAL;
	}

	if (!config->num_bands || config->num_bands > SOF_MULTIBAND_DRC_MAX_BANDS) {
		LOG_ERR_COMP(dev, "invalid num_bands %u", config->num_bands);
		return -EINVAL;
	}

	expected = sizeof(struct sof_multiband_drc_config) +
		   (size_t)config->num_bands * sizeof(struct sof_drc_params);
	if (new_data_size != expected) {
		LOG_ERR_COMP(dev, "blob size %u does not match expected %zu for %u bands",
			 new_data_size, expected, config->num_bands);
		return -EINVAL;
	}

	return 0;
}

/*
 * End of Multiband DRC setup code. Next the standard component methods.
 */

static int multiband_drc_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct multiband_drc_comp_data *cd;

	LOG_INF_COMP(dev, "entry");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;
	cd->multiband_drc_func = NULL;
	cd->crossover_split = NULL;
#if CONFIG_FORMAT_FLOAT
	cd->crossover_split_f = NULL;
#endif
	/* Initialize to enabled is a workaround for IPC4 kernel version 6.6 and
	 * before where the processing is never enabled via switch control. New
	 * kernel sends the IPC4 switch control and sets this to desired state
	 * before prepare.
	 */
	multiband_drc_process_enable(&cd->process_enabled);

	/* Handler for configuration data */
	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		LOG_ERR_COMP(dev, "comp_data_blob_handler_new() failed.");
		mod_free(mod, cd);
		return -ENOMEM;
	}

	/* Reject malformed blobs at IPC time so a bad run-time update cannot
	 * replace the working configuration.
	 */
	comp_data_blob_set_validator(cd->model_handler, multiband_drc_validator);

	multiband_drc_reset_state(mod, &cd->state);

	return 0;
}

__cold static int multiband_drc_free(struct processing_module *mod)
{
	struct multiband_drc_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	LOG_INF_COMP(mod->dev, "entry");

	mod_data_blob_handler_free(mod, cd->model_handler);

	mod_free(mod, cd);
	return 0;
}

__cold static int multiband_drc_set_config(struct processing_module *mod, uint32_t param_id,
					   enum module_cfg_fragment_position pos,
					   uint32_t data_offset_size, const uint8_t *fragment,
					   size_t fragment_size, uint8_t *response,
					   size_t response_size)
{
	struct comp_dev *dev = mod->dev;

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "entry");

	return multiband_drc_set_ipc_config(mod, param_id,
					    fragment, pos, data_offset_size, fragment_size);
}

__cold static int multiband_drc_get_config(struct processing_module *mod,
					   uint32_t config_id, uint32_t *data_offset_size,
					   uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;

	assert_can_be_cold();

	LOG_DBG_COMP(mod->dev, "entry");

	return multiband_drc_get_ipc_config(mod, cdata, fragment_size);
}

static int multiband_drc_process(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct multiband_drc_comp_data *cd =  module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int frames = source_get_data_frames_available(sources[0]);
	int sink_frames = sink_get_free_frames(sinks[0]);
	int ret;

	LOG_DBG_COMP(dev, "entry");

	/* Process only as many frames as both the source provides and the
	 * sink can accept, otherwise the copy would fail with -ENODATA.
	 */
	frames = MIN(frames, sink_frames);
	if (!frames)
		return 0;

	/* Check for changed configuration */
	if (comp_is_new_data_blob_available(cd->model_handler)) {
		cd->config = comp_get_data_blob(cd->model_handler, NULL, NULL);
		ret = multiband_drc_setup(mod, (int16_t)sink_get_channels(sinks[0]),
					  sink_get_rate(sinks[0]));
		if (ret < 0) {
			LOG_ERR_COMP(dev, "failed DRC setup");
			return ret;
		}
	}

	if (cd->process_enabled)
		ret = cd->multiband_drc_func(mod, sources[0], sinks[0], frames);
	else
		ret = multiband_drc_default_pass(mod, sources[0], sinks[0], frames);

	if (ret < 0)
		LOG_ERR_COMP(dev, "processing failed: %d", ret);

	return ret;
}

static int multiband_drc_prepare(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct multiband_drc_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int channels;
	int rate;
	int ret = 0;

	LOG_INF_COMP(dev, "entry");

	ret = multiband_drc_params(mod);
	if (ret < 0)
		return ret;

	/* get source data format */
	cd->source_format = source_get_frm_fmt(sources[0]);
	channels = (int16_t)source_get_channels(sources[0]);
	rate = source_get_rate(sources[0]);

	/* Initialize DRC */
	LOG_DBG_COMP(dev, "source_format=%d, sink_format=%d",
		 cd->source_format, cd->source_format);
	cd->config = comp_get_data_blob(cd->model_handler, NULL, NULL);

	if (cd->config) {
		ret = multiband_drc_setup(mod, channels, rate);
		if (ret < 0) {
			LOG_ERR_COMP(dev, "error: multiband_drc_setup failed.");
			return ret;
		}
	}

	cd->multiband_drc_func = multiband_drc_find_proc_func(cd->source_format);
	if (!cd->multiband_drc_func) {
		LOG_ERR_COMP(dev, "No proc func");
		return -EINVAL;
	}

	return ret;
}

static int multiband_drc_reset(struct processing_module *mod)
{
	struct multiband_drc_comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "entry");

#if CONFIG_FORMAT_FLOAT
	if (cd->source_format == SOF_IPC_FRAME_FLOAT)
		multiband_drc_reset_state_float(mod, &cd->state_f);
	else
#endif
		multiband_drc_reset_state(mod, &cd->state);

	cd->source_format = 0;
	cd->multiband_drc_func = NULL;
	cd->crossover_split = NULL;
#if CONFIG_FORMAT_FLOAT
	cd->crossover_split_f = NULL;
#endif

	return 0;
}

static const struct module_interface multiband_drc_interface = {
	.init = multiband_drc_init,
	.prepare = multiband_drc_prepare,
	.process = multiband_drc_process,
	.set_configuration = multiband_drc_set_config,
	.get_configuration = multiband_drc_get_config,
	.reset = multiband_drc_reset,
	.free = multiband_drc_free
};

#if CONFIG_COMP_MULTIBAND_DRC_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("MB_DRC", &multiband_drc_interface, 1,
				  SOF_REG_UUID(multiband_drc), 40);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(multiband_drc_interface, multiband_drc_uuid, multiband_drc_tr);
SOF_MODULE_INIT(multiband_drc, sys_comp_module_multiband_drc_interface_init);

#endif
