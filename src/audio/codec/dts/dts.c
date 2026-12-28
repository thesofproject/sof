// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Xperi. All rights reserved.
//
// Author: Mark Barton <mark.barton@xperi.com>

#include <module/module/init.h>
#include <sof/audio/module_adapter/module/generic.h>
#include "DtsSofInterface.h"

LOG_MODULE_REGISTER(dts, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(dts);

#define MAX_EXPECTED_DTS_CONFIG_DATA_SIZE 8192

static void *dts_effect_allocate_codec_memory(void *mod_void, unsigned int length,
					      unsigned int alignment)
{
	struct processing_module *mod = mod_void;
	struct comp_dev *dev = mod->dev;
	void *pMem;

	LOG_DBG_COMP(dev, "start");

	pMem = mod_alloc_align(mod, (uint32_t)length, (uint32_t)alignment);

	if (pMem == NULL)
		LOG_ERR_COMP(dev, "failed to allocate %d bytes", length);

	LOG_DBG_COMP(dev, "done");
	return pMem;
}

static void dts_effect_free_codec_memory(void *mod_void, void *pMem)
{
	struct processing_module *mod = mod_void;
	struct comp_dev *dev = mod->dev;

	LOG_DBG_COMP(dev, "start");

	int ret = mod_free(mod, pMem);

	if (ret)
		LOG_ERR_COMP(dev, "mod_free failed %d", ret);

	LOG_DBG_COMP(dev, "done");
}

static int dts_effect_convert_sof_interface_result(struct comp_dev *dev,
	DtsSofInterfaceResult dts_result)
{
	int ret;

	switch (dts_result) {
	case DTS_SOF_INTERFACE_RESULT_SUCCESS:
		ret = 0;
		break;
	case DTS_SOF_INTERFACE_RESULT_ERROR_NO_MEMORY:
		ret = -ENOMEM;
		break;
	case DTS_SOF_INTERFACE_RESULT_ERROR_DTS_INTERNAL_MODULE_ERROR:
		ret = -EIO;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int dts_effect_populate_buffer_configuration(struct comp_dev *dev, struct sof_source *source,
	DtsSofInterfaceBufferConfiguration *buffer_config)
{
	DtsSofInterfaceBufferLayout buffer_layout;
	DtsSofInterfaceBufferFormat buffer_format;
	unsigned int buffer_fmt, frame_fmt, rate, channels;

	LOG_DBG_COMP(dev, "start");

	buffer_fmt = source_get_buffer_fmt(source);
	frame_fmt = source_get_frm_fmt(source);
	rate = source_get_rate(source);
	channels = source_get_channels(source);

	switch (buffer_fmt) {
	case SOF_IPC_BUFFER_INTERLEAVED:
		buffer_layout = DTS_SOF_INTERFACE_BUFFER_LAYOUT_INTERLEAVED;
		break;
	case SOF_IPC_BUFFER_NONINTERLEAVED:
		buffer_layout = DTS_SOF_INTERFACE_BUFFER_LAYOUT_NONINTERLEAVED;
		break;
	default:
		return -EINVAL;
	}

	switch (frame_fmt) {
	case SOF_IPC_FRAME_S16_LE:
		buffer_format = DTS_SOF_INTERFACE_BUFFER_FORMAT_SINT16LE;
		break;
	case SOF_IPC_FRAME_S24_4LE:
		buffer_format = DTS_SOF_INTERFACE_BUFFER_FORMAT_SINT24LE;
		break;
	case SOF_IPC_FRAME_S32_LE:
		buffer_format = DTS_SOF_INTERFACE_BUFFER_FORMAT_SINT32LE;
		break;
	case SOF_IPC_FRAME_FLOAT:
		buffer_format = DTS_SOF_INTERFACE_BUFFER_FORMAT_FLOAT32;
		break;
	default:
		return -EINVAL;
	}

	buffer_config->bufferLayout = buffer_layout;
	buffer_config->bufferFormat = buffer_format;
	buffer_config->sampleRate = rate;
	buffer_config->numChannels = channels;
	buffer_config->periodInFrames = dev->frames;

	LOG_DBG_COMP(dev, "done");

	return 0;
}

static int dts_codec_init(struct processing_module *mod)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceResult dts_result;
	DtsSofInterfaceVersionInfo interface_version;
	DtsSofInterfaceVersionInfo sdk_version;

	LOG_DBG_COMP(dev, "start");

	dts_result = dtsSofInterfaceInit((DtsSofInterfaceInst **)&(codec->private),
		dts_effect_allocate_codec_memory, dts_effect_free_codec_memory, mod);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	if (ret)
		LOG_ERR_COMP(dev, "dtsSofInterfaceInit failed %d %d", ret, dts_result);

	/* Obtain the current versions of DTS interface and SDK */
	dts_result = dtsSofInterfaceGetVersion(&interface_version, &sdk_version);

	/* Not necessary to fail initialisation if only get version failed */
	if (dts_result == DTS_SOF_INTERFACE_RESULT_SUCCESS) {
		LOG_INF_COMP(dev,
			"DTS SOF Interface version %d.%d.%d.%d",
			interface_version.major,
			interface_version.minor,
			interface_version.patch,
			interface_version.build);
		LOG_INF_COMP(dev,
			"DTS SDK version %d.%d.%d.%d",
			sdk_version.major,
			sdk_version.minor,
			sdk_version.patch,
			sdk_version.build);
	}

	if (ret)
		LOG_ERR_COMP(dev, "failed %d %d", ret, dts_result);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_prepare(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceBufferConfiguration buffer_configuration;
	DtsSofInterfaceResult dts_result;

	LOG_DBG_COMP(dev, "start");

	if (num_of_sources < 1) {
		LOG_ERR_COMP(dev, "invalid number of sources %d", num_of_sources);
		return -EINVAL;
	}

	ret = dts_effect_populate_buffer_configuration(dev, sources[0], &buffer_configuration);
	if (ret) {
		LOG_ERR_COMP(dev, "dts_effect_populate_buffer_configuration failed %d", ret);
		return ret;
	}

	dts_result = dtsSofInterfacePrepare(
		(DtsSofInterfaceInst *)codec->private,
		&buffer_configuration,
		&codec->mpd.in_buff,
		&codec->mpd.in_buff_size,
		&codec->mpd.out_buff,
		&codec->mpd.out_buff_size);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	if (ret)
		LOG_ERR_COMP(dev, "failed %d", ret);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_init_process(struct processing_module *mod)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceResult dts_result;

	LOG_DBG_COMP(dev, "start");

	dts_result = dtsSofInterfaceInitProcess(codec->private);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	codec->mpd.produced = 0;
	codec->mpd.consumed = 0;
	codec->mpd.init_done = 1;

	if (ret)
		LOG_ERR_COMP(dev, "failed %d %d", ret, dts_result);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_process(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceResult dts_result;
	unsigned int bytes_processed = 0;
	const void *src_ptr, *src_buf_start;
	void *snk_ptr, *snk_buf_start;
	size_t buf_size, size_to_wrap;

	LOG_DBG_COMP(dev, "start");

	/* Proceed only if we have enough data to fill the module buffer completely */
	if (source_get_data_available(sources[0]) < codec->mpd.in_buff_size) {
		LOG_DBG_COMP(dev, "not enough data to process");
		return -ENODATA;
	}

	if (!codec->mpd.init_done) {
		ret = dts_codec_init_process(mod);
		if (ret < 0)
			return ret;
	}

	ret = source_get_data(sources[0], codec->mpd.in_buff_size,
			      &src_ptr, &src_buf_start, &buf_size);
	if (ret)
		return ret;

	size_to_wrap = cir_buf_bytes_without_wrap(src_ptr,
						  (const uint8_t *)src_buf_start + buf_size);
	if (codec->mpd.in_buff_size <= size_to_wrap) {
		memcpy_s(codec->mpd.in_buff, codec->mpd.in_buff_size,
			 src_ptr, codec->mpd.in_buff_size);
	} else {
		memcpy_s(codec->mpd.in_buff, codec->mpd.in_buff_size,
			 src_ptr, size_to_wrap);
		memcpy_s((uint8_t *)codec->mpd.in_buff + size_to_wrap,
			 codec->mpd.in_buff_size - size_to_wrap,
			 src_buf_start, codec->mpd.in_buff_size - size_to_wrap);
	}

	dts_result = dtsSofInterfaceProcess(codec->private, &bytes_processed);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	if (ret) {
		source_release_data(sources[0], 0);
		LOG_ERR_COMP(dev, "failed %d %d", ret, dts_result);
		return ret;
	}
	source_release_data(sources[0], bytes_processed);

	/* copy the produced samples into the output buffer */
	ret = sink_get_buffer(sinks[0], bytes_processed, &snk_ptr, &snk_buf_start, &buf_size);
	if (ret)
		return ret;

	size_to_wrap = cir_buf_bytes_without_wrap(snk_ptr,
						  (uint8_t *)snk_buf_start + buf_size);
	if (bytes_processed <= size_to_wrap) {
		memcpy_s(snk_ptr, bytes_processed, codec->mpd.out_buff, bytes_processed);
	} else {
		memcpy_s(snk_ptr, size_to_wrap, codec->mpd.out_buff, size_to_wrap);
		memcpy_s(snk_buf_start, bytes_processed - size_to_wrap,
			 (const uint8_t *)codec->mpd.out_buff + size_to_wrap,
			 bytes_processed - size_to_wrap);
	}
	sink_commit_buffer(sinks[0], bytes_processed);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_apply_config(struct processing_module *mod)
{
	int ret = 0;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	struct module_config *config;
	struct module_param *param;
	uint32_t config_header_size;
	uint32_t config_data_size;
	uint32_t param_header_size;
	uint32_t param_data_size;
	uint32_t i;
	uint32_t param_number = 0;
	DtsSofInterfaceResult dts_result;

	LOG_DBG_COMP(dev, "start");

	config = &codec->cfg;

	/* Check that config->data isn't invalid and has size greater than 0 */
	config_header_size = sizeof(config->size) + sizeof(config->avail);
	if (config->size < config_header_size) {
		LOG_WRN_COMP(dev, "config->data is invalid");
		return 0;
	} else if (config->size == config_header_size) {
		LOG_WRN_COMP(dev, "size of config->data is 0");
		return 0;
	}

	/* Calculate size of config->data */
	config_data_size = config->size - config_header_size;

	/* Check that config->data is not greater than the max expected for DTS data */
	if (config_data_size > MAX_EXPECTED_DTS_CONFIG_DATA_SIZE) {
		LOG_ERR_COMP(dev,
			"size of config->data is larger than max for DTS data");
		return -EINVAL;
	}

	/* Allow for multiple module_params to be packed into the data pointed to by config
	 */
	param_header_size = sizeof(param->id) + sizeof(param->size);
	for (i = 0; i < config_data_size; param_number++) {
		/* Need at least a param header in the remaining bytes to read id/size */
		if (config_data_size - i < param_header_size) {
			LOG_ERR_COMP(dev, "param header truncated");
			return -EINVAL;
		}

		param = (struct module_param *)((char *)config->data + i);

		/* If param->size is less than param_header_size, then this param is not valid */
		if (param->size < param_header_size) {
			LOG_ERR_COMP(dev, "param is invalid");
			return -EINVAL;
		}

		/* The whole param (header + data) must fit in the remaining config data */
		if (param->size > config_data_size - i) {
			LOG_ERR_COMP(dev, "param size %u exceeds remaining %u",
				 param->size, config_data_size - i);
			return -EINVAL;
		}

		/* Only process param->data if it has size greater than 0 */
		if (param->size > param_header_size) {
			/* Calculate size of param->data */
			param_data_size = param->size - param_header_size;

			LOG_DBG_COMP(dev, "id %d size %d",
					param->id, param_data_size);

			if (param_data_size) {
				dts_result = dtsSofInterfaceApplyConfig(codec->private, param->id,
					param->data, param_data_size);
				ret = dts_effect_convert_sof_interface_result(dev, dts_result);
				if (ret) {
					LOG_ERR_COMP(dev,
						"dtsSofInterfaceApplyConfig failed %d",
						dts_result);
					return ret;
				}
			}
		}

		/* Advance to the next module_param */
		i += param->size;
	}

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_reset(struct processing_module *mod)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceResult dts_result;

	LOG_DBG_COMP(dev, "start");

	dts_result = dtsSofInterfaceReset(codec->private);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	if (ret)
		LOG_ERR_COMP(dev, "failed %d %d", ret, dts_result);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int dts_codec_free(struct processing_module *mod)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	DtsSofInterfaceResult dts_result;

	LOG_DBG_COMP(dev, "start");

	dts_result = dtsSofInterfaceFree(codec->private);
	ret = dts_effect_convert_sof_interface_result(dev, dts_result);

	if (ret)
		LOG_ERR_COMP(dev, "failed %d %d", ret, dts_result);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

static int
dts_codec_set_configuration(struct processing_module *mod, uint32_t config_id,
			    enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			    const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			    size_t response_size)
{
#if CONFIG_IPC_MAJOR_3
	struct module_data *md = &mod->priv;
#endif
	struct comp_dev *dev = mod->dev;
	int ret;

	ret = module_set_configuration(mod, config_id, pos, data_offset_size, fragment,
				       fragment_size, response, response_size);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "error %x from module_set_configuration()",
			 ret);
		return ret;
	}

	/* return if more fragments are expected */
	if (pos != MODULE_CFG_FRAGMENT_LAST && pos != MODULE_CFG_FRAGMENT_SINGLE) {
		LOG_ERR_COMP(dev, "pos %d error", pos);
		return 0;
	}

#if CONFIG_IPC_MAJOR_3
	// return if the module is not prepared
	if (md->state < MODULE_INITIALIZED) {
		LOG_ERR_COMP(dev, "state %d error", md->state);
		return 0;
	}
#endif

	/* whole configuration received, apply it now */
	ret = dts_codec_apply_config(mod);
	if (ret) {
		LOG_ERR_COMP(dev, "error %x: runtime config apply failed",
			 ret);
		return ret;
	}

	LOG_DBG_COMP(dev, "config applied");

	return 0;
}

static const struct module_interface dts_interface = {
	.init = dts_codec_init,
	.prepare = dts_codec_prepare,
	.process = dts_codec_process,
	.set_configuration = dts_codec_set_configuration,
	.reset = dts_codec_reset,
	.free = dts_codec_free
};

#if CONFIG_DTS_CODEC_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("DTS", &dts_interface, 1, SOF_REG_UUID(dts), 40);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(dts_interface, dts_uuid, dts_tr);
SOF_MODULE_INIT(dts, sys_comp_module_dts_interface_init);

#endif
