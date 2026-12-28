// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2019 Intel Corporation. All rights reserved.
//
// Author: Lech Betlej <lech.betlej@linux.intel.com>

/**
 * \file
 * \brief Audio channel selection component. In case 1 output channel is
 * \brief selected in topology the component provides the selected channel on
 * \brief output. In case 2 or 4 channels are selected on output the component
 * \brief works in a passthrough mode.
 * \authors Lech Betlej <lech.betlej@linux.intel.com>
 */

#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/period.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/selector.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/ipc-config.h>
#include <sof/common.h>
#include <zephyr/sys/__assert.h>
#include <sof/ipc/msg.h>
#include <sof/lib/alloc.h>
#include <module/module/init.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/lib/string.h>
#include <zephyr/logging/log.h>
#include <sof/ut.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <kernel/abi.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#if CONFIG_IPC_MAJOR_4
#define SEL_MAX_CONFIG_BLOB_SIZE (SEL_MAX_NUM_CONFIGS * sizeof(struct ipc4_selector_coeffs_config))
#endif

LOG_MODULE_REGISTER(selector, CONFIG_SOF_LOG_LEVEL);

#if CONFIG_IPC_MAJOR_3
static const struct comp_driver comp_selector;

SOF_DEFINE_REG_UUID(selector);

static int selector_verify_params(struct comp_dev *dev,
				  struct sof_ipc_stream_params *params)
{
	struct comp_data *cd = comp_get_drvdata(dev);
	struct comp_buffer *buffer, *sinkb;
	uint32_t in_channels;
	uint32_t out_channels;

	LOG_DBG_COMP(dev, "entry");

	sinkb = comp_dev_get_first_data_consumer(dev);

	/* check whether params->channels (received from driver) are equal to
	 * cd->config.in_channels_count (PLAYBACK) or
	 * cd->config.out_channels_count (CAPTURE) set during creating selector
	 * component in selector_new() or in selector_ctrl_set_data().
	 * cd->config.in/out_channels_count = 0 means that it can vary.
	 */
	if (dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		/* fetch sink buffer for playback */
		buffer = comp_dev_get_first_data_consumer(dev);
		if (cd->config.in_channels_count &&
		    cd->config.in_channels_count != params->channels) {
			LOG_ERR_COMP(dev, "src in_channels_count does not match pcm channels");
			return -EINVAL;
		}
		in_channels = cd->config.in_channels_count;

		/* if cd->config.out_channels_count are equal to 0
		 * (it can vary), we set params->channels to sink buffer
		 * channels, which were previously set in
		 * pipeline_comp_hw_params()
		 */
		out_channels = cd->config.out_channels_count ?
			cd->config.out_channels_count : audio_stream_get_channels(&buffer->stream);
		params->channels = out_channels;
	} else {
		/* fetch source buffer for capture */
		buffer = comp_dev_get_first_data_producer(dev);
		if (cd->config.out_channels_count &&
		    cd->config.out_channels_count != params->channels) {
			LOG_ERR_COMP(dev, "src in_channels_count does not match pcm channels");
			return -EINVAL;
		}
		out_channels = cd->config.out_channels_count;

		/* if cd->config.in_channels_count are equal to 0
		 * (it can vary), we set params->channels to source buffer
		 * channels, which were previously set in
		 * pipeline_comp_hw_params()
		 */
		in_channels = cd->config.in_channels_count ?
			cd->config.in_channels_count : audio_stream_get_channels(&buffer->stream);
		params->channels = in_channels;
	}

	/* Set buffer params */
	buffer_set_params(buffer, params, BUFFER_UPDATE_FORCE);

	/* set component period frames */
	component_set_nearest_period_frames(dev, audio_stream_get_rate(&sinkb->stream));

	/* verify input channels */
	switch (in_channels) {
	case SEL_SOURCE_2CH:
	case SEL_SOURCE_4CH:
		break;
	default:
		LOG_ERR_COMP(dev, "in_channels = %u", in_channels);
		return -EINVAL;
	}

	/* verify output channels */
	switch (out_channels) {
	case SEL_SINK_1CH:
		break;
	case SEL_SINK_2CH:
	case SEL_SINK_4CH:
		/* verify proper channels for passthrough mode */
		if (in_channels != out_channels) {
			LOG_ERR_COMP(dev, "in_channels = %u, out_channels = %u"
				 , in_channels, out_channels);
			return -EINVAL;
		}
		break;
	default:
		LOG_ERR_COMP(dev, "out_channels = %u"
			 , out_channels);
		return -EINVAL;
	}

	if (cd->config.sel_channel > (params->channels - 1)) {
		LOG_ERR_COMP(dev, "ch_idx = %u"
			 , cd->config.sel_channel);
		return -EINVAL;
	}

	return 0;
}

static struct comp_dev *selector_new(const struct comp_driver *drv,
				     const struct comp_ipc_config *config,
				     const void *spec)
{
	const struct ipc_config_process *ipc_process = spec;
	size_t bs = ipc_process->size;
	struct comp_dev *dev;
	struct comp_data *cd;
	int ret;

	LOG_DBG("selector_new()");

	dev = comp_alloc(drv, sizeof(*dev));
	if (!dev)
		return NULL;
	dev->ipc_config = *config;

	cd = rzalloc(SOF_MEM_FLAG_USER, sizeof(*cd));
	if (!cd) {
		comp_free_device(dev);
		return NULL;
	}

	comp_set_drvdata(dev, cd);

	if (ipc_process && ipc_process->data && bs > 0) {
		ret = memcpy_s(&cd->config, sizeof(cd->config), ipc_process->data, bs);
		if (ret) {
			rfree(cd);
			comp_free_device(dev);
			return NULL;
		}
	} else {
		/* Defaults: 2 channels in/out, channel 0 selected */
		cd->config.in_channels_count = 2;
		cd->config.out_channels_count = 2;
		cd->config.sel_channel = 0;
	}

	dev->state = COMP_STATE_READY;
	return dev;
}

/**
 * \brief Frees selector component.
 * \param[in,out] dev Selector base component device.
 */
static void selector_free(struct comp_dev *dev)
{
	struct comp_data *cd = comp_get_drvdata(dev);

	LOG_DBG_COMP(dev, "entry");

	rfree(cd);
	comp_free_device(dev);
}

/**
 * \brief Sets selector component audio stream parameters.
 * \param[in,out] dev Selector base component device.
 * \return Error code.
 *
 * All done in prepare since we need to know source and sink component params.
 */
static int selector_params(struct comp_dev *dev,
			   struct sof_ipc_stream_params *params)
{
	int err;

	LOG_DBG_COMP(dev, "entry");

	err = selector_verify_params(dev, params);
	if (err < 0) {
		LOG_ERR_COMP(dev, "pcm params verification failed.");
		return -EINVAL;
	}

	return 0;
}

/**
 * \brief Sets selector control command.
 * \param[in,out] dev Selector base component device.
 * \param[in,out] cdata Control command data.
 * \return Error code.
 */
static int selector_ctrl_set_data(struct comp_dev *dev,
				  struct sof_ipc_ctrl_data *cdata)
{
	struct comp_data *cd = comp_get_drvdata(dev);
	struct comp_buffer *src;
	struct sof_sel_config *cfg;
	uint32_t src_channels;
	int ret = 0;

	switch (cdata->cmd) {
	case SOF_CTRL_CMD_BINARY:
		LOG_DBG_COMP(dev, "SOF_CTRL_CMD_BINARY");

		if (cdata->data->size < sizeof(struct sof_sel_config)) {
			LOG_ERR_COMP(dev, "invalid config blob size %u", cdata->data->size);
			return -EINVAL;
		}

		cfg = (struct sof_sel_config *)
		      ASSUME_ALIGNED(&cdata->data->data, 4);

		/*
		 * The config validated at .params() time can be replaced here at
		 * runtime, so re-validate the new channel counts and selected
		 * channel before accepting them; otherwise an out-of-range value
		 * later indexes past the source channels in the copy routine.
		 */
		switch (cfg->in_channels_count) {
		case 0:
		case SEL_SOURCE_1CH:
		case SEL_SOURCE_2CH:
		case SEL_SOURCE_4CH:
			break;
		default:
			LOG_ERR_COMP(dev, "invalid in_channels_count %u",
				 cfg->in_channels_count);
			return -EINVAL;
		}

		switch (cfg->out_channels_count) {
		case 0:
		case SEL_SINK_1CH:
		case SEL_SINK_2CH:
		case SEL_SINK_4CH:
			break;
		default:
			LOG_ERR_COMP(dev, "invalid out_channels_count %u",
				 cfg->out_channels_count);
			return -EINVAL;
		}

		/* sel_channel indexes the source channels, so it must be below
		 * the source channel count, otherwise the copy routine reads
		 * past the end of each source frame. The copy routine strides by
		 * the live producer stream channel count, so when the source is
		 * already connected that live count is the authority for both the
		 * selected channel and any fixed input count; before connection
		 * fall back to the configured input count. Always cap by the
		 * maximum supported source width.
		 */
		src = comp_dev_get_first_data_producer(dev);
		if (src)
			src_channels = audio_stream_get_channels(&src->stream);
		else
			src_channels = cfg->in_channels_count;

		/* A fixed (non-zero) input count must not exceed the live source
		 * width, otherwise sel_channel could be accepted below the
		 * requested count yet still index past the actual stream.
		 */
		if (src && cfg->in_channels_count &&
		    cfg->in_channels_count > src_channels) {
			LOG_ERR_COMP(dev, "in_channels_count %u exceeds source channels %u",
				 cfg->in_channels_count, src_channels);
			return -EINVAL;
		}

		if (cfg->sel_channel >= SEL_SOURCE_4CH ||
		    (src_channels && cfg->sel_channel >= src_channels)) {
			LOG_ERR_COMP(dev, "invalid sel_channel %u (source channels %u)",
				 cfg->sel_channel, src_channels);
			return -EINVAL;
		}

		/* Just set the configuration */
		cd->config.in_channels_count = cfg->in_channels_count;
		cd->config.out_channels_count = cfg->out_channels_count;
		cd->config.sel_channel = cfg->sel_channel;
		break;
	default:
		LOG_ERR_COMP(dev, "invalid cdata->cmd = %u",
			 cdata->cmd);
		ret = -EINVAL;
		break;
	}

	return ret;
}

/**
 * \brief Gets selector control command.
 * \param[in,out] dev Selector base component device.
 * \param[in,out] cdata Selector command data.
 * \param[in] size Command data size.
 * \return Error code.
 */
static int selector_ctrl_get_data(struct comp_dev *dev,
				  struct sof_ipc_ctrl_data *cdata, int size)
{
	struct comp_data *cd = comp_get_drvdata(dev);

	int ret = 0;

	switch (cdata->cmd) {
	case SOF_CTRL_CMD_BINARY:
		LOG_DBG_COMP(dev, "SOF_CTRL_CMD_BINARY");
		if (size < sizeof(cd->config))
			return -EINVAL;

		/* Copy back to user space */
		ret = memcpy_s(cdata->data->data,
			       size, &cd->config,
			       sizeof(cd->config));
		__ASSERT_NO_MSG(!ret);

		cdata->data->abi = SOF_ABI_VERSION;
		cdata->data->size = sizeof(cd->config);
		break;

	default:
		LOG_ERR_COMP(dev, "invalid cdata->cmd");
		ret = -EINVAL;
		break;
	}

	return ret;
}

/**
 * \brief Used to pass standard and bespoke commands (with data) to component.
 * \param[in,out] dev Selector base component device.
 * \param[in] cmd Command type.
 * \param[in,out] data Control command data.
 * \param[in] max_data_size Command max data size.
 * \return Error code.
 */
static int selector_cmd(struct comp_dev *dev, int cmd, void *data,
			int max_data_size)
{
	struct sof_ipc_ctrl_data *cdata = ASSUME_ALIGNED(data, 4);
	int ret = 0;

	LOG_DBG_COMP(dev, "entry");

	switch (cmd) {
	case COMP_CMD_SET_DATA:
		ret = selector_ctrl_set_data(dev, cdata);
		break;
	case COMP_CMD_GET_DATA:
		ret = selector_ctrl_get_data(dev, cdata, max_data_size);
		break;
	case COMP_CMD_SET_VALUE: {
		struct comp_data *cd = comp_get_drvdata(dev);
		if (cd && cdata->cmd == SOF_CTRL_CMD_ENUM) {
			if (cdata->num_elems != 1)
				return -EINVAL;
			uint32_t val = cdata->chanv[0].value;
			struct comp_buffer *sourceb = comp_dev_get_first_data_producer(dev);
			uint32_t in_ch = sourceb ? audio_stream_get_channels(&sourceb->stream) :
						  CONFIG_PLATFORM_MAX_CHANNELS;
			if (val >= in_ch || val >= CONFIG_PLATFORM_MAX_CHANNELS)
				return -EINVAL;
			cd->config.sel_channel = val;
		}
		break;
	}
	case COMP_CMD_GET_VALUE: {
		struct comp_data *cd = comp_get_drvdata(dev);
		if (cd && cdata->cmd == SOF_CTRL_CMD_ENUM) {
			cdata->num_elems = 1;
			cdata->chanv[0].channel = 0;
			cdata->chanv[0].value = cd->config.sel_channel;
		}
		break;
	}
	default:
		LOG_ERR_COMP(dev, "invalid command");
		ret = -EINVAL;
	}

	return ret;
}

/**
 * \brief Sets component state.
 * \param[in,out] dev Selector base component device.
 * \param[in] cmd Command type.
 * \return Error code.
 */
static int selector_trigger(struct comp_dev *dev, int cmd)
{
	struct comp_buffer *sourceb;
	struct comp_dev *source_comp;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	sourceb = comp_dev_get_first_data_producer(dev);
	if (!sourceb) {
		LOG_ERR_COMP(dev, "source disconnected");
		return -ENODEV;
	}

	ret = comp_set_state(dev, cmd);
	if (ret < 0)
		return ret;
	if (ret == COMP_STATUS_STATE_ALREADY_SET)
		ret = 0;

	/* TODO: remove in the future after adding support for case when
	 * kpb_init_draining() and kpb_draining_task() are interrupted by
	 * new pipeline_task()
	 */
	/* The source buffer may be present without an attached producer
	 * component (e.g. a partially connected pipeline), so guard against a
	 * NULL source component before dereferencing it.
	 */
	source_comp = comp_buffer_get_source_component(sourceb);

	return source_comp && dev_comp_type(source_comp) == SOF_COMP_KPB ?
		PPL_STATUS_PATH_TERMINATE : ret;
}

/**
 * \brief Copies and processes stream data.
 * \param[in,out] dev Selector base component device.
 * \return Error code.
 */
static int selector_copy(struct comp_dev *dev)
{
	struct comp_data *cd = comp_get_drvdata(dev);
	struct comp_buffer *sink, *source;
	struct sof_source *src;
	struct sof_sink *snk;
	size_t frames;

	LOG_DBG_COMP(dev, "entry");

	/* selector component will have 1 source and 1 sink buffer */
	source = comp_dev_get_first_data_producer(dev);
	sink = comp_dev_get_first_data_consumer(dev);

	src = audio_buffer_get_source(&source->audio_buffer);
	snk = audio_buffer_get_sink(&sink->audio_buffer);

	if (!source_get_data_available(src))
		return PPL_STATUS_PATH_STOP;

	frames = MIN(source_get_data_frames_available(src),
		     sink_get_free_frames(snk));

	LOG_DBG_COMP(dev, "frames = 0x%zx", frames);

	if (!frames)
		return 0;

	/* copy selected channels from in to out */
	return cd->sel_func(dev, snk, src, frames);
}

/**
 * \brief Prepares selector component for processing.
 * \param[in,out] dev Selector base component device.
 * \return Error code.
 */
static int selector_prepare(struct comp_dev *dev)
{
	struct comp_data *cd = comp_get_drvdata(dev);
	struct comp_buffer *sinkb, *sourceb;
	size_t sink_size;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	ret = comp_set_state(dev, COMP_TRIGGER_PREPARE);
	if (ret < 0)
		return ret;

	if (ret == COMP_STATUS_STATE_ALREADY_SET)
		return PPL_STATUS_PATH_STOP;

	/* selector component will have 1 source and 1 sink buffer */
	sourceb = comp_dev_get_first_data_producer(dev);
	sinkb = comp_dev_get_first_data_consumer(dev);
	if (!sourceb || !sinkb) {
		LOG_ERR_COMP(dev, "no source or sink buffer");
		return -ENOTCONN;
	}

	/* get source data format and period bytes */
	cd->source_format = audio_stream_get_frm_fmt(&sourceb->stream);
	cd->source_period_bytes = audio_stream_period_bytes(&sourceb->stream, dev->frames);

	/* get sink data format and period bytes */
	cd->sink_format = audio_stream_get_frm_fmt(&sinkb->stream);
	cd->sink_period_bytes = audio_stream_period_bytes(&sinkb->stream, dev->frames);

	/* There is an assumption that sink component will report out
	 * proper number of channels [1] for selector to actually
	 * reduce channel count between source and sink
	 */
	LOG_DBG_COMP(dev, "sourceb->schannels = %u",
		 audio_stream_get_channels(&sourceb->stream));
	LOG_DBG_COMP(dev, "sinkb->channels = %u",
		 audio_stream_get_channels(&sinkb->stream));

	sink_size = audio_stream_get_size(&sinkb->stream);

	if (sink_size < cd->sink_period_bytes) {
		LOG_ERR_COMP(dev, "sink buffer size %zu is insufficient < %d",
			 sink_size, cd->sink_period_bytes);
		ret = -ENOMEM;
		goto err;
	}

	/* validate */
	if (cd->sink_period_bytes == 0) {
		LOG_ERR_COMP(dev, "cd->sink_period_bytes = 0, dev->frames = %u",
			 dev->frames);
		ret = -EINVAL;
		goto err;
	}

	if (cd->source_period_bytes == 0) {
		LOG_ERR_COMP(dev, "cd->source_period_bytes = 0, dev->frames = %u",
			 dev->frames);
		ret = -EINVAL;
		goto err;
	}

	cd->sel_func = sel_get_processing_function(dev);
	if (!cd->sel_func) {
		LOG_ERR_COMP(dev, "invalid cd->sel_func, cd->source_format = %u, cd->sink_format = %u, cd->out_channels_count = %u",
			 cd->source_format, cd->sink_format,
			 cd->config.out_channels_count);
		ret = -EINVAL;
		goto err;
	}

	return 0;

err:
	comp_set_state(dev, COMP_TRIGGER_RESET);
	return ret;
}

/**
 * \brief Resets selector component.
 * \param[in,out] dev Selector base component device.
 * \return Error code.
 */
static int selector_reset(struct comp_dev *dev)
{
	int ret;
	struct comp_data *cd = comp_get_drvdata(dev);

	LOG_DBG_COMP(dev, "entry");

	cd->source_period_bytes = 0;
	cd->sink_period_bytes = 0;
	cd->sel_func = NULL;

	ret = comp_set_state(dev, COMP_TRIGGER_RESET);

	return ret;
}

/* unused with Zephyr, generates no output */

/** \brief Selector component definition. */
static const struct comp_driver comp_selector = {
	.type	= SOF_COMP_SELECTOR,
	.uid	= SOF_RT_UUID(selector_uuid),
	.ops	= {
		.create		= selector_new,
		.free		= selector_free,
		.params		= selector_params,
		.cmd		= selector_cmd,
		.trigger	= selector_trigger,
		.copy		= selector_copy,
		.prepare	= selector_prepare,
		.reset		= selector_reset,
	},
};

static struct comp_driver_info comp_selector_info = {
	.drv = &comp_selector,
};

/** \brief Initializes selector component. */
UT_STATIC int sys_comp_selector_init(void)
{
	return comp_register(&comp_selector_info);
}

DECLARE_MODULE(sys_comp_selector_init);
SOF_MODULE_INIT(selector, sys_comp_selector_init);

#else

SOF_DEFINE_REG_UUID(selector4);

static void build_config(struct comp_data *cd, struct module_config *cfg)
{
	enum sof_ipc_frame frame_fmt, valid_fmt;
	const struct sof_selector_ipc4_config *sel_cfg = &cd->sel_ipc4_cfg;
	const struct ipc4_audio_format *out_fmt;
	int i;

	if (cd->sel_ipc4_cfg.init_payload_fmt == IPC4_SEL_INIT_PAYLOAD_BASE_WITH_EXT)
		out_fmt = &sel_cfg->pin_cfg.out_pin.audio_fmt;
	else
		out_fmt = &sel_cfg->output_format;

	audio_stream_fmt_conversion(cfg->base_cfg.audio_fmt.depth,
				    cfg->base_cfg.audio_fmt.valid_bit_depth,
				    &frame_fmt, &valid_fmt,
				    cfg->base_cfg.audio_fmt.s_type);
	cd->source_format = frame_fmt;
	cd->source_valid_format = valid_fmt;

	audio_stream_fmt_conversion(out_fmt->depth, out_fmt->valid_bit_depth,
				    &frame_fmt, &valid_fmt, out_fmt->s_type);
	cd->sink_format = frame_fmt;
	cd->sink_valid_format = valid_fmt;

	cd->config.in_channels_count = cfg->base_cfg.audio_fmt.channels_count;
	cd->config.out_channels_count = out_fmt->channels_count;

	/* Build default coefficient array (unity Q10 on diagonal, i.e. pass-through mode) */
	memset(&cd->coeffs_config, 0, sizeof(cd->coeffs_config));
	for (i = 0; i < MIN(SEL_SOURCE_CHANNELS_MAX, SEL_SINK_CHANNELS_MAX); i++)
		cd->coeffs_config.coeffs[i][i] = SEL_COEF_ONE_Q10;
}

static int selector_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct module_config *cfg = &md->cfg;
	const struct ipc4_base_module_extended_cfg *init_cfg_ext;
	const struct sof_selector_avs_ipc4_config *init_cfg_out_fmt;
	enum ipc4_selector_init_payload_fmt payload_fmt;
	struct comp_data *cd;
	size_t base_cfg_size;
	size_t bs[2];
	int ret;

	LOG_DBG_COMP(mod->dev, "entry");

	init_cfg_ext = cfg->init_data;
	init_cfg_out_fmt = cfg->init_data;
	base_cfg_size = sizeof(struct ipc4_base_module_cfg);
	bs[0] = ipc4_calc_base_module_cfg_ext_size(SEL_NUM_IN_PIN_FMTS,
						   SEL_NUM_OUT_PIN_FMTS);
	bs[1] = sizeof(struct ipc4_audio_format);

	if (cfg->size == base_cfg_size + bs[0]) {
		payload_fmt = IPC4_SEL_INIT_PAYLOAD_BASE_WITH_EXT;

		if (init_cfg_ext->base_cfg_ext.nb_input_pins != SEL_NUM_IN_PIN_FMTS ||
		    init_cfg_ext->base_cfg_ext.nb_output_pins != SEL_NUM_OUT_PIN_FMTS) {
			LOG_ERR_COMP(mod->dev, "Invalid pin configuration");
			return -EINVAL;
		}
	} else if (cfg->size == base_cfg_size + bs[1]) {
		payload_fmt = IPC4_SEL_INIT_PAYLOAD_BASE_WITH_OUT_FMT;
	} else {
		LOG_ERR_COMP(mod->dev, "Invalid configuration size");
		return -EINVAL;
	}

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	cd->sel_ipc4_cfg.init_payload_fmt = payload_fmt;
	md->private = cd;

	if (payload_fmt == IPC4_SEL_INIT_PAYLOAD_BASE_WITH_EXT) {
		size_t size = sizeof(struct sof_selector_ipc4_pin_config);

		ret = memcpy_s(&cd->sel_ipc4_cfg.pin_cfg, size,
			       init_cfg_ext->base_cfg_ext.pin_formats, size);
	} else {
		ret = memcpy_s(&cd->sel_ipc4_cfg.output_format, bs[1],
			       &init_cfg_out_fmt->output_format, bs[1]);
	}
	__ASSERT_NO_MSG(!ret);

	build_config(cd, cfg);

	return 0;
}

static void set_selector_params(struct processing_module *mod,
				struct sof_ipc_stream_params *params,
				struct sof_source **sources, int num_of_sources,
				struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_dev *dev = mod->dev;
	struct comp_data *cd = module_get_private_data(mod);
	const struct sof_selector_ipc4_config *sel_cfg = &cd->sel_ipc4_cfg;
	const struct ipc4_audio_format *out_fmt = NULL;
	int i;

	if (cd->sel_ipc4_cfg.init_payload_fmt == IPC4_SEL_INIT_PAYLOAD_BASE_WITH_EXT)
		out_fmt = &sel_cfg->pin_cfg.out_pin.audio_fmt;
	else
		out_fmt = &sel_cfg->output_format;

	if (dev->direction == SOF_IPC_STREAM_PLAYBACK)
		params->channels = cd->config.in_channels_count;
	else
		params->channels = cd->config.out_channels_count;

	params->rate = mod->priv.cfg.base_cfg.audio_fmt.sampling_frequency;
	params->frame_fmt = cd->source_format;

	for (i = 0; i < SOF_IPC_MAX_CHANNELS; i++)
		params->chmap[i] = (out_fmt->ch_map >> i * 4) & 0xf;

	/* update each sink format */
	for (i = 0; i < num_of_sinks; i++) {
		struct sof_sink *sink = sinks[i];

		ipc4_update_sink_format(sink, out_fmt);
		sink_set_channels(sink, cd->config.out_channels_count);
		sink_set_rate(sink, params->rate);
	}

	/* update the source format
	 * used only for rare cases where two pipelines are connected by a shared
	 * buffer and 2 copiers, this will set source format only for shared buffers
	 * for a short time when the second pipeline already started
	 * and the first one is not ready yet along with sink buffers params
	 */
	if (num_of_sources > 0 &&
	    source_get_state(sources[0]) == AUDIOBUF_STATE_INITIAL)
		ipc4_update_source_format(sources[0], &mod->priv.cfg.base_cfg.audio_fmt);
}

static int selector_verify_params(struct processing_module *mod,
				  struct sof_ipc_stream_params *params)
{
	struct comp_dev *dev = mod->dev;
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_buffer *buffer;
	uint32_t in_channels = cd->config.in_channels_count;
	uint32_t out_channels = cd->config.out_channels_count;

	LOG_DBG_COMP(dev, "entry");

	/* verify input channels */
	if (in_channels == 0 || in_channels > SEL_SOURCE_CHANNELS_MAX) {
		LOG_ERR_COMP(dev, "in_channels = %u", in_channels);
		return -EINVAL;
	}

	/* verify output channels */
	if (out_channels == 0 || out_channels > SEL_SINK_CHANNELS_MAX) {
		LOG_ERR_COMP(dev, "out_channels = %u", out_channels);
		return -EINVAL;
	}

	/* apply input/output channels count according to stream direction */
	if (dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		params->channels = out_channels;
		params->frame_fmt = cd->sink_format;
		buffer = comp_dev_get_first_data_consumer(dev);
	} else {
		params->channels = in_channels;
		params->frame_fmt = cd->source_format;
		buffer = comp_dev_get_first_data_producer(dev);
	}
	buffer_set_params(buffer, params, BUFFER_UPDATE_FORCE);

	/* set component period frames */
	buffer = comp_dev_get_first_data_consumer(dev);
	module_set_period_frames(mod, audio_stream_get_rate(&buffer->stream));

	return 0;
}

/**
 * \brief Frees selector component.
 * \param[in,out] mod Selector base module device.
 */
static int selector_free(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_DBG_COMP(mod->dev, "entry");

	mod_free(mod, cd->multi_coeffs_config);
	mod_free(mod, cd);

	return 0;
}

/**
 * \brief Sets selector component audio stream parameters.
 * \param[in,out] mod Selector base module device.
 * \return Error code.
 *
 * All done in prepare since we need to know source and sink component params.
 */
static int selector_params(struct processing_module *mod,
			   struct sof_source **sources, int num_of_sources,
			   struct sof_sink **sinks, int num_of_sinks)
{
	struct sof_ipc_stream_params *params = mod->stream_params;
	int err;

	LOG_DBG_COMP(mod->dev, "entry");

	set_selector_params(mod, params, sources, num_of_sources, sinks, num_of_sinks);

	err = selector_verify_params(mod, params);
	if (err < 0) {
		LOG_ERR_COMP(mod->dev, "pcm params verification failed.");
		return -EINVAL;
	}

	return 0;
}

static int selector_set_config(struct processing_module *mod, uint32_t config_id,
			       enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			       const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			       size_t response_size)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int n;

	if (config_id == IPC4_SELECTOR_COEFFS_CONFIG_ID) {
		if (data_offset_size > SEL_MAX_CONFIG_BLOB_SIZE ||
		    fragment_size < data_offset_size ||
		    pos != MODULE_CFG_FRAGMENT_SINGLE) {
			LOG_ERR_COMP(dev, "Failure with data_offset_size %u fragment_size %u pos %u",
				 data_offset_size, (uint32_t)fragment_size, (uint32_t)pos);
			return -EINVAL;
		}

		/* The size must be N times the coefficient vectors size of one channels
		 * up/down mix profile.
		 */
		n = data_offset_size / sizeof(struct ipc4_selector_coeffs_config);
		if (n < 1 || data_offset_size != n * sizeof(struct ipc4_selector_coeffs_config)) {
			LOG_ERR_COMP(dev, "Invalid configuration size.");
			return -EINVAL;
		}

		cd->num_configs = n;
		if (cd->multi_coeffs_config && cd->multi_coeffs_config_size < data_offset_size) {
			/* Configuration exist but the allocation is too small to write over. */
			mod_free(mod, cd->multi_coeffs_config);
			cd->multi_coeffs_config = NULL;
		}

		if (!cd->multi_coeffs_config) {
			cd->multi_coeffs_config_size = data_offset_size;
			cd->multi_coeffs_config = mod_alloc(mod, cd->multi_coeffs_config_size);
			if (!cd->multi_coeffs_config) {
				LOG_ERR_COMP(dev, "Failed to allocate configuration blob.");
				return -ENOMEM;
			}
		}

		/* Copy the configuration and notify for need to re-configure. If for
		 * some reason the memcpy_s() would return an error (it can't because
		 * of the previous checks), the partial or incorrect blob would remain
		 * allocated but be freed later in module error handling and ending.
		 */
		cd->new_config = true;
		return memcpy_s(cd->multi_coeffs_config, cd->multi_coeffs_config_size,
				fragment, data_offset_size);
	}

	return -EINVAL;
}

static int selector_get_config(struct processing_module *mod, uint32_t config_id,
			       uint32_t *data_offset_size, uint8_t *fragment, size_t fragment_size)
{
	/* ToDo: add support */
	return 0;
}

/**
 * \brief Loop the array of mix coefficients sets and find a set with matching channels
 * in and out count.
 * \param[in] cd Selector component data.
 * \param[in] source_channels Number of channels in source.
 * \param[in] sink_channels Number of channels in sink.
 *
 * \return Pointer to the matching ipc4_selector_coeffs_config if found, or NULL if
 * no matching configuration exists.
 */
static struct ipc4_selector_coeffs_config *selector_config_array_search(struct comp_data *cd,
									int source_channels,
									int sink_channels)
{
	struct ipc4_selector_coeffs_config *found = NULL;
	int i;

	for (i = 0; i < cd->num_configs; i++) {
		if (cd->multi_coeffs_config[i].source_channels_count == source_channels &&
		    cd->multi_coeffs_config[i].sink_channels_count == sink_channels) {
			found = &cd->multi_coeffs_config[i];
			break;
		}
	}

	return found;
}

/**
 * \brief Get mix coefficients set from configuration blob with multiple coefficients sets.
 *  Also activate more efficient pass-through copy mode if the coefficients indicate 1:1
 *  copy from source to sink.
 * \param[in,out] mod Selector base module device.
 * \param[in] source_channels Number of channels in source.
 * \param[in] sink_channels Number of channels in sink.
 *
 * \return Error code.
 */
static int selector_find_coefficients(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct ipc4_selector_coeffs_config *config;
	uint32_t source_channels = cd->config.in_channels_count;
	uint32_t sink_channels = cd->config.out_channels_count;
	int16_t coef;
	int ret, i, j;

	/* In set_config() the blob is copied to cd->multi_coeffs_config. A legacy blob contains a
	 * single set of mix coefficients without channels information. A new blob with multiple
	 * configurations has the source and sink channels count information. If there has been no
	 * set_config(), then the cd->coeffs_config has been initialized in set_selector_params()
	 * to mix with coefficients SEL_COEF_ONE_Q10 for matching input and output channels.
	 */
	if (cd->multi_coeffs_config) {
		if (cd->num_configs > 1) {
			config = selector_config_array_search(cd, source_channels, sink_channels);
			/* If not found, check if pass-through mix is defined for the max
			 * channels count (8).
			 */
			if (!config && source_channels == sink_channels)
				config = selector_config_array_search(cd, SEL_SOURCE_CHANNELS_MAX,
								      SEL_SINK_CHANNELS_MAX);

			if (!config) {
				LOG_ERR_COMP(dev, "No mix coefficients found for %u to %u channels.",
					 source_channels, sink_channels);
				return -EINVAL;
			}
		} else {
			config = cd->multi_coeffs_config;
		}

		ret = memcpy_s(&cd->coeffs_config, sizeof(struct ipc4_selector_coeffs_config),
			       config, sizeof(*config));
		if (ret)
			return ret;
	}

	/* The pass-through copy function can be used if coefficients are a unit matrix for
	 * 1:1 stream copy.
	 */
	if (source_channels == sink_channels &&
	    cd->source_format == cd->sink_format &&
	    cd->source_valid_format == cd->sink_valid_format) {
		cd->passthrough = true;
		for (i = 0; i < sink_channels; i++) {
			for (j = 0; j < source_channels; j++) {
				coef = cd->coeffs_config.coeffs[i][j];
				if ((i == j && coef != SEL_COEF_ONE_Q10) || (i != j && coef != 0)) {
					cd->passthrough = false;
					break;
				}
			}
		}
	} else {
		cd->passthrough = false;
	}

	if (cd->passthrough)
		LOG_INF_COMP(dev, "Passthrough mode.");
	else
		LOG_INF_COMP(dev, "Using coefficients for %u to %u channels.",
			  source_channels, sink_channels);

	return 0;
}

/**
 * \brief Copies and processes stream data.
 * \param[in,out] mod Selector base module device.
 * \return Error code.
 */
static int selector_process(struct processing_module *mod,
			    struct sof_source **sources, int num_of_sources,
			    struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct sof_source *source = sources[0];
	struct sof_sink *sink = sinks[0];
	struct cir_buf_source source_buf;
	struct cir_buf_sink sink_buf;
	size_t source_bytes, sink_bytes, buffer_size;
	size_t frames;
	int ret;

	LOG_DBG_COMP(mod->dev, "entry");

	if (cd->new_config) {
		cd->new_config = false;
		ret = selector_find_coefficients(mod);
		if (ret)
			return ret;
	}

	frames = MIN(source_get_data_frames_available(source),
		     sink_get_free_frames(sink));
	if (!frames)
		return 0;

	if (cd->passthrough)
		return source_to_sink_copy(source, sink, true,
					   frames * source_get_frame_bytes(source));

	source_bytes = frames * source_get_frame_bytes(source);
	sink_bytes = frames * sink_get_frame_bytes(sink);

	ret = source_get_data(source, source_bytes, &source_buf.ptr,
			      &source_buf.buf_start, &buffer_size);
	if (ret)
		return ret;
	source_buf.buf_end = (const char *)source_buf.buf_start + buffer_size;

	ret = sink_get_buffer(sink, sink_bytes, &sink_buf.ptr,
			      &sink_buf.buf_start, &buffer_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + buffer_size;

	/* copy selected channels from in to out */
	cd->sel_func(mod, &source_buf, &sink_buf, frames);

	return release_source_and_commit_sink(source, source_bytes, sink, sink_bytes);
}

/**
 * \brief Prepares selector component for processing.
 * \param[in,out] mod Selector base module device.
 * \return Error code.
 */
static int selector_prepare(struct processing_module *mod,
			    struct sof_source **sources, int num_of_sources,
			    struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct comp_buffer *sinkb, *sourceb;
	size_t sink_size;
	uint32_t frames;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	if (!num_of_sources || !num_of_sinks) {
		LOG_ERR_COMP(dev, "no source or sink buffer");
		return -ENOTCONN;
	}

	ret = selector_params(mod, sources, num_of_sources, sinks, num_of_sinks);
	if (ret < 0)
		return ret;

	if (ret == COMP_STATUS_STATE_ALREADY_SET)
		return PPL_STATUS_PATH_STOP;

	frames = module_get_period_frames(mod);

	/* selector component will have 1 source and 1 sink buffer */
	sourceb = comp_dev_get_first_data_producer(dev);
	sinkb = comp_dev_get_first_data_consumer(dev);

	audio_stream_set_align(SOF_FRAME_BYTE_ALIGN, SOF_FRAME_COUNT_ALIGN, &sourceb->stream);

	/* get source data format and period bytes */
	cd->source_format = audio_stream_get_frm_fmt(&sourceb->stream);
	cd->source_period_bytes = audio_stream_period_bytes(&sourceb->stream, frames);

	/* get sink data format and period bytes */
	cd->sink_format = audio_stream_get_frm_fmt(&sinkb->stream);
	cd->sink_valid_format = audio_stream_get_valid_fmt(&sinkb->stream);
	cd->sink_period_bytes = audio_stream_period_bytes(&sinkb->stream, frames);
	sink_size = audio_stream_get_size(&sinkb->stream);
	if (!sink_size && num_of_sinks && sinks && sinks[0])
		sink_size = MAX(sink_get_free_size(sinks[0]),
				sink_get_min_free_space(sinks[0]));
	md->mpd.in_buff_size = cd->source_period_bytes;
	md->mpd.out_buff_size = cd->sink_period_bytes;

	if (sink_size < cd->sink_period_bytes) {
		LOG_ERR_COMP(dev, "sink buffer size %d is insufficient < %d",
			 sink_size, cd->sink_period_bytes);
		return -ENOMEM;
	}

	/* validate */
	if (cd->sink_period_bytes == 0) {
		LOG_ERR_COMP(dev, "cd->sink_period_bytes = 0, frames = %u", frames);
		return -EINVAL;
	}

	if (cd->source_period_bytes == 0) {
		LOG_ERR_COMP(dev, "cd->source_period_bytes = 0, frames = %u", frames);
		return -EINVAL;
	}

	cd->sel_func = sel_get_processing_function(mod);
	if (!cd->sel_func) {
		LOG_ERR_COMP(dev, "invalid cd->sel_func, cd->source_format = %u, cd->sink_format = %u, cd->out_channels_count = %u",
			 cd->source_format, cd->sink_format,
			 cd->config.out_channels_count);
		return -EINVAL;
	}

	if (cd->new_config) {
		cd->new_config = false;
		return selector_find_coefficients(mod);
	}

	return 0;
}

/**
 * \brief Resets selector component.
 * \param[in,out] dev Selector base component device.
 * \return Error code.
 */
static int selector_reset(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	LOG_DBG_COMP(mod->dev, "entry");

	cd->source_period_bytes = 0;
	cd->sink_period_bytes = 0;
	cd->sel_func = NULL;
	cd->num_configs = 0;
	cd->passthrough = false;
	cd->new_config = false;
	return 0;
}

/** \brief Selector component definition. */
static const struct module_interface selector_interface = {
	.init			= selector_init,
	.prepare		= selector_prepare,
	.process		= selector_process,
	.set_configuration	= selector_set_config,
	.get_configuration	= selector_get_config,
	.reset			= selector_reset,
	.free			= selector_free
};

#if CONFIG_COMP_SEL_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("MICSEL", &selector_interface, 1, SOF_REG_UUID(selector4), 8);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(selector_interface, selector4_uuid, selector_tr);
SOF_MODULE_INIT(selector, sys_comp_module_selector_interface_init);

#endif

#endif

#if CONFIG_STATIC_PIPELINE
#include <sof/audio/pipeline/static_pipeline.h>
#include <user/selector.h>

static struct comp_dev *sel_static_create(const struct comp_driver *drv,
					  struct comp_ipc_config *cfg,
					  const struct sof_static_comp *cdesc,
					  uint32_t period_us)
{
#if CONFIG_IPC_MAJOR_4
	/*
	 * In IPC4 mode, selector module_adapter init expects
	 * struct sof_selector_avs_ipc4_config containing base_cfg and output_format.
	 * Synthesizing this structure satisfies selector_init size validation.
	 */
	struct sof_selector_avs_ipc4_config sel_cfg;

	memset(&sel_cfg, 0, sizeof(sel_cfg));
	sof_static_init_base_cfg(&sel_cfg.base_cfg, cdesc, period_us);
	sel_cfg.output_format = sel_cfg.base_cfg.audio_fmt;

	if (cdesc->caps.sink_rate)
		sel_cfg.output_format.sampling_frequency = cdesc->caps.sink_rate;

	struct ipc_config_process sel_spec = {
		.size = sizeof(sel_cfg),
		.data = (const uint8_t *)&sel_cfg,
	};
	return drv->ops.create(drv, cfg, &sel_spec);
#else
	uint16_t ch = cdesc->caps.max_channels ? cdesc->caps.max_channels : 2;
	struct sof_sel_config sel_cfg = {
		.in_channels_count = ch,
		.out_channels_count = ch,
		.sel_channel = 0,
	};
	struct ipc_config_process sel_spec = {
		.size = sizeof(sel_cfg),
		.data = (const uint8_t *)&sel_cfg,
	};
	return drv->ops.create(drv, cfg, &sel_spec);
#endif
}

static int sel_static_apply_enum(struct comp_dev *dev, uint32_t channel, int32_t val)
{
	/* Validate component pointer */
	if (!dev)
		return -EINVAL;

	struct processing_module *mod = comp_mod(dev);

	if (!mod) {
		LOG_ERR_COMP(dev, "sel_static_apply_enum: NULL processing module");
		return -EINVAL;
	}

	struct comp_data *cd = module_get_private_data(mod);

	if (!cd) {
		LOG_ERR_COMP(dev, "sel_static_apply_enum: NULL private data");
		return -EINVAL;
	}

	/* Validate selection value: must be non-negative */
	if (val < 0) {
		LOG_ERR_COMP(dev, "sel_static_apply_enum: negative sel_channel %d", val);
		return -EINVAL;
	}

	/* Query source producer channel count or fallback to configured input width */
	uint32_t src_channels = 0;
	struct comp_buffer *src = comp_dev_get_first_data_producer(dev);
	if (src)
		src_channels = audio_stream_get_channels(&src->stream);
	else
		src_channels = cd->config.in_channels_count;

	/* Validate selection against hardware ceiling and input stream channel width */
	if ((uint32_t)val >= SEL_SOURCE_CHANNELS_MAX || (src_channels && (uint32_t)val >= src_channels)) {
		LOG_ERR_COMP(dev, "sel_static_apply_enum: invalid sel_channel %d (source channels %u)",
			 val, src_channels);
		return -EINVAL;
	}

	/* Apply validated channel selection to runtime configuration */
	cd->config.sel_channel = (uint32_t)val;

#if CONFIG_IPC_MAJOR_4
	/*
	 * In IPC4 mode, routing is controlled by the Q10 coefficient matrix cd->coeffs_config.
	 * If channel indicates a single output channel (channel < out_channels_count), route
	 * input channel 'val' to that specific output channel. If channel indicates all
	 * channels (channel >= out_channels_count), route input channel 'val' to all output
	 * channels.
	 */
	uint32_t out_channels = cd->config.out_channels_count ?
		cd->config.out_channels_count : SEL_SINK_CHANNELS_MAX;

	if (channel < out_channels) {
		/* Route selected input channel to the specified output channel */
		for (uint32_t in_ch = 0; in_ch < SEL_SOURCE_CHANNELS_MAX; in_ch++)
			cd->coeffs_config.coeffs[channel][in_ch] = (in_ch == (uint32_t)val) ?
				SEL_COEF_ONE_Q10 : 0;
	} else {
		/* Route selected input channel to all output channels */
		for (uint32_t out_ch = 0; out_ch < out_channels && out_ch < SEL_SINK_CHANNELS_MAX; out_ch++) {
			for (uint32_t in_ch = 0; in_ch < SEL_SOURCE_CHANNELS_MAX; in_ch++)
				cd->coeffs_config.coeffs[out_ch][in_ch] = (in_ch == (uint32_t)val) ?
					SEL_COEF_ONE_Q10 : 0;
		}
	}

	/*
	 * Re-evaluate passthrough flag: passthrough is true only when input and
	 * output channel counts match and coeffs form an identity matrix.
	 */
	if (cd->config.in_channels_count == cd->config.out_channels_count &&
	    cd->source_format == cd->sink_format &&
	    cd->source_valid_format == cd->sink_valid_format &&
	    cd->config.in_channels_count > 0) {
		cd->passthrough = true;
		for (uint32_t i = 0; i < cd->config.out_channels_count; i++) {
			for (uint32_t j = 0; j < cd->config.in_channels_count; j++) {
				int16_t c = cd->coeffs_config.coeffs[i][j];

				if ((i == j && c != SEL_COEF_ONE_Q10) || (i != j && c != 0)) {
					cd->passthrough = false;
					break;
				}
			}
			if (!cd->passthrough)
				break;
		}
	} else {
		cd->passthrough = false;
	}
#endif

	return 0;
}

#if CONFIG_IPC_MAJOR_4
static struct sof_static_module_ops sel4_static_ops = {
	.uuid = &selector4_uuid,
	.create = sel_static_create,
	.apply_enum = sel_static_apply_enum,
};
DECLARE_STATIC_MODULE_OPS(selector4, &sel4_static_ops);
#else
static struct sof_static_module_ops sel_static_ops = {
	.uuid = &selector_uuid,
	.create = sel_static_create,
	.apply_enum = sel_static_apply_enum,
};
DECLARE_STATIC_MODULE_OPS(selector, &sel_static_ops);
#endif
#endif /* CONFIG_STATIC_PIPELINE */
