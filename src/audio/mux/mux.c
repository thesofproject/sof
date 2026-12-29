// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Artur Kloniecki <arturx.kloniecki@linux.intel.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/ipc-config.h>
#include <sof/common.h>
#include <sof/ipc/msg.h>
#include <module/module/init.h>
#include <sof/lib/cold.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/math/numbers.h>
#include <sof/lib/string.h>
#include <zephyr/logging/log.h>
#include <sof/ut.h>
#include <ipc/control.h>
#include <ipc/topology.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "mux.h"

LOG_MODULE_REGISTER(muxdemux, CONFIG_SOF_LOG_LEVEL);

/*
 * Check that we are not configuring routing matrix for mixing.
 *
 * In mux case this means, that muxed streams' configuration matrices don't
 * have 1's in corresponding matrix indices. Also single stream matrix can't
 * have 1's in same column as that corresponds to mixing also.
 */
bool mux_mix_check(struct sof_mux_config *cfg)
{
	bool channel_set;
	int i;
	int j;
	int k;

	/* check for single matrix mixing, i.e multiple column bits are not set */
	for (i = 0 ; i < cfg->num_streams; i++) {
		for (j = 0 ; j < CONFIG_PLATFORM_MAX_CHANNELS; j++) {
			channel_set = false;
			for (k = 0 ; k < CONFIG_PLATFORM_MAX_CHANNELS; k++) {
				if (cfg->streams[i].mask[k] & (1 << j)) {
					if (!channel_set)
						channel_set = true;
					else
						return true;
				}
			}
		}
	}

	/* check for inter matrix mixing, i.e corresponding bits are not set */
	for (i = 0 ; i < CONFIG_PLATFORM_MAX_CHANNELS; i++) {
		for (j = 0 ; j < CONFIG_PLATFORM_MAX_CHANNELS; j++) {
			channel_set = false;
			for (k = 0 ; k < cfg->num_streams; k++) {
				if (cfg->streams[k].mask[i] & (1 << j)) {
					if (!channel_set)
						channel_set = true;
					else
						return true;
				}
			}
		}
	}

	return false;
}

__cold static int mux_demux_common_init(struct processing_module *mod, enum sof_comp_type type)
{
	struct module_data *module_data = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct module_config *cfg = &module_data->cfg;
	struct comp_data *cd;
	int ret;

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "mux_init()");

	if (cfg->size > MUX_BLOB_MAX_SIZE) {
		LOG_ERR_COMP(dev, "blob size %zu exceeds %zu",
			 cfg->size, MUX_BLOB_MAX_SIZE);
		return -EINVAL;
	}

	cd = mod_zalloc(mod, sizeof(*cd) + MUX_BLOB_STREAMS_SIZE);
	if (!cd)
		return -ENOMEM;

	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		LOG_ERR_COMP(dev, "mod_data_blob_handler_new() failed.");
		ret = -ENOMEM;
		goto err;
	}

	module_data->private = cd;
	ret = comp_init_data_blob(cd->model_handler, cfg->size, cfg->init_data);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "module data blob initialization failed.");
		goto err_init;
	}

	mod->verify_params_flags = BUFF_PARAMS_CHANNELS;
#if CONFIG_IPC_MAJOR_3
	mod->no_pause = true;
#endif
	cd->comp_type = type;
	return 0;

err_init:
	mod_data_blob_handler_free(mod, cd->model_handler);

err:
	mod_free(mod, cd);
	return ret;
}

__cold static int mux_init(struct processing_module *mod)
{
	assert_can_be_cold();

	mod->max_sources = MUX_MAX_STREAMS;

	return mux_demux_common_init(mod, SOF_COMP_MUX);
}

__cold static int mux_free(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	LOG_DBG_COMP(mod->dev, "entry");

	mod_data_blob_handler_free(mod, cd->model_handler);
	mod_free(mod, cd);
	return 0;
}

static int get_stream_index(struct comp_dev *dev, struct comp_data *cd, uint32_t pipe_id)
{
	int idx;

	for (idx = 0; idx < MUX_MAX_STREAMS; idx++)
		if (cd->config.streams[idx].pipeline_id == pipe_id)
			return idx;

	LOG_ERR_COMP(dev, "couldn't find configuration for connected pipeline %u",
		 pipe_id);
	return -EINVAL;
}

static void mux_prepare_active_look_up(struct comp_data *cd,
				       struct sof_sink *sink,
				       struct sof_source **sources)
{
	struct sof_source *source;
	int elem;
	int active_elem = 0;

	/* init pointers */
	for (elem = 0; elem < cd->lookup[0].num_elems; elem++) {
		source = sources[cd->lookup[0].copy_elem[elem].stream_id];
		if (!source)
			continue;

		if (cd->lookup[0].copy_elem[elem].in_ch >= source_get_channels(source) ||
		    cd->lookup[0].copy_elem[elem].out_ch >= sink_get_channels(sink)) {
			continue;
		}

		cd->active_lookup.copy_elem[active_elem] = cd->lookup[0].copy_elem[elem];
		active_elem++;
	}

	cd->active_lookup.num_elems = active_elem;
}

#if !CONFIG_COMP_MUX_MODULE
__cold static int demux_init(struct processing_module *mod)
{
	assert_can_be_cold();

	mod->max_sinks = MUX_MAX_STREAMS;

	return mux_demux_common_init(mod, SOF_COMP_DEMUX);
}

static struct mux_look_up *get_lookup_table(struct comp_dev *dev, struct comp_data *cd,
					    uint32_t pipe_id)
{
	int i;

	for (i = 0; i < MUX_MAX_STREAMS; i++)
		if (cd->config.streams[i].pipeline_id == pipe_id)
			return &cd->lookup[i];

	LOG_ERR_COMP(dev, "couldn't find configuration for connected pipeline %u",
		 pipe_id);
	return 0;
}

static void demux_prepare_active_look_up(struct comp_data *cd,
					 struct sof_sink *sink,
					 struct sof_source *source,
					 struct mux_look_up *look_up)
{
	int elem;
	int active_elem = 0;

	/* init pointers */
	for (elem = 0; elem < look_up->num_elems; elem++) {
		if (look_up->copy_elem[elem].in_ch >= source_get_channels(source) ||
		    look_up->copy_elem[elem].out_ch >= sink_get_channels(sink)) {
			continue;
		}

		cd->active_lookup.copy_elem[active_elem] = look_up->copy_elem[elem];
		active_elem++;
	}

	cd->active_lookup.num_elems = active_elem;
}

/* process and copy stream data from source to sink buffers */
static int demux_process(struct processing_module *mod,
			 struct sof_source **sources, int num_of_sources,
			 struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_source *source;
	const void *source_data;
	const void *source_start;
	size_t source_size;
	size_t source_bytes;
	size_t frames;
	int ret;
	int i;

	LOG_DBG_COMP(dev, "entry");

	/* if there are no sources or sinks active, then there is nothing to do */
	if (num_of_sources == 0 || num_of_sinks == 0) {
		return 0;
	}

	source = sources[0];

	/* the same number of frames is distributed to every sink, so it is
	 * limited by both the source availability and every active sink's free
	 * space
	 */
	frames = source_get_data_frames_available(source);
	for (i = 0; i < num_of_sinks; i++) {
		if (sink_get_comp_state(sinks[i]) != dev->state) {
			LOG_WRN_COMP(dev, "the sink %d has diffrent state, culd not process", i);
			continue;
		}

		frames = MIN(frames, sink_get_free_frames(sinks[i]));
	}

	if (!frames) {
		return 0;
	}

	/* the source is read-only and shared by all sinks, so it is obtained
	 * once here and released once after all sinks have been served
	 */
	source_bytes = frames * source_get_frame_bytes(source);
	ret = source_get_data(source, source_bytes, &source_data, &source_start,
			      &source_size);
	if (ret) {
		return ret;
	}

	/* produce output, one sink at a time */
	for (i = 0; i < num_of_sinks; i++) {
		struct sof_sink *sink = sinks[i];
		uint32_t pipeline_id = sink_get_pipeline_id(sink);
		struct mux_look_up *look_up;

		/* skip sinks that are not in the same state as the component */
		if (sink_get_comp_state(sink) != dev->state) {
			continue;
		}

		/* return if configuration for this pipeline is missing */
		if (get_stream_index(dev, cd, pipeline_id) < 0) {
			source_release_data(source, 0);
			return -EINVAL;
		}

		look_up = get_lookup_table(dev, cd, pipeline_id);
		demux_prepare_active_look_up(cd, sink, source, look_up);
		ret = cd->demux(dev, sink, source, source_data, source_start,
				source_size, frames, &cd->active_lookup);
		if (ret) {
			source_release_data(source, 0);
			return ret;
		}
	}

	/* consume the processed data from the source */
	source_release_data(source, source_bytes);
	return 0;
}

static int demux_trigger(struct processing_module *mod, int cmd)
{
	/* Check for cross-pipeline sinks: in general foreign
	 * pipelines won't be started synchronously with ours (it's
	 * under control of host software), so output can't be
	 * guaranteed not to overflow.  Always set the
	 * overrun_permitted flag.  These sink components are assumed
	 * responsible for flushing/synchronizing the stream
	 * themselves.
	 */
	if (cmd == COMP_TRIGGER_PRE_START) {
		struct comp_buffer *b;
		struct comp_dev *sink_comp;

		comp_dev_for_each_consumer(mod->dev, b) {
			sink_comp = comp_buffer_get_sink_component(b);
			if (sink_comp && sink_comp->pipeline != mod->dev->pipeline)
				audio_stream_set_overrun(&b->stream, true);
		}
	}

	/* the module adapter sets the component state */
	return 0;
}
#endif

/* process and copy stream data from source to sink buffers */
static int mux_process(struct processing_module *mod,
		       struct sof_source **sources, int num_of_sources,
		       struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_sink *sink = sinks[0];
	struct sof_source *active_sources[MUX_MAX_STREAMS] = { NULL };
	struct cir_buf_source source_bufs[MUX_MAX_STREAMS] = { 0 };
	size_t source_bytes[MUX_MAX_STREAMS] = { 0 };
	struct cir_buf_sink sink_buf;
	size_t sink_bytes, size;
	size_t frames;
	int i, idx, ret;

	LOG_DBG_COMP(dev, "entry");

	/* if there are no sources or sinks active, then there is nothing to do */
	if (num_of_sinks == 0 || num_of_sources == 0) {
		return 0;
	}

	/* the same number of frames is taken from every active source and
	 * written to the single sink, so it is limited by both the sink free
	 * space and every active source's availability
	 */
	frames = sink_get_free_frames(sink);
	for (i = 0; i < num_of_sources; i++) {
		struct sof_source *source = sources[i];

		/* skip sources that are not in the same state as the component */
		if (source_get_comp_state(source) != dev->state) {
			continue;
		}

		/* map the source to its configured stream index */
		idx = get_stream_index(dev, cd, source_get_pipeline_id(source));
		if (idx < 0) {
			return idx;
		}

		active_sources[idx] = source;
		frames = MIN(frames, source_get_data_frames_available(source));
	}

	if (!frames) {
		return 0;
	}

	/* build the active routing table for the current connections */
	mux_prepare_active_look_up(cd, sink, active_sources);

	/* acquire the single sink circular buffer for the whole period */
	sink_bytes = frames * sink_get_frame_bytes(sink);
	ret = sink_get_buffer(sink, sink_bytes, &sink_buf.ptr, &sink_buf.buf_start, &size);
	if (ret) {
		return ret;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + size;

	/* acquire every active source circular buffer */
	for (i = 0; i < MUX_MAX_STREAMS; i++) {
		if (!active_sources[i]) {
			continue;
		}

		source_bytes[i] = frames * source_get_frame_bytes(active_sources[i]);
		ret = source_get_data(active_sources[i], source_bytes[i], &source_bufs[i].ptr,
				      &source_bufs[i].buf_start, &size);
		if (ret) {
			/* release the sources acquired so far and the sink */
			for (--i; i >= 0; i--)
				if (active_sources[i]) {
					source_release_data(active_sources[i], 0);
				}
			sink_commit_buffer(sink, 0);
			return ret;
		}
		source_bufs[i].buf_end = (const char *)source_bufs[i].buf_start + size;
	}

	/* produce output */
	cd->mux(dev, sink, &sink_buf, active_sources, source_bufs, frames, &cd->active_lookup);

	/* commit the produced data and consume from every active source */
	sink_commit_buffer(sink, sink_bytes);
	for (i = 0; i < MUX_MAX_STREAMS; i++)
		if (active_sources[i]) {
			source_release_data(active_sources[i], source_bytes[i]);
		}

	return 0;
}

static int mux_reset(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int dir = dev->pipeline->source_comp->direction;

	LOG_DBG_COMP(dev, "entry");

	if (dir == SOF_IPC_STREAM_PLAYBACK) {
		for (int i = 0; i < mod->num_of_sources; i++) {
			int state = source_get_comp_state(mod->sources[i]);

			/* only mux the sources with the same state with mux */
			if (state > COMP_STATE_READY)
				/* should not reset the downstream components */
				return PPL_STATUS_PATH_STOP;
		}
	}

	cd->mux = NULL;
	cd->demux = NULL;
	return 0;
}

static int mux_prepare(struct processing_module *mod,
		       struct sof_source **sources, int num_of_sources,
		       struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_dev *dev = mod->dev;
	struct comp_data *cd = module_get_private_data(mod);
	int ret;

	LOG_DBG_COMP(dev, "entry");

	ret = mux_params(mod);
	if (ret < 0)
		return ret;

	if (cd->comp_type == SOF_COMP_MUX)
		cd->mux = mux_get_processing_function(mod);
	else
		cd->demux = demux_get_processing_function(mod);

	if (!cd->mux && !cd->demux) {
		LOG_ERR_COMP(dev, "Invalid configuration, couldn't find suitable processing function.");
		return -EINVAL;
	}

	/* prepare downstream */
	return 0;
}

__cold static int mux_get_config(struct processing_module *mod,
				 uint32_t config_id, uint32_t *data_offset_size,
				 uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	struct comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	LOG_DBG_COMP(mod->dev, "entry");

	return comp_data_blob_get_cmd(cd->model_handler, cdata, fragment_size);
}

__cold static int mux_set_config(struct processing_module *mod, uint32_t config_id,
				 enum module_cfg_fragment_position pos, uint32_t data_offset_size,
				 const uint8_t *fragment, size_t fragment_size, uint8_t *response,
				 size_t response_size)
{
	struct comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	LOG_DBG_COMP(mod->dev, "entry");

	return comp_data_blob_set(cd->model_handler, pos, data_offset_size,
				  fragment, fragment_size);
}

static const struct module_interface mux_interface = {
	.init = mux_init,
	.set_configuration = mux_set_config,
	.get_configuration = mux_get_config,
	.prepare = mux_prepare,
	.process = mux_process,
	.reset = mux_reset,
	.free = mux_free,
};

#if !CONFIG_COMP_MUX_MODULE
static const struct module_interface demux_interface = {
	.init = demux_init,
	.set_configuration = mux_set_config,
	.get_configuration = mux_get_config,
	.prepare = mux_prepare,
	.process = demux_process,
	.trigger = demux_trigger,
	.reset = mux_reset,
	.free = mux_free,
};
#endif

#if CONFIG_COMP_MUX_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest[] __section(".module") __used = {
	SOF_LLEXT_MODULE_MANIFEST("MUX", &mux_interface, 1, SOF_REG_UUID(mux4), 15),
	/*
	 * The demux entry is removed because mtl.toml doesn't have an entry
	 * for it. Once that is fixed, the manifest line below can be
	 * re-activated:
	 * SOF_LLEXT_MODULE_MANIFEST("DEMUX", demux_llext_entry, 1, SOF_REG_UUID(demux), 15),
	 */
};

SOF_LLEXT_BUILDINFO;

#else

DECLARE_MODULE_ADAPTER(mux_interface, MUX_UUID, mux_tr);
SOF_MODULE_INIT(mux, sys_comp_module_mux_interface_init);

DECLARE_MODULE_ADAPTER(demux_interface, demux_uuid, demux_tr);
SOF_MODULE_INIT(demux, sys_comp_module_demux_interface_init);

#endif
