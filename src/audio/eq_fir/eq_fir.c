// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2017 Intel Corporation. All rights reserved.
//
// Author: Seppo Ingalsuo <seppo.ingalsuo@linux.intel.com>
//         Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/ipc-config.h>
#include <sof/common.h>
#include <rtos/panic.h>
#include <sof/ipc/msg.h>
#include <rtos/init.h>
#include <sof/lib/uuid.h>
#include <sof/list.h>
#include <sof/math/fir_config.h>
#include <rtos/string.h>
#include <sof/ut.h>
#include <zephyr/logging/log.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <kernel/abi.h>
#include <user/eq.h>
#include <user/fir.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "eq_fir.h"

LOG_MODULE_REGISTER(eq_fir, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(eq_fir);

static void eq_fir_free_delaylines(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct fir_state_32x16 *fir = cd->fir;
	int i = 0;

	/* Free the common buffer for all EQs and point then
	 * each FIR channel delay line to NULL.
	 */
	mod_free(mod, cd->fir_delay);
	cd->fir_delay = NULL;
	cd->fir_delay_size = 0;

	mod_free(mod, cd->fir_coef_f);
	cd->fir_coef_f = NULL;
	cd->fir_coef_f_size = 0;

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++) {
		fir[i].delay = NULL;
		fir[i].coef = NULL;
	}
}

static int eq_fir_init_coef(struct comp_dev *dev, struct sof_eq_fir_config *config,
			    size_t config_size, struct fir_state_32x16 *fir, int nch)
{
	struct sof_fir_coef_data *lookup[SOF_EQ_FIR_MAX_RESPONSES];
	struct sof_fir_coef_data *eq;
	int16_t *assign_response;
	int16_t *coef_data;
	size_t coef_words_max;
	size_t size_sum = 0;
	int resp = 0;
	int i;
	int j;
	int s;

	/* If this function is called with fir==NULL, then it's supposed to validate the
	 * new configuration without actually altering it.
	 */
	if (!fir) {
		/* Called from validate(), we shall find nch and assign it accordingly,
		 * as the parameter is not valid
		 */
		struct processing_module *mod = comp_mod(dev);
		struct comp_data *cd = module_get_private_data(mod);

		nch = cd->nch;
	}

	LOG_INF_COMP(dev, "%u responses, %u channels, stream %d channels",
		  config->number_of_responses, config->channels_in_config, nch);

	/* Sanity checks */
	if (config->size != config_size) {
		LOG_ERR_COMP(dev, "Incorrect configuration blob size");
		return -EINVAL;
	}

	if (nch > CONFIG_PLATFORM_MAX_CHANNELS ||
	    config->channels_in_config > CONFIG_PLATFORM_MAX_CHANNELS ||
	    !config->channels_in_config) {
		LOG_ERR_COMP(dev, "invalid channels count");
		return -EINVAL;
	}
	/* channels_in_config indexes into a int16_t array. An odd count would
	 * leave the coefficient area at a 2-byte alignment, breaking the
	 * 4-byte aligned int32_t loads in the optimized FIR kernels.
	 */
	if (config->channels_in_config & 0x1) {
		LOG_ERR_COMP(dev, "channels_in_config %u must be even",
			 config->channels_in_config);
		return -EINVAL;
	}
	if (config->number_of_responses > SOF_EQ_FIR_MAX_RESPONSES) {
		LOG_ERR_COMP(dev, "# of resp exceeds max");
		return -EINVAL;
	}

	/* Compute the size of the coefficient area in int16_t words from the
	 * blob's self-declared size. The blob layout is:
	 *   sizeof(*config) header bytes
	 *   channels_in_config int16_t assign_response[]
	 *   coefficient data[]
	 */
	if (config->size < sizeof(*config) ||
	    config->size - sizeof(*config) <
		(size_t)config->channels_in_config * sizeof(int16_t)) {
		LOG_ERR_COMP(dev, "config size %u too small", config->size);
		return -EINVAL;
	}
	coef_words_max = (config->size - sizeof(*config)) / sizeof(int16_t) -
		config->channels_in_config;

	/* Collect index of response start positions in all_coefficients[]  */
	j = 0;
	assign_response = ASSUME_ALIGNED(&config->data[0], 4);
	coef_data = ASSUME_ALIGNED(&config->data[config->channels_in_config], 4);
	for (i = 0; i < SOF_EQ_FIR_MAX_RESPONSES; i++) {
		if (i < config->number_of_responses) {
			/* Header must fit before reading length */
			if (j + SOF_FIR_COEF_NHEADER > coef_words_max) {
				LOG_ERR_COMP(dev, "response %d header out of bounds", i);
				return -EINVAL;
			}
			eq = (struct sof_fir_coef_data *)&coef_data[j];
			/* Bound length so it is valid and the coefficient data
			 * stays within the blob.
			 */
			if (eq->length <= 0 || eq->length > SOF_FIR_MAX_LENGTH ||
			    (eq->length & 0x3) ||
			    j + SOF_FIR_COEF_NHEADER + eq->length > coef_words_max) {
				LOG_ERR_COMP(dev, "response %d length %d out of bounds",
					 i, eq->length);
				return -EINVAL;
			}
			lookup[i] = eq;
			j += SOF_FIR_COEF_NHEADER + eq->length;
		} else {
			lookup[i] = NULL;
		}
	}

	/* Initialize 1st phase */
	for (i = 0; i < nch; i++) {
		/* Check for not reading past blob response to channel assign
		 * map. The previous channel response is assigned for any
		 * additional channels in the stream. It allows to use single
		 * channel configuration to setup multi channel equalization
		 * with the same response.
		 */
		if (i < config->channels_in_config)
			resp = assign_response[i];

		if (resp < 0) {
			/* Initialize EQ channel to bypass and continue with
			 * next channel response.
			 */
			if (fir) {
				LOG_INF_COMP(dev, "ch %d is set to bypass", i);
				fir_reset(&fir[i]);
			}
			continue;
		}

		if (resp >= config->number_of_responses) {
			LOG_ERR_COMP(dev, "requested response %d exceeds what has been defined",
				 resp);
			return -EINVAL;
		}

		/* Initialize EQ coefficients. */
		eq = lookup[resp];
		s = fir_delay_size(eq);
		if (s > 0) {
			size_sum += s;
		} else {
			LOG_INF_COMP(dev, "FIR length %d is invalid", eq->length);
			return -EINVAL;
		}

#if defined FIR_MAX_LENGTH_BUILD_SPECIFIC
		if (eq->length * nch > FIR_MAX_LENGTH_BUILD_SPECIFIC) {
			LOG_ERR_COMP(dev, "Filter length %d exceeds limitation for build.",
				 eq->length);
			return -EINVAL;
		}
#endif

		if (fir) {
			fir_init_coef(&fir[i], eq);
			LOG_INF_COMP(dev, "ch %d is set to response = %d",
				  i, resp);
		}
	}

	return size_sum;
}

static void eq_fir_init_delay(struct fir_state_32x16 *fir,
			      int32_t *delay_start, int nch)
{
	int32_t *fir_delay = delay_start;
	int i;

	/* Initialize 2nd phase to set EQ delay lines pointers */
	for (i = 0; i < nch; i++) {
		if (fir[i].length > 0)
			fir_init_delay(&fir[i], &fir_delay);
	}
}

#if CONFIG_FORMAT_FLOAT
static int eq_fir_setup_float(struct processing_module *mod, int nch)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_fir_coef_data *lookup[SOF_EQ_FIR_MAX_RESPONSES];
	float *lookup_f[SOF_EQ_FIR_MAX_RESPONSES] = {0};
	struct sof_fir_coef_data *eq;
	int16_t *assign_response;
	int16_t *coef_data;
	size_t coef_words_max;
	size_t delay_size_sum = 0;
	size_t coef_size_sum = 0;
	int resp = 0;
	int i, j, s;
	float *coef_storage;
	float *delay_ptr;

	/* Free existing FIR channels data if it was allocated */
	eq_fir_free_delaylines(mod);

	if (!cd->config || cd->config_size < sizeof(*cd->config))
		return -EINVAL;

	if (cd->config->size > cd->config_size)
		return -EINVAL;

	if (nch > CONFIG_PLATFORM_MAX_CHANNELS ||
	    cd->config->channels_in_config > CONFIG_PLATFORM_MAX_CHANNELS ||
	    !cd->config->channels_in_config) {
		LOG_ERR_COMP(dev, "invalid channels count");
		return -EINVAL;
	}

	if (cd->config->channels_in_config & 0x1) {
		LOG_ERR_COMP(dev, "channels_in_config %u must be even",
			 cd->config->channels_in_config);
		return -EINVAL;
	}

	if (cd->config->number_of_responses > SOF_EQ_FIR_MAX_RESPONSES) {
		LOG_ERR_COMP(dev, "# of resp exceeds max");
		return -EINVAL;
	}

	if (cd->config->size < sizeof(*cd->config) ||
	    cd->config->size - sizeof(*cd->config) <
		(size_t)cd->config->channels_in_config * sizeof(int16_t)) {
		LOG_ERR_COMP(dev, "config size %u too small", cd->config->size);
		return -EINVAL;
	}

	/* Update number of channels */
	cd->nch = nch;

	assign_response = ASSUME_ALIGNED(&cd->config->data[0], 4);
	coef_data = ASSUME_ALIGNED(&cd->config->data[cd->config->channels_in_config], 4);
	coef_words_max = (cd->config->size - sizeof(*cd->config)) / sizeof(int16_t) -
		cd->config->channels_in_config;

	j = 0;
	for (i = 0; i < SOF_EQ_FIR_MAX_RESPONSES; i++) {
		if (i < cd->config->number_of_responses) {
			if (j + SOF_FIR_COEF_NHEADER > coef_words_max)
				return -EINVAL;
			eq = (struct sof_fir_coef_data *)&coef_data[j];
			if (eq->length <= 0 || eq->length > SOF_FIR_MAX_LENGTH ||
			    (eq->length & 0x3) ||
			    j + SOF_FIR_COEF_NHEADER + eq->length > coef_words_max)
				return -EINVAL;
			lookup[i] = eq;
			coef_size_sum += fir_coef_size_float(eq);
			j += SOF_FIR_COEF_NHEADER + eq->length;
		} else {
			lookup[i] = NULL;
		}
	}

	/* Calculate delay line requirements */
	for (i = 0; i < nch; i++) {
		if (i < cd->config->channels_in_config)
			resp = assign_response[i];
		if (resp < 0) {
			fir_reset_float(&cd->fir_f[i]);
			continue;
		}
		if (resp >= cd->config->number_of_responses)
			return -EINVAL;

		eq = lookup[resp];
		s = fir_delay_size_float(eq);
		if (s <= 0)
			return -EINVAL;
		delay_size_sum += s;
	}

	if (!delay_size_sum)
		return 0;

	/* Allocate float coefficients */
	if (coef_size_sum) {
		cd->fir_coef_f = mod_alloc(mod, coef_size_sum);
		if (!cd->fir_coef_f) {
			LOG_ERR_COMP(dev, "coef allocation failed for size %zu", coef_size_sum);
			return -ENOMEM;
		}
		cd->fir_coef_f_size = coef_size_sum;
	}

	/* Allocate delay lines */
	cd->fir_delay = mod_alloc(mod, delay_size_sum);
	if (!cd->fir_delay) {
		LOG_ERR_COMP(dev, "delay allocation failed for size %zu", delay_size_sum);
		mod_free(mod, cd->fir_coef_f);
		cd->fir_coef_f = NULL;
		cd->fir_coef_f_size = 0;
		return -ENOMEM;
	}
	memset(cd->fir_delay, 0, delay_size_sum);
	cd->fir_delay_size = delay_size_sum;

	/* Initialize float coefficients and delay pointers */
	coef_storage = cd->fir_coef_f;
	delay_ptr = (float *)cd->fir_delay;

	for (i = 0; i < nch; i++) {
		if (i < cd->config->channels_in_config)
			resp = assign_response[i];
		if (resp < 0) {
			fir_reset_float(&cd->fir_f[i]);
			continue;
		}
		eq = lookup[resp];
		if (!lookup_f[resp]) {
			fir_init_coef_float(&cd->fir_f[i], eq, &coef_storage);
			lookup_f[resp] = cd->fir_f[i].coef;
		} else {
			cd->fir_f[i].rwi = 0;
			cd->fir_f[i].taps = (int)eq->length;
			cd->fir_f[i].length = cd->fir_f[i].taps + 2;
			cd->fir_f[i].out_shift = 0;
			cd->fir_f[i].coef = lookup_f[resp];
		}
		fir_init_delay_float(&cd->fir_f[i], &delay_ptr);
	}

	return 0;
}
#endif

static int eq_fir_setup(struct processing_module *mod, int nch)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int delay_size;

#if CONFIG_FORMAT_FLOAT
	struct comp_buffer *sourceb = comp_dev_get_first_data_producer(dev);
	enum sof_ipc_frame fmt = sourceb ? audio_stream_get_frm_fmt(&sourceb->stream) :
					   SOF_IPC_FRAME_S32_LE;

	if (fmt == SOF_IPC_FRAME_FLOAT)
		return eq_fir_setup_float(mod, nch);
#endif

	/* Free existing FIR channels data if it was allocated */
	eq_fir_free_delaylines(mod);

	/* Update number of channels */
	cd->nch = nch;

	/* Set coefficients for each channel EQ from coefficient blob */
	delay_size = eq_fir_init_coef(dev, cd->config, cd->config_size, cd->fir, nch);
	if (delay_size < 0)
		return delay_size; /* Contains error code */

	/* If all channels were set to bypass there's no need to
	 * allocate delay. Just return with success.
	 */
	if (!delay_size)
		return 0;

	/* Allocate all FIR channels data in a big chunk and clear it */
	cd->fir_delay = mod_alloc(mod, delay_size);
	if (!cd->fir_delay) {
		LOG_ERR_COMP(dev, "delay allocation failed for size %d", delay_size);
		return -ENOMEM;
	}

	memset(cd->fir_delay, 0, delay_size);
	cd->fir_delay_size = delay_size;

	/* Assign delay line to each channel EQ */
	eq_fir_init_delay(cd->fir, cd->fir_delay, nch);
	return 0;
}

static int eq_fir_check_blob_size(struct comp_dev *dev, size_t size)
{
	if (size < sizeof(struct sof_eq_fir_config) || size > SOF_EQ_FIR_MAX_SIZE) {
		LOG_ERR_COMP(dev, "invalid configuration blob, size %zu", size);
		return -EINVAL;
	}

	return 0;
}

static int eq_fir_validator(struct comp_dev *dev, void *new_data, uint32_t new_data_size)
{
	int ret;

	ret = eq_fir_check_blob_size(dev, new_data_size);
	if (ret < 0)
		return ret;

	return eq_fir_init_coef(dev, new_data, new_data_size, NULL, -1);
}

/*
 * End of algorithm code. Next the standard component methods.
 */

static int eq_fir_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct comp_data *cd = NULL;
	int i;

	LOG_INF_COMP(dev, "entry");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	cd->eq_fir_func = NULL;
	cd->fir_delay = NULL;
	cd->fir_delay_size = 0;
	cd->fir_coef_f = NULL;
	cd->fir_coef_f_size = 0;
	cd->nch = -1;

	/* component model data handler */
	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		LOG_ERR_COMP(dev, "mod_data_blob_handler_new() failed.");
		mod_free(mod, cd);
		return -ENOMEM;
	}

	md->private = cd;

	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++) {
		fir_reset(&cd->fir[i]);
#if CONFIG_FORMAT_FLOAT
		fir_reset_float(&cd->fir_f[i]);
#endif
	}

	return 0;
}

static int eq_fir_free(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_DBG_COMP(mod->dev, "entry");

	eq_fir_free_delaylines(mod);
	mod_data_blob_handler_free(mod, cd->model_handler);

	mod_free(mod, cd);

	return 0;
}

static int eq_fir_get_config(struct processing_module *mod,
			     uint32_t config_id, uint32_t *data_offset_size,
			     uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	struct comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "entry");

	return comp_data_blob_get_cmd(cd->model_handler, cdata, fragment_size);
}

static int eq_fir_set_config(struct processing_module *mod, uint32_t config_id,
			     enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			     const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			     size_t response_size)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "entry");

	return comp_data_blob_set(cd->model_handler, pos, data_offset_size,
				  fragment, fragment_size);
}

/* copy and process stream data from source to sink buffers */
static int eq_fir_process(struct processing_module *mod,
			  struct sof_source **sources, int num_of_sources,
			  struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_source *source = sources[0];
	struct sof_sink *sink = sinks[0];
	struct cir_buf_source source_buf;
	struct cir_buf_sink sink_buf;
	size_t source_frame_bytes;
	size_t sink_frame_bytes;
	size_t source_bytes;
	size_t sink_bytes;
	size_t buffer_size;
	size_t frame_count;
	int ret;

	LOG_DBG_COMP(mod->dev, "entry");

	/* Check for changed configuration */
	if (comp_is_new_data_blob_available(cd->model_handler)) {
		cd->config = comp_get_data_blob(cd->model_handler, &cd->config_size, NULL);
		if (!cd->config || eq_fir_check_blob_size(mod->dev, cd->config_size) < 0)
			return -EINVAL;
		ret = eq_fir_setup(mod, source_get_channels(source));
		if (ret < 0) {
			LOG_ERR_COMP(mod->dev, "failed FIR setup");
			return ret;
		} else if (cd->fir_delay_size) {
			LOG_DBG_COMP(mod->dev, "active");
			ret = set_fir_func(mod, source_get_frm_fmt(source));
			if (ret < 0)
				return ret;
		} else {
			cd->eq_fir_func = NULL;
			LOG_DBG_COMP(mod->dev, "pass-through");
		}
	}

	/*
	 * Process only even number of frames with the FIR function. The
	 * optimized filter function loads the successive input samples from
	 * internal delay line with a 64 bit load operation. The other odd
	 * (or any) number of frames capable FIR version would permanently
	 * break the delay line alignment if called with odd number of frames
	 * so it can't be used here.
	 */
	frame_count = source_sink_avail_frames_aligned(source, sink);
	frame_count &= ~0x1;
	if (!frame_count)
		return 0;

	source_frame_bytes = source_get_frame_bytes(source);
	sink_frame_bytes = sink_get_frame_bytes(sink);
	source_bytes = frame_count * source_frame_bytes;
	sink_bytes = frame_count * sink_frame_bytes;

	if (!cd->fir_delay_size) {
		if (source_frame_bytes != sink_frame_bytes)
			return -EINVAL;

		return source_to_sink_copy(source, sink, true, source_bytes);
	}

	if (!cd->eq_fir_func)
		return -EINVAL;

	ret = source_get_data(source, source_bytes, &source_buf.ptr,
			      &source_buf.buf_start, &buffer_size);
	if (ret < 0)
		return ret;
	source_buf.buf_end = (const char *)source_buf.buf_start + buffer_size;

	ret = sink_get_buffer(sink, sink_bytes, &sink_buf.ptr, &sink_buf.buf_start,
			      &buffer_size);
	if (ret < 0) {
		source_release_data(source, 0);
		return ret;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + buffer_size;

	cd->eq_fir_func(cd->fir, &source_buf, &sink_buf, frame_count, cd->nch);

	ret = source_release_data(source, source_bytes);
	if (ret < 0) {
		sink_commit_buffer(sink, 0);
		return ret;
	}

	return sink_commit_buffer(sink, sink_bytes);
}

static int eq_fir_set_alignment(struct sof_source *source)
{
	const uint32_t byte_align = SOF_FRAME_BYTE_ALIGN;
	const uint32_t frame_align_req = 2; /* Process multiples of 2 frames */

	return source_set_alignment_constants(source, byte_align, frame_align_req);
}

static int eq_fir_prepare(struct processing_module *mod,
			  struct sof_source **sources, int num_of_sources,
			  struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_source *source;
	struct sof_sink *sink;
	unsigned int channels;
	enum sof_ipc_frame frame_fmt;
	int ret = 0;

	LOG_DBG_COMP(dev, "entry");

	/* EQ component will only ever have 1 source and 1 sink buffer. */
	if (num_of_sources != 1 || num_of_sinks != 1) {
		LOG_ERR_COMP(dev, "expected exactly 1 source and 1 sink (got %d/%d)", num_of_sources,
			 num_of_sinks);
		return -ENOTCONN;
	}

	source = sources[0];
	sink = sinks[0];

	ret = eq_fir_params(mod);
	if (ret < 0) {
		comp_set_state(dev, COMP_TRIGGER_RESET);
		return ret;
	}

	ret = eq_fir_set_alignment(source);
	if (ret < 0)
		return ret;

	if (source_get_channels(source) != sink_get_channels(sink) ||
	    source_get_frm_fmt(source) != sink_get_frm_fmt(sink)) {
		LOG_ERR_COMP(dev, "source and sink audio formats do not match");
		return -EINVAL;
	}

	channels = sink_get_channels(sink);
	frame_fmt = source_get_frm_fmt(source);

	cd->eq_fir_func = NULL;
	cd->config = comp_get_data_blob(cd->model_handler, &cd->config_size, NULL);
	if (cd->config) {
		if (eq_fir_check_blob_size(dev, cd->config_size) < 0)
			return -EINVAL;

		ret = eq_fir_setup(mod, channels);
		if (ret < 0)
			LOG_ERR_COMP(dev, "eq_fir_setup failed.");
		else if (cd->fir_delay_size)
			ret = set_fir_func(mod, frame_fmt);
		else
			LOG_DBG_COMP(dev, "pass-through");
	}

	if (ret < 0)
		comp_set_state(dev, COMP_TRIGGER_RESET);

	/* Ensure concurrent changes don't mess with the playback */
	comp_data_blob_set_validator(cd->model_handler, eq_fir_validator);

	return ret;
}

static int eq_fir_reset(struct processing_module *mod)
{
	int i;
	struct comp_data *cd = module_get_private_data(mod);

	LOG_DBG_COMP(mod->dev, "entry");

	comp_data_blob_set_validator(cd->model_handler, NULL);

	eq_fir_free_delaylines(mod);

	cd->eq_fir_func = NULL;
	for (i = 0; i < CONFIG_PLATFORM_MAX_CHANNELS; i++) {
		fir_reset(&cd->fir[i]);
#if CONFIG_FORMAT_FLOAT
		fir_reset_float(&cd->fir_f[i]);
#endif
	}

	return 0;
}

static const struct module_interface eq_fir_interface = {
		.init = eq_fir_init,
		.free = eq_fir_free,
		.set_configuration = eq_fir_set_config,
		.get_configuration = eq_fir_get_config,
		.process = eq_fir_process,
		.prepare = eq_fir_prepare,
		.reset = eq_fir_reset,
};

#if CONFIG_COMP_FIR_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("EQFIR", &eq_fir_interface, 1, SOF_REG_UUID(eq_fir), 40);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(eq_fir_interface, eq_fir_uuid, eq_fir_tr);
SOF_MODULE_INIT(eq_fir, sys_comp_module_eq_fir_interface_init);

#endif
