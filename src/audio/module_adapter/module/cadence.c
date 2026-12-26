// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 - 2026 Intel Corporation. All rights reserved.
//

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/module_adapter/module/cadence.h>
#include <sof/audio/cadence/flac_dec/xa_flac_dec_api.h>
#include <ipc/compress_params.h>
#include <rtos/init.h>

LOG_MODULE_REGISTER(cadence_codec, CONFIG_SOF_LOG_LEVEL);

/*****************************************************************************/
/* Cadence API functions array						     */
/*****************************************************************************/
const struct cadence_api cadence_api_table[] = {
#ifdef CONFIG_CADENCE_CODEC_WRAPPER
	{
		.id = CADENCE_CODEC_WRAPPER_ID,
		.api = cadence_api_function
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_AAC_DEC
	{
		.id = CADENCE_CODEC_AAC_DEC_ID,
		.api = xa_aac_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_BSAC_DEC
	{
		.id = CADENCE_CODEC_BSAC_DEC_ID,
		.api = xa_bsac_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_DAB_DEC
	{
		.id = CADENCE_CODEC_DAB_DEC_ID,
		.api = xa_dabplus_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_DRM_DEC
	{
		.id = CADENCE_CODEC_DRM_DEC_ID,
		.api = xa_drm_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_MP3_DEC
	{
		.id = CADENCE_CODEC_MP3_DEC_ID,
		.api = xa_mp3_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_MP3_ENC
	{
		.id = CADENCE_CODEC_MP3_ENC_ID,
		.api = xa_mp3_enc,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_SBC_DEC
	{
		.id = CADENCE_CODEC_SBC_DEC_ID,
		.api = xa_sbc_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_VORBIS_DEC
	{
		.id = CADENCE_CODEC_VORBIS_DEC_ID,
		.api = xa_vorbis_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_FLAC_DEC
	{
		.id = CADENCE_CODEC_FLAC_DEC_ID,
		.api = xa_flac_dec,
	},
#endif
#ifdef CONFIG_CADENCE_CODEC_SRC_PP
	{
		.id = CADENCE_CODEC_SRC_PP_ID,
		.api = xa_src_pp,
	},
#endif
#ifdef CONFIG_SOF_COMPRESS_CODEC_PCM_DEC
	{
		.id = SOF_COMPRESS_CODEC_PCM_DEC_ID,
		.api = xa_pcm_dec,
	},
#endif
};

static int cadence_codec_get_api_id(uint32_t compress_id, uint32_t direction)
{
	/* convert compress id to SOF cadence SOF id */
	switch (compress_id) {
	case SND_AUDIOCODEC_MP3:
		if (direction == SOF_IPC_STREAM_PLAYBACK)
			return CADENCE_CODEC_MP3_DEC_ID;

		return CADENCE_CODEC_MP3_ENC_ID;
	case SND_AUDIOCODEC_AAC:
		return CADENCE_CODEC_AAC_DEC_ID;
	case SND_AUDIOCODEC_VORBIS:
		return CADENCE_CODEC_VORBIS_DEC_ID;
	case SND_AUDIOCODEC_PCM:
		return SOF_COMPRESS_CODEC_PCM_DEC_ID;
	case SND_AUDIOCODEC_FLAC:
		return CADENCE_CODEC_FLAC_DEC_ID;
	default:
		return -EINVAL;
	}
}

void cadence_codec_free_memory_tables(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	int i;

	if (cd->mem_to_be_freed)
		for (i = 0; i < cd->mem_to_be_freed_len; i++)
			mod_free(mod, cd->mem_to_be_freed[i]);

	mod_free(mod, cd->mem_to_be_freed);
	cd->mem_to_be_freed = NULL;
	cd->mem_to_be_freed_len = 0;
}

int cadence_codec_init_memory_tables(struct processing_module *mod)
{
	int ret, no_mem_tables, i, mem_type, mem_size, mem_alignment;
	void *ptr, *scratch, *persistent;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	struct cadence_codec_data *cd = codec->private;

	scratch = NULL;
	persistent = NULL;

	/* Calculate the size of all memory blocks required */
	API_CALL(cd, XA_API_CMD_INIT, XA_CMD_TYPE_INIT_API_POST_CONFIG_PARAMS,
		 NULL, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to calculate memory blocks size",
			 ret);
		return ret;
	}

	/* Get number of memory tables */
	API_CALL(cd, XA_API_CMD_GET_N_MEMTABS, 0, &no_mem_tables, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to get number of memory tables",
			 ret);
		return ret;
	}

	cd->mem_to_be_freed = mod_zalloc(mod, no_mem_tables * sizeof(*cd->mem_to_be_freed));
	if (!cd->mem_to_be_freed)
		return -ENOMEM;
	cd->mem_to_be_freed_len = no_mem_tables;

	/* Initialize each memory table */
	for (i = 0; i < no_mem_tables; i++) {
		/* Get type of memory - it specifies how the memory will be used */
		API_CALL(cd, XA_API_CMD_GET_MEM_INFO_TYPE, i, &mem_type, ret);
		if (ret != LIB_NO_ERROR) {
			LOG_ERR_COMP(dev, "error %x: failed to get mem. type info of id %d out of %d",
				 ret, i, no_mem_tables);
			goto err;
		}
		/* Get size of memory needed for memory allocation for this
		 * particular memory type.
		 */
		API_CALL(cd, XA_API_CMD_GET_MEM_INFO_SIZE, i, &mem_size, ret);
		if (ret != LIB_NO_ERROR) {
			LOG_ERR_COMP(dev, "error %x: failed to get mem. size for mem. type %d",
				 ret, mem_type);
			goto err;
		}
		/* Get alignment constrains */
		API_CALL(cd, XA_API_CMD_GET_MEM_INFO_ALIGNMENT, i, &mem_alignment, ret);
		if (ret != LIB_NO_ERROR) {
			LOG_ERR_COMP(dev, "error %x: failed to get mem. alignment of mem. type %d",
				 ret, mem_type);
			goto err;
		}
		/* Allocate memory for this type, taking alignment into account */
		ptr = mod_alloc_align(mod, mem_size, mem_alignment);
		if (!ptr) {
			LOG_ERR_COMP(dev, "error %x: failed to allocate memory for %d",
				 ret, mem_type);
			ret = -EINVAL;
			goto err;
		}
		cd->mem_to_be_freed[i] = ptr;
		/* Finally, provide this memory for codec */
		API_CALL(cd, XA_API_CMD_SET_MEM_PTR, i, ptr, ret);
		if (ret != LIB_NO_ERROR) {
			LOG_ERR_COMP(dev, "error %x: failed to set memory pointer for %d",
				 ret, mem_type);
			goto err;
		}

		switch ((unsigned int)mem_type) {
		case XA_MEMTYPE_SCRATCH:
			scratch = ptr;
			break;
		case XA_MEMTYPE_PERSIST:
			persistent = ptr;
			break;
		case XA_MEMTYPE_INPUT:
			codec->mpd.in_buff = ptr;
			codec->mpd.in_buff_size = mem_size;
			break;
		case XA_MEMTYPE_OUTPUT:
			codec->mpd.out_buff = ptr;
			codec->mpd.out_buff_size = mem_size;
			break;
		default:
			LOG_ERR_COMP(dev, "error %x: unrecognized memory type!",
				 mem_type);
			ret = -EINVAL;
			goto err;
		}

		LOG_DBG_COMP(dev, "allocated memory of %d bytes and alignment %d for mem. type %d",
			 mem_size, mem_alignment, mem_type);
	}

	return 0;
err:
	cadence_codec_free_memory_tables(mod);

	return ret;
}

size_t cadence_api_table_size(void)
{
	return ARRAY_SIZE(cadence_api_table);
}

unsigned int cadence_codec_get_samples(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	LOG_DBG_COMP(dev, "start");

	switch (cd->api_id) {
	case CADENCE_CODEC_WRAPPER_ID:
		return 0;
	case CADENCE_CODEC_MP3_DEC_ID:
		/* MPEG-1 Layer 3 */
		return 1152;
	case CADENCE_CODEC_AAC_DEC_ID:
		return 1024;
	case CADENCE_CODEC_FLAC_DEC_ID:
		/* FLAC blocksize is variable, use the configured maximum */
		return cd->flac_max_blocksize ? cd->flac_max_blocksize : 4608;
	case SOF_COMPRESS_CODEC_PCM_DEC_ID: {
		/*
		 * xa_pcm_dec has no fixed frame size: it can produce up to the
		 * full configured output buffer per call. Report the upper
		 * bound (ceiling division) so the IPC3 free-space gate covers
		 * what the codec may actually write even when out_buff_size is
		 * not an exact multiple of frame_bytes.
		 */
		struct module_data *codec = &mod->priv;
		uint32_t frame_bytes = mod->stream_params->sample_container_bytes *
				       mod->stream_params->channels;

		if (!frame_bytes)
			return 0;
		return (codec->mpd.out_buff_size + frame_bytes - 1) / frame_bytes;
	}
	default:
		break;
	}

	return 0;
}

int cadence_codec_init_process(struct processing_module *mod)
{
	int ret;
	struct module_data *codec = &mod->priv;
	struct cadence_codec_data *cd = codec->private;
	struct comp_dev *dev = mod->dev;

	codec->mpd.eos_reached = false;
	codec->mpd.eos_notification_sent = false;

	API_CALL(cd, XA_API_CMD_SET_INPUT_BYTES, 0, &codec->mpd.avail, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to set size of input data",
			 ret);
		return ret;
	}

	API_CALL(cd, XA_API_CMD_INIT, XA_CMD_TYPE_INIT_PROCESS, NULL, ret);
	if (LIB_IS_FATAL_ERROR(ret)) {
		LOG_ERR_COMP(dev, "error %x: failed to initialize codec",
			 ret);
		return ret;
	} else if (cd->api_id == CADENCE_CODEC_FLAC_DEC_ID &&
		   ret == XA_FLACDEC_EXECUTE_NONFATAL_INSUFFICIENT_INPUT) {
		/*
		 * Expected while the FLAC decoder walks through the metadata
		 * blocks (e.g. a large embedded PICTURE) before the first frame.
		 */
		LOG_DBG_COMP(dev, "FLAC init: more input needed");
	} else if (ret != LIB_NO_ERROR) {
		/* for SOF with native Zephyr, the first chunk of data will be
		 * 0s since data is first transferred from host to the next
		 * component and **then** from Linux to host. Because of this, the
		 * above API call will return `...NONFATAL_NEXT_SYNC_NOT_FOUND`
		 * since the API seems to expect useful data in the first chunk.
		 * To avoid this, print a warning if the above call returns
		 * a non-fatal error and let the init process continue. Next
		 * chunk will contain the useful data.
		 */
		LOG_WRN_COMP(dev, "returned non-fatal error: 0x%x",
			  ret);
	}

	API_CALL(cd, XA_API_CMD_INIT, XA_CMD_TYPE_INIT_DONE_QUERY,
		 &codec->mpd.init_done, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to get lib init status",
			 ret);
		return ret;
	}

	API_CALL(cd, XA_API_CMD_GET_CURIDX_INPUT_BUF, 0, &codec->mpd.consumed, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: could not get consumed bytes",
			 ret);
		return ret;
	}

	return 0;
}

int cadence_codec_free(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);

	mod_free(mod, cd->setup_cfg.data);

	cadence_codec_free_memory_tables(mod);
	mod_free(mod, cd->mem_tabs);

	mod_free(mod, cd->self);
	mod_free(mod, cd);
	return 0;
}

int cadence_codec_set_configuration(struct processing_module *mod, uint32_t config_id,
				    enum module_cfg_fragment_position pos,
				    uint32_t data_offset_size, const uint8_t *fragment,
				    size_t fragment_size, uint8_t *response, size_t response_size)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	int ret;

	ret = module_set_configuration(mod, config_id, pos, data_offset_size, fragment,
				       fragment_size, response, response_size);
	if (ret < 0)
		return ret;

	/* return if more fragments are expected or if the module is not prepared */
	if ((pos != MODULE_CFG_FRAGMENT_LAST && pos != MODULE_CFG_FRAGMENT_SINGLE) ||
	    md->state < MODULE_IDLE)
		return 0;

	/* whole configuration received, apply it now */
	ret = cadence_codec_apply_config(mod);
	if (ret) {
		LOG_ERR_COMP(dev, "runtime config apply failed with error %x: ", ret);
		return ret;
	}

	LOG_DBG_COMP(dev, "config applied");

	return 0;
}

int cadence_codec_apply_params(struct processing_module *mod, int size, void *data)
{
	struct module_data *codec = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct cadence_codec_data *cd = codec->private;
	struct module_param *param;
	uint16_t param_id;
	uint16_t codec_id;
	int ret;

	/* Read parameters stored in `data` - it may keep plenty of
	 * parameters. The `size` variable is equal to param->size * count,
	 * where count is number of parameters stored in `data`.
	 */
	while (size > 0) {
		param = data;

		if (size < (int)sizeof(*param)) {
			LOG_ERR_COMP(dev, "param header truncated, %d bytes left", size);
			return -EINVAL;
		}

		/* param->size covers the whole record and must fit */
		if (param->size <= sizeof(*param) || param->size > (uint32_t)size) {
			LOG_ERR_COMP(dev, "invalid param size %u, %d bytes left",
				 param->size, size);
			return -EINVAL;
		}

		LOG_DBG_COMP(dev, "cadence_codec_apply_config() applying param %d value %d",
			 param->id, param->data[0]);

		param_id = param->id & 0xFF;
		codec_id = param->id >> 16;

		/* if the parameter is not for current codec skip it! */
		if (codec_id && codec_id != cd->api_id) {
			/* Obtain next parameter */
			data = (char *)data + param->size;
			size -= param->size;
			continue;
		}

		/* Set read parameter */
		API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, param_id,
			 param->data, ret);
		if (ret != LIB_NO_ERROR) {
			if (LIB_IS_FATAL_ERROR(ret)) {
				LOG_ERR_COMP(dev, "failed to apply parameter: %d value: %d error: %#x",
					 param->id, *(int32_t *)param->data, ret);

				return ret;
			}
			LOG_WRN_COMP(dev, "applied parameter %d value %d with return code: %#x",
				  param->id, *(int32_t *)param->data, ret);
		}
		/* Obtain next parameter, it starts right after the preceding one */
		data = (char *)data + param->size;
		size -= param->size;
	}

	return 0;
}

int cadence_init_codec_object(struct processing_module *mod)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct cadence_codec_data *cd = module_get_private_data(mod);
	uint32_t obj_size;

	ret = cadence_codec_resolve_api(mod);
	if (ret < 0)
		return ret;

	/* Obtain codec name */
	API_CALL(cd, XA_API_CMD_GET_LIB_ID_STRINGS,
		 XA_CMD_TYPE_LIB_NAME, cd->name, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "failed to get lib name error: %x: ", ret);
		return ret;
	}
	/* Get codec object size */
	API_CALL(cd, XA_API_CMD_GET_API_SIZE, 0, &obj_size, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "failed to get lib object size error %x:", ret);
		return ret;
	}
	/* Allocate space for codec object */
	cd->self = mod_balloc(mod, obj_size);
	if (!cd->self) {
		LOG_ERR_COMP(dev, "failed to allocate space for lib object");
		return -ENOMEM;
	}

	LOG_DBG_COMP(dev, "allocated %d bytes for lib object", obj_size);

	/* Set all params to their default values */
	API_CALL(cd, XA_API_CMD_INIT, XA_CMD_TYPE_INIT_API_PRE_CONFIG_PARAMS,
		 NULL, ret);
	if (ret != LIB_NO_ERROR) {
		mod_free(mod, cd->self);
		return ret;
	}

	return 0;
}

int cadence_codec_resolve_api_with_id(struct processing_module *mod, uint32_t codec_id,
				      uint32_t direction)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	uint32_t api_id;
	uint32_t n_apis = cadence_api_table_size();
	xa_codec_func_t *api = NULL;
	int i;

	api_id = cadence_codec_get_api_id(codec_id, direction);
	if (api_id < 0)
		return api_id;

	/* Find and assign API function */
	for (i = 0; i < n_apis; i++) {
		if (cadence_api_table[i].id == api_id) {
			api = cadence_api_table[i].api;
			break;
		}
	}

	/* Verify API assignment */
	if (!api) {
		LOG_ERR_COMP(dev, "could not find API function for id %x",
			 api_id);
		return -EINVAL;
	}
	cd->api = api;
	cd->api_id = api_id;

	return 0;
}

static void cadence_store_api_error_code(struct comp_dev *dev,
					 XA_ERRORCODE *api_error_code,
					 int ret, const char *cmd_name)
{
	if (!api_error_code)
		return;

	if (*api_error_code && *api_error_code != ret)
		LOG_DBG_COMP(dev, "overwriting api error code at %s: old %#x new %#x",
			 cmd_name, *api_error_code, ret);

	*api_error_code = ret;
}

int cadence_codec_process_data(struct processing_module *mod,
			       XA_ERRORCODE *api_error_code)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;
	struct comp_dev *dev = mod->dev;
	bool input_over;
	uint32_t done = 0;
	int ret;

	if (api_error_code)
		*api_error_code = 0;

	if (codec->mpd.eos_reached) {
		codec->mpd.produced = 0;
		codec->mpd.consumed = 0;

		return 0;
	}

	if (cd->stream_end)
		/* The last byte of the stream is in the input buffer */
		input_over = cd->stream_pos + codec->mpd.avail >= cd->stream_end;
	else
		/* The stream is expected to end anytime soon */
		input_over = dev->expect_eos;

	if (input_over) {
		API_CALL(cd, XA_API_CMD_INPUT_OVER, 0, NULL, ret);
		if (ret != LIB_NO_ERROR) {
			if (api_error_code)
				*api_error_code = ret;

			if (LIB_IS_FATAL_ERROR(ret)) {
				LOG_ERR_COMP(dev, "input_over failed with error: %x", ret);
				return ret;
			}
		}
	}

	API_CALL(cd, XA_API_CMD_SET_INPUT_BYTES, 0, &codec->mpd.avail, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "failed to set size of input data with error: %x:", ret);
		return ret;
	}

	API_CALL(cd, XA_API_CMD_EXECUTE, XA_CMD_TYPE_DO_EXECUTE, NULL, ret);
	if (ret != LIB_NO_ERROR) {
		cadence_store_api_error_code(dev, api_error_code, ret,
					     "XA_API_CMD_EXECUTE_DO_EXECUTE");

		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "processing failed with error: %x", ret);
			return ret;
		}
	}

	API_CALL(cd, XA_API_CMD_EXECUTE, XA_CMD_TYPE_DONE_QUERY, &done, ret);
	if (ret != LIB_NO_ERROR) {
		cadence_store_api_error_code(dev, api_error_code, ret,
					     "XA_API_CMD_EXECUTE_DONE_QUERY");

		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "done query failed with error: %x", ret);
			return ret;
		}
	}

	API_CALL(cd, XA_API_CMD_GET_OUTPUT_BYTES, 0, &codec->mpd.produced, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "could not get produced bytes, error %x:",
			 ret);
		return ret;
	}

	API_CALL(cd, XA_API_CMD_GET_CURIDX_INPUT_BUF, 0, &codec->mpd.consumed, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "could not get consumed bytes, error: %x", ret);
		return ret;
	}

	if (dev->expect_eos) {
		if (cd->stream_end) {
			/* All input of the stream is consumed and no more output */
			if (!codec->mpd.produced &&
			    cd->stream_pos + codec->mpd.consumed >= cd->stream_end)
				done = true;
		} else if (cd->api_id == CADENCE_CODEC_AAC_DEC_ID && !codec->mpd.produced) {
			/*
			 * AAC decoder cannot signal DONE, without the stream end
			 * check if it stopped producing data when EOS is
			 * expected
			 */
			done = true;
		}

		if (done)
			codec->mpd.eos_reached = true;
	}

	return 0;
}

void cadence_copy_data_from_buffer(void *dest, const void *buffer_ptr, size_t bytes_to_copy,
				   size_t buffer_size, void const *buffer_start)
{
	size_t bytes_to_end = (size_t)((const uint8_t *)buffer_start +
				       buffer_size - (const uint8_t *)buffer_ptr);

	if (bytes_to_end >= bytes_to_copy) {
		/* No wrap, copy directly */
		memcpy_s(dest, bytes_to_copy, buffer_ptr, bytes_to_copy);
		return;
	}

	/* Wrap occurs, copy in two parts */
	memcpy_s(dest, bytes_to_end, buffer_ptr, bytes_to_end);
	memcpy_s((uint8_t *)dest + bytes_to_end, bytes_to_copy - bytes_to_end,
		 buffer_start, bytes_to_copy - bytes_to_end);
}

void cadence_copy_data_to_buffer(void *buffer_ptr, size_t bytes_to_copy,
				 size_t buffer_size, void *buffer_start,
				 const void *src)
{
	size_t bytes_to_end = (size_t)((uint8_t *)buffer_start +
				       buffer_size - (uint8_t *)buffer_ptr);

	if (bytes_to_end >= bytes_to_copy) {
		/* No wrap, copy directly */
		memcpy_s(buffer_ptr, bytes_to_copy, src, bytes_to_copy);
		return;
	}

	/* Wrap occurs, copy in two parts */
	memcpy_s(buffer_ptr, bytes_to_end, src, bytes_to_end);
	memcpy_s(buffer_start, bytes_to_copy - bytes_to_end,
		 (const uint8_t *)src + bytes_to_end, bytes_to_copy - bytes_to_end);
}
