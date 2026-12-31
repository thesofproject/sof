// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Google LLC. All rights reserved.
//
// Author: Pin-chih Lin <johnylin@google.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/module_adapter/module/period.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/format.h>
#include <sof/audio/ipc-config.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/ipc/msg.h>
#include <sof/lib/cold.h>
#include <sof/lib/uuid.h>
#include <sof/math/numbers.h>
#include <zephyr/logging/log.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <module/module/llext.h>
#include <module/module/init.h>
#include <rtos/string.h>
#include <sof/common.h>
#include <zephyr/sys/dlist.h>
#include <sof/ut.h>
#include <user/eq.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "drc.h"
#include "drc_algorithm.h"

LOG_MODULE_DECLARE(drc, CONFIG_SOF_LOG_LEVEL);

extern const struct sof_uuid drc_uuid;

/* Called from drc_process(), so cannot be __cold */
static int drc_setup(struct processing_module *mod, unsigned int channels, uint32_t rate)
{
	struct drc_comp_data *cd = module_get_private_data(mod);
	size_t sample_bytes = get_sample_bytes(cd->source_format);
	int ret;

	/* Reset any previous state */
	drc_reset_state(mod, &cd->state);

	/* Allocate pre-delay buffers */
	ret = drc_init_pre_delay_buffers(mod, &cd->state, sample_bytes, channels);
	if (ret < 0)
		return ret;

	/* Set pre-dely time */
	return drc_set_pre_delay_time(&cd->state, cd->config->params.pre_delay_time, rate);
}

static int drc_validator(struct comp_dev *dev, void *new_data, uint32_t new_data_size)
{
	struct sof_drc_config *config = new_data;

	if (new_data_size != sizeof(struct sof_drc_config) ||
	    new_data_size != config->size) {
		LOG_ERR_COMP(dev, "invalid configuration blob, size %u, expected %zu",
			 new_data_size, sizeof(struct sof_drc_config));
		return -EINVAL;
	}

	return 0;
}

/*
 * End of DRC setup code. Next the standard component methods.
 */

__cold static int drc_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct drc_comp_data *cd;
	int ret;

	assert_can_be_cold();

	LOG_INF_COMP(dev, "entry");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;

	/* Handler for configuration data */
	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		LOG_ERR_COMP(dev, "mod_data_blob_handler_new() failed.");
		ret = -ENOMEM;
		goto cd_fail;
	}

	/* Reject malformed blobs at IPC time so a bad run-time update cannot
	 * replace the working configuration.
	 */
	comp_data_blob_set_validator(cd->model_handler, drc_validator);

	drc_reset_state(mod, &cd->state);

	/* Initialize DRC to enabled. If defined by topology, a control may set
	 * enabled to false before prepare() or during streaming with the switch
	 * control from user space.
	 */
	cd->enabled = true;
	cd->enable_switch = true;
	return 0;

cd_fail:
	mod_data_blob_handler_free(mod, cd->model_handler);
	mod_free(mod, cd);
	return ret;
}

__cold static int drc_free(struct processing_module *mod)
{
	struct drc_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	mod_data_blob_handler_free(mod, cd->model_handler);
	mod_free(mod, cd);
	return 0;
}

__cold static int drc_set_config(struct processing_module *mod, uint32_t param_id,
				 enum module_cfg_fragment_position pos, uint32_t data_offset_size,
				 const uint8_t *fragment, size_t fragment_size, uint8_t *response,
				 size_t response_size)
{
	struct drc_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "entry");

#if CONFIG_IPC_MAJOR_4
	struct sof_ipc4_control_msg_payload *ctl = (struct sof_ipc4_control_msg_payload *)fragment;

	switch (param_id) {
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID:
		if (ctl->id == SOF_DRC_CTRL_INDEX_ENABLE_SWITCH &&
		    ctl->num_elems == SOF_DRC_NUM_ELEMS_ENABLE_SWITCH) {
			cd->enable_switch = ctl->chanv[0].value;
			LOG_INF_COMP(dev, "enable_switch = %d", cd->enable_switch);
		} else {
			LOG_ERR_COMP(dev, "Illegal switch control id = %d, num_elems = %d",
				 ctl->id, ctl->num_elems);
			return -EINVAL;
		}

		return 0;

	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
		LOG_ERR_COMP(dev, "illegal control.");
		return -EINVAL;
	}
#endif

	LOG_INF_COMP(dev, "bytes control");
	return comp_data_blob_set(cd->model_handler, pos, data_offset_size, fragment,
				  fragment_size);
}

__cold static int drc_get_config(struct processing_module *mod,
				 uint32_t config_id, uint32_t *data_offset_size,
				 uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	struct drc_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	LOG_INF_COMP(mod->dev, "entry");

	return comp_data_blob_get_cmd(cd->model_handler, cdata, fragment_size);
}

static int drc_process(struct processing_module *mod,
		       struct sof_source **sources,
		       int num_of_sources,
		       struct sof_sink **sinks,
		       int num_of_sinks)
{
	struct drc_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_source *source = sources[0];
	struct sof_sink *sink = sinks[0];
	struct cir_buf_source source_buf;
	struct cir_buf_sink sink_buf;
	size_t source_frame_bytes = source_get_frame_bytes(source);
	size_t sink_frame_bytes = sink_get_frame_bytes(sink);
	size_t source_bytes, sink_bytes;
	size_t source_buf_size, sink_buf_size;
	size_t frames;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	/* Check for changed configuration */
	if (comp_is_new_data_blob_available(cd->model_handler)) {
		cd->config = comp_get_data_blob(cd->model_handler, NULL, NULL);
		ret = drc_setup(mod, source_get_channels(source),
				source_get_rate(source));
		if (ret < 0) {
			LOG_ERR_COMP(dev, "drc_copy(), failed DRC setup");
			return ret;
		}

		/* If new configuration blob is received in pass-through mode, and it
		 * has params.enabled true, then find the DRC processing function.
		 */
		if (cd->drc_func == drc_default_pass && cd->config->params.enabled)
			cd->drc_func = drc_find_proc_func(cd->source_format);

		/* If new configuration blob has params.enabled false, then it is safe
		 * to switch to pass-through mode.
		 */
		if (!cd->config->params.enabled)
			cd->drc_func = drc_default_pass;
	}

	/* Control pass-though in processing function with switch control */
	cd->enabled = cd->config && cd->config->params.enabled && cd->enable_switch;

	frames = source_sink_avail_frames_aligned(source, sink);
	if (!frames)
		return 0;

	source_bytes = frames * source_frame_bytes;
	sink_bytes = frames * sink_frame_bytes;

	/* acquire source and sink circular buffers for the whole period */
	ret = source_get_data(source, source_bytes, &source_buf.ptr,
			      &source_buf.buf_start, &source_buf_size);
	if (ret < 0)
		return ret;
	if (source_buf_size < source_bytes) {
		LOG_ERR_COMP(dev, "source buffer size %zu is insufficient for %zu bytes",
			 source_buf_size, source_bytes);
		source_release_data(source, 0);
		return -EINVAL;
	}
	source_buf.buf_end = (const char *)source_buf.buf_start + source_buf_size;

	ret = sink_get_buffer(sink, sink_bytes, &sink_buf.ptr, &sink_buf.buf_start,
			      &sink_buf_size);
	if (ret < 0) {
		source_release_data(source, 0);
		return ret;
	}
	if (sink_buf_size < sink_bytes) {
		LOG_ERR_COMP(dev, "sink buffer size %zu is insufficient for %zu bytes",
			 sink_buf_size, sink_bytes);
		source_release_data(source, 0);
		sink_commit_buffer(sink, 0);
		return -EINVAL;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + sink_buf_size;

	cd->drc_func(mod, &source_buf, &sink_buf, frames);

	/* commit the consumed and produced data */
	source_release_data(source, source_bytes);
	sink_commit_buffer(sink, sink_bytes);
	return 0;
}

#if CONFIG_IPC_MAJOR_4
static void drc_params(struct processing_module *mod, struct sof_source *source,
		       struct sof_sink *sink)
{
	struct sof_ipc_stream_params *params = mod->stream_params;
	struct comp_dev *dev = mod->dev;

	LOG_DBG_COMP(dev, "entry");

	ipc4_base_module_cfg_to_stream_params(&mod->priv.cfg.base_cfg, params);
	module_set_period_frames(mod, params->rate);

	/* The caller has verified, that sink and source buffers are connected */
	ipc4_update_sink_format(sink, &mod->priv.cfg.base_cfg.audio_fmt);
	ipc4_update_source_format(source, &mod->priv.cfg.base_cfg.audio_fmt);
}
#endif /* CONFIG_IPC_MAJOR_4 */

static int drc_prepare(struct processing_module *mod,
		       struct sof_source **sources, int num_of_sources,
		       struct sof_sink **sinks, int num_of_sinks)
{
	struct drc_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	unsigned int channels;
	int rate;
	int ret;

	LOG_INF_COMP(dev, "entry");

	/* DRC component will only ever have 1 source and 1 sink buffer */
	if (num_of_sources != 1 || num_of_sinks != 1) {
		LOG_ERR_COMP(dev, "expected 1 source and 1 sink, got %d sources and %d sinks",
			 num_of_sources, num_of_sinks);
		return -ENOTCONN;
	}

#if CONFIG_IPC_MAJOR_4
	drc_params(mod, sources[0], sinks[0]);
#endif

	/* get source data format */
	cd->source_format = source_get_frm_fmt(sources[0]);
	channels = sink_get_channels(sinks[0]);
	rate = sink_get_rate(sinks[0]);
	cd->channels = channels;

	/* Initialize DRC */
	LOG_INF_COMP(dev, "source_format=%d", cd->source_format);
	cd->config = comp_get_data_blob(cd->model_handler, NULL, NULL);

	if (cd->config) {
		ret = drc_setup(mod, channels, rate);
		if (ret < 0) {
			LOG_ERR_COMP(dev, "error: drc_setup failed.");
			return ret;
		}

		cd->drc_func = drc_find_proc_func(cd->source_format);
		if (!cd->drc_func) {
			LOG_ERR_COMP(dev, "No proc func");
			return -EINVAL;
		}

		/* Params.enabled in the configuration blob is the master switch of DRC.
		 * The enable switch control does not have impact if this is not set to
		 * true. When false it is safe to use fast pass-through copy. A
		 * non-enabled blob can be used when same pipeline is used for both
		 * headphone and speaker where DRC should be off for headphone mode.
		 */
		if (!cd->config->params.enabled)
			cd->drc_func = drc_default_pass;

		LOG_INF_COMP(dev, "DRC mode: %s (master enabled=%d)",
			  cd->drc_func != drc_default_pass ? "ACTIVE COMPRESSOR" : "PASSTHROUGH",
			  cd->config->params.enabled);
	} else {
		/* Generic function for all formats */
		cd->drc_func = drc_default_pass;
		LOG_INF_COMP(dev, "DRC mode: PASSTHROUGH (no config blob)");
	}

	LOG_INF_COMP(dev, "DRC is configured.");
	return 0;
}

static int drc_reset(struct processing_module *mod)
{
	struct drc_comp_data *cd = module_get_private_data(mod);

	drc_reset_state(mod, &cd->state);

	return 0;
}

/*
 * Not static on purpose: with the DRC algorithm in the aux1_drc library
 * module, this is the only global symbol left in the DRC llext module.
 * Zephyr llext_load() fails for an extension without global function or
 * object symbols: llext_count_export_syms() returns zero, and then
 * llext_allocate_symtab() calls llext_alloc_metadata(0), which returns
 * NULL for a zero size, and the load fails with -ENOMEM ("Failed to
 * allocate extension symbol table"). This can be removed once Zephyr
 * handles it, e.g. with an early "if (!sym_tab->sym_cnt) return 0;" in
 * llext_allocate_symtab() in subsys/llext/llext_load.c, as the rest of
 * the loader already copes with an empty symbol table.
 */
const struct module_interface drc_interface = {
	.init = drc_init,
	.prepare = drc_prepare,
	.process = drc_process,
	.set_configuration = drc_set_config,
	.get_configuration = drc_get_config,
	.reset = drc_reset,
	.free = drc_free
};

#if CONFIG_COMP_DRC_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("DRC", &drc_interface, 1, SOF_REG_UUID(drc), 40);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_MODULE_ADAPTER(drc_interface, drc_uuid, drc_tr);
SOF_MODULE_INIT(drc, sys_comp_module_drc_interface_init);

#if CONFIG_STATIC_PIPELINE
#include <sof/audio/pipeline/static_pipeline.h>

static int drc_static_apply_switch(struct comp_dev *dev, uint32_t channels, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);

	if (!mod) {
		LOG_ERR_COMP(dev, "drc_static_apply_switch: NULL processing module");
		return -EINVAL;
	}

	struct drc_comp_data *cd = module_get_private_data(mod);

	if (!cd) {
		LOG_ERR_COMP(dev, "drc_static_apply_switch: NULL private data");
		return -EINVAL;
	}

	/* Update switch state and recompute active enabled state immediately */
	cd->enable_switch = (val != 0);
	cd->enabled = cd->config && cd->config->params.enabled && cd->enable_switch;
	return 0;
}

static struct sof_static_module_ops drc_static_ops = {
	.uuid = &drc_uuid,
	.apply_switch = drc_static_apply_switch,
};

DECLARE_STATIC_MODULE_OPS(drc, &drc_static_ops);
#endif /* CONFIG_STATIC_PIPELINE */

#endif
