// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2025-2026 Intel Corporation. All rights reserved.
//

#include <sof/audio/codec_info.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/module_adapter/module/period.h>
#include <sof/audio/module_adapter/module/cadence.h>
#include <sof/audio/module_adapter/module/compress_ctrl.h>
#include <sof/audio/cadence/mp3_dec/xa_mp3_dec_api.h>
#include <sof/audio/cadence/mp3_enc/xa_mp3_enc_api.h>
#include <sof/audio/cadence/aac_dec/xa_aac_dec_api.h>
#include <sof/audio/cadence/flac_dec/xa_flac_dec_api.h>
#include <sof/ipc/msg.h>
#include <sof/schedule/ll_schedule.h>
#include <ipc/compress_params.h>
#include <ipc4/notification.h>
#include <module/module/init.h>

SOF_DEFINE_REG_UUID(cadence_codec);
LOG_MODULE_DECLARE(cadence_codec, CONFIG_SOF_LOG_LEVEL);
/* unused with Zephyr, generates no output */

int cadence_codec_resolve_api(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_config *setup_cfg = &cd->setup_cfg;
	struct snd_codec *codec_params;
	uint32_t codec_id = DEFAULT_CODEC_ID;

	/* update codec_id if setup_cfg is available */
	if (setup_cfg->avail) {
		codec_params = (struct snd_codec *)cd->setup_cfg.data;
		codec_id = codec_params->id;
	}

	return cadence_codec_resolve_api_with_id(mod, codec_id, cd->direction);
}

static int cadence_configure_mp3_dec_params(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int word_size;
	int ret;

	/* Cadence module only supports 16bit or 24 bits for word size */
	switch (cd->base_cfg.audio_fmt.depth) {
	case IPC4_DEPTH_16BIT:
		word_size = 16;
		break;
	case IPC4_DEPTH_24BIT:
	case IPC4_DEPTH_32BIT:
		word_size = 24;
		break;
	default:
		LOG_ERR_COMP(dev, "Unsupported bit depth: %d", cd->base_cfg.audio_fmt.depth);
		return -EINVAL;
	}

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_MP3DEC_CONFIG_PARAM_PCM_WDSZ,
		 (void *)&word_size, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config param word size: error: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param word size return code: %#x", ret);
	}

	return 0;
}

static int cadence_configure_mp3_enc_params(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int word_size = 16;
	int ret;

	/*
	 * Cadence encoder only supports 16-bit word size. Make sure the topology is set up
	 * correctly
	 */
	switch (cd->base_cfg.audio_fmt.depth) {
	case IPC4_DEPTH_24BIT:
	case IPC4_DEPTH_32BIT:
		LOG_ERR_COMP(dev, "Unsupported bit depth: %d for MP3 encoder",
			 cd->base_cfg.audio_fmt.depth);
		return -EINVAL;
	default:
		break;
	}

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_MP3ENC_CONFIG_PARAM_PCM_WDSZ,
		 (void *)&word_size, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config param word size: error: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param word size return code: %#x", ret);
	}

	int num_channels = cd->base_cfg.audio_fmt.channels_count;

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_MP3ENC_CONFIG_PARAM_NUM_CHANNELS,
		 (void *)&num_channels, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config num_channels: error: %#x", ret);
			return ret;
		}
	}

	int sampling_freq = cd->base_cfg.audio_fmt.sampling_frequency;

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_MP3ENC_CONFIG_PARAM_SAMP_FREQ,
		 (void *)&sampling_freq, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config sampling_frequency: error: %#x", ret);
			return ret;
		}
	}

	int bitrate = CADENCE_MP3_ENCODER_DEFAULT_BITRATE;

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_MP3ENC_CONFIG_PARAM_BITRATE,
		 (void *)&bitrate, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config bitrate: error: %#x", ret);
			return ret;
		}
	}

	return 0;
}

/** Configure AAC output and the external stream parameters needed for RAW input. */
static int cadence_configure_aac_dec_params(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_config *setup_cfg = &cd->setup_cfg;
	struct comp_dev *dev = mod->dev;
	const struct snd_codec *codec_params;
	int bitstream_format;
	int sample_rate;
	int word_size;
	int ret;

	if (!setup_cfg->avail) {
		LOG_ERR_COMP(dev, "No setup config available for AAC decoder");
		return -EINVAL;
	}

	codec_params = setup_cfg->data;
	switch (codec_params->format) {
	case SND_AUDIOSTREAMFORMAT_MP2ADTS:
	case SND_AUDIOSTREAMFORMAT_MP4ADTS:
		bitstream_format = XA_AACDEC_EBITSTREAM_TYPE_AAC_ADTS;
		break;
	case SND_AUDIOSTREAMFORMAT_ADIF:
		bitstream_format = XA_AACDEC_EBITSTREAM_TYPE_AAC_ADIF;
		break;
	case SND_AUDIOSTREAMFORMAT_RAW:
		bitstream_format = XA_AACDEC_EBITSTREAM_TYPE_AAC_RAW;
		break;
	default:
		LOG_ERR_COMP(dev, "Unsupported AAC format: %d", codec_params->format);
		return -EINVAL;
	}

	/* AAC decoder module only supports 16bit or 24 bits for word size */
	switch (cd->base_cfg.audio_fmt.depth) {
	case IPC4_DEPTH_16BIT:
		word_size = 16;
		break;
	case IPC4_DEPTH_24BIT:
	case IPC4_DEPTH_32BIT:
		word_size = 24;
		break;
	default:
		LOG_ERR_COMP(dev, "Unsupported bit depth: %d", cd->base_cfg.audio_fmt.depth);
		return -EINVAL;
	}

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_AACDEC_CONFIG_PARAM_PCM_WDSZ,
		 (void *)&word_size, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config param word size: error: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param word size return code: %#x", ret);
	}

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_AACDEC_CONFIG_PARAM_EXTERNALBSFORMAT,
		 (void *)&bitstream_format, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to apply config param bitstream format: error: %#x",
				 ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param bitstream format return code: %#x", ret);
	}

	if (bitstream_format == XA_AACDEC_EBITSTREAM_TYPE_AAC_RAW) {
		sample_rate = codec_params->sample_rate;
		API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM,
			 XA_AACDEC_CONFIG_PARAM_EXTERNAL_SAMPLERATE, &sample_rate, ret);
		if (ret != LIB_NO_ERROR) {
			if (LIB_IS_FATAL_ERROR(ret)) {
				LOG_ERR_COMP(dev, "failed to apply external sample rate: error: %#x", ret);
				return ret;
			}
			LOG_WRN_COMP(dev, "applied external sample rate return code: %#x", ret);
		}
	}

	/*
	 * The stereo AAC library always produces 2-channel interleaved output,
	 * mono streams are duplicated to both channels by default (TO_STEREO).
	 * For a mono path keep only channel 0 of the decoder output.
	 */
	if (cd->base_cfg.audio_fmt.channels_count == 1) {
		cd->mono_sample_bytes = word_size == 16 ? sizeof(int16_t) : sizeof(int32_t);
	} else if (cd->base_cfg.audio_fmt.channels_count != 2) {
		LOG_ERR_COMP(dev, "Unsupported number of channels: %u",
			 cd->base_cfg.audio_fmt.channels_count);
		return -EINVAL;
	}

	return 0;
}

/*
 * The decoder output buffer must hold a complete decoded block (samples per
 * channel). The decoder supports blocksizes up to 4608 for sample rates up to
 * 48kHz and up to 16384 above that.
 */
#define CADENCE_FLAC_DEC_DEFAULT_BLOCKSIZE	4608
#define CADENCE_FLAC_DEC_MAX_BLOCKSIZE_48K	4608
#define CADENCE_FLAC_DEC_MAX_BLOCKSIZE		16384
#define CADENCE_FLAC_DEC_MIN_BLOCKSIZE		16
/* max_blk_size value meaning "not known" (65535 is used by e.g. fcplay) */
#define CADENCE_FLAC_DEC_BLOCKSIZE_UNKNOWN	65535

/*
 * Select the decoder output block size from the STREAMINFO max blocksize passed
 * by the host in snd_codec.options.flac_d. If it is not provided, fall back to
 * the maximum supported blocksize for <= 48kHz.
 * Note: the memory needed scales with the blocksize, the module heap must be
 * sized accordingly.
 */
static int cadence_flac_dec_get_blocksize(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	const struct snd_codec *codec_params;
	uint32_t max_blk, rate;

	if (!cd->setup_cfg.avail || !cd->setup_cfg.data)
		return CADENCE_FLAC_DEC_DEFAULT_BLOCKSIZE;

	codec_params = cd->setup_cfg.data;
	max_blk = codec_params->options.flac_d.max_blk_size;
	/* stream sample rate, fall back to the module format if not provided */
	rate = codec_params->sample_rate ? codec_params->sample_rate :
					   cd->base_cfg.audio_fmt.sampling_frequency;

	if (!max_blk || max_blk == CADENCE_FLAC_DEC_BLOCKSIZE_UNKNOWN) {
		LOG_DBG_COMP(dev, "FLAC max blocksize not provided, using %d",
			  CADENCE_FLAC_DEC_DEFAULT_BLOCKSIZE);
		return CADENCE_FLAC_DEC_DEFAULT_BLOCKSIZE;
	}

	if (max_blk < CADENCE_FLAC_DEC_MIN_BLOCKSIZE ||
	    max_blk > (rate <= 48000 ? CADENCE_FLAC_DEC_MAX_BLOCKSIZE_48K :
				       CADENCE_FLAC_DEC_MAX_BLOCKSIZE)) {
		LOG_ERR_COMP(dev, "Unsupported FLAC max blocksize %u at %u Hz", max_blk, rate);
		return -EINVAL;
	}

	LOG_DBG_COMP(dev, "FLAC max blocksize %u", max_blk);
	return max_blk;
}

static int cadence_configure_flac_dec_params(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int channels = cd->base_cfg.audio_fmt.channels_count;
	int output_blocksize;
	int bits_per_sample;
	/*
	 * Input buffer does not need to hold a whole frame: the decoder consumes
	 * partial frames and continues on the next DO_EXECUTE call
	 * (XA_FLACDEC_EXECUTE_NONFATAL_PARTIALLY_DECODABLE_INPUT).
	 */
	int input_framesize = 4096;
	int ret;

	output_blocksize = cadence_flac_dec_get_blocksize(mod);
	if (output_blocksize < 0)
		return output_blocksize;
	cd->flac_max_blocksize = output_blocksize;

	/* Configure input frame size - 4KB as per the library memory table */
	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_FLAC_DEC_CONFIG_PARAM_INPUT_FRAMESIZE,
		 (void *)&input_framesize, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to set input framesize: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param input framesize return code: %#x", ret);
	}

	/*
	 * Configure the number of channels to support, otherwise the library
	 * allocates its output buffer for the maximum (8) channels.
	 */
	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_FLAC_DEC_CONFIG_PARAM_CHANNELS,
		 (void *)&channels, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to set channels: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param channels return code: %#x", ret);
	}

	/* Configure output block size to limit memory allocation */
	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_FLAC_DEC_CONFIG_PARAM_OUTPUT_BLOCKSIZE,
		 (void *)&output_blocksize, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to set output blocksize: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param output blocksize return code: %#x", ret);
	}

	/* FLAC decoder module supports 16bit, 24 bits, or 32 bits for bits per sample */
	switch (cd->base_cfg.audio_fmt.depth) {
	case IPC4_DEPTH_16BIT:
		bits_per_sample = 16;
		break;
	case IPC4_DEPTH_24BIT:
	case IPC4_DEPTH_32BIT:
		bits_per_sample = 24;
		break;
	default:
		LOG_ERR_COMP(dev, "Unsupported bit depth: %d", cd->base_cfg.audio_fmt.depth);
		return -EINVAL;
	}

	API_CALL(cd, XA_API_CMD_SET_CONFIG_PARAM, XA_FLAC_DEC_CONFIG_PARAM_BITS_PER_SAMPLE,
		 (void *)&bits_per_sample, ret);
	if (ret != LIB_NO_ERROR) {
		if (LIB_IS_FATAL_ERROR(ret)) {
			LOG_ERR_COMP(dev, "failed to set bits per sample: %#x", ret);
			return ret;
		}
		LOG_WRN_COMP(dev, "applied param bits per sample return code: %#x", ret);
	}

	return 0;
}

static int cadence_configure_codec_params(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);

	switch (cd->api_id) {
	case CADENCE_CODEC_MP3_DEC_ID:
		return cadence_configure_mp3_dec_params(mod);
	case CADENCE_CODEC_MP3_ENC_ID:
		return cadence_configure_mp3_enc_params(mod);
	case CADENCE_CODEC_AAC_DEC_ID:
		return cadence_configure_aac_dec_params(mod);
	case CADENCE_CODEC_VORBIS_DEC_ID:
		/* No configuration needed for Vorbis */
		return 0;
	case SOF_COMPRESS_CODEC_PCM_DEC_ID:
		/* No configuration needed for PCM decoder */
		return 0;
	case CADENCE_CODEC_FLAC_DEC_ID:
		return cadence_configure_flac_dec_params(mod);
	default:
		break;
	}

	LOG_ERR_COMP(mod->dev, "Unsupported codec API ID: %u", cd->api_id);
	return -EINVAL;
}

static struct ipc_msg *cadence_codec_notification_init(struct processing_module *mod)
{
	struct comp_dev *dev = mod->dev;
	struct comp_ipc_config *ipc_config = &dev->ipc_config;
	struct sof_ipc4_notify_module_data *msg_module_data;
	union ipc4_notification_header primary;
	struct ipc_msg *msg;

	primary.dat = 0;
	primary.r.notif_type = SOF_IPC4_MODULE_NOTIFICATION;
	primary.r.type = SOF_IPC4_GLB_NOTIFICATION;
	primary.r.rsp = SOF_IPC4_MESSAGE_DIR_MSG_REQUEST;
	primary.r.msg_tgt = SOF_IPC4_MESSAGE_TARGET_FW_GEN_MSG;
	msg = mod_ipc_msg_w_ext_init(mod, primary.dat, 0, sizeof(*msg_module_data));
	if (!msg)
		return NULL;

	msg_module_data = (struct sof_ipc4_notify_module_data *)msg->tx_data;
	msg_module_data->instance_id = IPC4_INST_ID(ipc_config->id);
	msg_module_data->module_id = IPC4_MOD_ID(ipc_config->id);
	msg_module_data->event_id = SOF_IPC4_NOTIFY_MODULE_EVENTID_COMPR_MAGIC_VAL;
	msg_module_data->event_data_size = 0;

	return msg;
}

static int cadence_codec_init(struct processing_module *mod)
{
	struct module_data *codec = &mod->priv;
	struct module_config *cfg = &codec->cfg;
	struct module_ext_init_data *ext_data = cfg->ext_data;
	struct module_config *setup_cfg = NULL;
	struct cadence_codec_data *cd;
	struct comp_dev *dev = mod->dev;
	int mem_tabs_size;
	int ret;

	LOG_DBG_COMP(dev, "cadence_codec_init() start");

	cd = mod_zalloc(mod, sizeof(struct cadence_codec_data));
	if (!cd) {
		LOG_ERR_COMP(dev, "failed to allocate memory for cadence codec data");
		return -ENOMEM;
	}

	codec->private = cd;
	cd->msg = cadence_codec_notification_init(mod);
	if (!cd->msg) {
		LOG_ERR_COMP(dev, "failed to allocate IPC notification template");
		ret = -ENOMEM;
		goto free_cd;
	}

	memcpy_s(&cd->base_cfg, sizeof(cd->base_cfg), &cfg->base_cfg, sizeof(cd->base_cfg));

	codec->mpd.init_done = 0;

	/* copy the setup config only for the first init */
	if (codec->state == MODULE_DISABLED && ext_data->module_data_size > 0) {
		int size = ext_data->module_data_size;
		uint8_t *init_bytes;
		uint32_t direction;

		/* the init payload holds the codec params followed by the
		 * direction word; validate the size up front before using it
		 */
		if (size < (int)(sizeof(struct snd_codec) + sizeof(uint32_t))) {
			LOG_ERR_COMP(dev, "setup config too small: %d", size);
			ret = -EINVAL;
			goto free_cd;
		}

		setup_cfg = &cd->setup_cfg;

		/* allocate memory for set up config (codec params) */
		setup_cfg->data = mod_alloc(mod, size);
		if (!setup_cfg->data) {
			LOG_ERR_COMP(dev, "failed to alloc setup config");
			ret = -ENOMEM;
			goto free_notification;
		}

		setup_cfg->size = size;
		ret = memcpy_s(setup_cfg->data, size, ext_data->module_data, size);
		if (ret) {
			LOG_ERR_COMP(dev, "failed to copy setup config %d", ret);
			goto free_cfg;
		}
		setup_cfg->avail = true;
		codec->cfg.avail = false;

		/* direction follows the codec params; copy it out rather than
		 * dereferencing a possibly unaligned uint32_t pointer
		 */
		init_bytes = (uint8_t *)ext_data->module_data;
		memcpy(&direction, init_bytes + sizeof(struct snd_codec),
		       sizeof(direction));
		cd->direction = direction;

		LOG_INF_COMP(dev, "codec direction set to %u", cd->direction);
	}

	ret = cadence_init_codec_object(mod);
	if (ret)
		goto free_cfg;

	ret = cadence_configure_codec_params(mod);
	if (ret)
		goto free_cfg;

	/* Allocate memory for the codec */
	API_CALL(cd, XA_API_CMD_GET_MEMTABS_SIZE, 0, &mem_tabs_size, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to get memtabs size", ret);
		goto free_cfg;
	}

	cd->mem_tabs = mod_alloc(mod, mem_tabs_size);
	if (!cd->mem_tabs) {
		LOG_ERR_COMP(dev, "failed to allocate space for memtabs");
		goto free_cfg;
	}

	LOG_DBG_COMP(dev, "allocated %d bytes for memtabs", mem_tabs_size);

	API_CALL(cd, XA_API_CMD_SET_MEMTABS_PTR, 0, cd->mem_tabs, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to set memtabs", ret);
		goto free;
	}

	ret = cadence_codec_init_memory_tables(mod);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "error %x: failed to init memory tables", ret);
		goto free;
	}

	LOG_DBG_COMP(dev, "cadence_codec_init() done");

	return 0;
free:
	mod_free(mod, cd->mem_tabs);
free_cfg:
	if (setup_cfg)
		mod_free(mod, setup_cfg->data);
free_notification:
	mod_ipc_msg_free(mod, cd->msg);
free_cd:
	mod_free(mod, cd);

	return ret;
}

int cadence_codec_apply_config(struct processing_module *mod)
{
	int size;
	struct module_config *cfg;
	void *data;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;

	cfg = &codec->cfg;

	/* this will be true during prepare if there's no config available after init */
	if (!cfg->avail)
		return 0;

	data = cfg->data;
	size = cfg->size;

	if (!size) {
		LOG_ERR_COMP(dev, "error: no data available in config to apply");
		return -EIO;
	}

	return cadence_codec_apply_params(mod, size, data);
}

static int cadence_codec_prepare(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	int ret = 0;
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	uint32_t period;

	LOG_DBG_COMP(dev, "cadence_codec_prepare() start");

	ret = cadence_codec_apply_config(mod);
	if (ret) {
		LOG_ERR_COMP(dev, "failed to apply config error %x:", ret);
		return ret;
	}

	/* Check init done status. Note, it may happen that init_done flag will return
	 * false value, this is normal since some codec variants needs input in order to
	 * fully finish initialization. That's why at codec_adapter_copy() we call
	 * codec_init_process() base on result obtained below.
	 */
#ifdef CONFIG_CADENCE_CODEC_WRAPPER
	/* TODO: remove the "#ifdef CONFIG_CADENCE_CODEC_WRAPPER" once cadence fixes the bug
	 * in the init/prepare sequence. Basically below API_CALL shall return 1 for
	 * PCM streams and 0 for compress ones. As it turns out currently it returns 1
	 * in both cases so in turn compress stream won't finish its prepare during first copy
	 * in codec_adapter_copy().
	 */
	API_CALL(cd, XA_API_CMD_INIT, XA_CMD_TYPE_INIT_DONE_QUERY,
		 &codec->mpd.init_done, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "failed to get lib init status error %x:", ret);
		return ret;
	}
#endif

	/* set the period based on the minimum required input data size */
	period = 1000000ULL * codec->mpd.in_buff_size /
		 (source_get_frame_bytes(sources[0]) * source_get_rate(sources[0]));
	LOG_DBG_COMP(dev, "period set to %u usec", period);

	/* align down period to LL cycle time */
	period /= LL_TIMER_PERIOD_US;
	period *= LL_TIMER_PERIOD_US;
	module_set_period(mod, period);

	LOG_DBG_COMP(dev, "cadence_codec_prepare() done");
	return 0;
}

/** Detect zero-filled host padding while draining RAW AAC. */
static bool cadence_raw_aac_input_is_padding(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;
	const uint8_t *input = codec->mpd.in_buff;
	const struct snd_codec *codec_params = cd->setup_cfg.data;
	uint32_t offset;

	if (!mod->dev->expect_eos || cd->api_id != CADENCE_CODEC_AAC_DEC_ID ||
	    !cd->setup_cfg.avail || codec_params->format != SND_AUDIOSTREAMFORMAT_RAW)
		return false;

	for (offset = 0; offset < codec->mpd.avail; offset++)
		if (input[offset])
			return false;

	return true;
}

/** Compact the stereo decoder output in place to channel 0 for a mono path. */
static void cadence_stereo_to_mono(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;
	uint32_t frames;
	uint32_t i;

	if (!cd->mono_sample_bytes || !codec->mpd.produced)
		return;

	frames = codec->mpd.produced / (2 * cd->mono_sample_bytes);

	if (cd->mono_sample_bytes == sizeof(int16_t)) {
		int16_t *buf = codec->mpd.out_buff;

		for (i = 0; i < frames; i++)
			buf[i] = buf[2 * i];
	} else {
		int32_t *buf = codec->mpd.out_buff;

		for (i = 0; i < frames; i++)
			buf[i] = buf[2 * i];
	}

	codec->mpd.produced = frames * cd->mono_sample_bytes;
}

/*
 * The FLAC library writes the samples in a layout given by the bit depth of
 * the stream, it does not follow the configured bits per sample:
 *  8 bit: 16 bit words, the sample is in the 8 most significant bits
 * 12 bit: 32 bit words, the sample is in the 12 least significant bits
 * 16 bit: 16 bit words
 * 20 bit: 32 bit words, the sample is in the 20 least significant bits
 * 24 bit: 32 bit words, the sample is in the 24 most significant bits
 *
 * The host selects S16_LE for streams up to 16 bits and S32_LE above, check
 * that the decoder output matches and can be converted in place to it.
 */
static int cadence_flac_dec_check_output(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	uint32_t depth = cd->base_cfg.audio_fmt.depth;
	struct comp_dev *dev = mod->dev;
	int bps = 0;
	int ret;

	if (cd->api_id != CADENCE_CODEC_FLAC_DEC_ID)
		return 0;

	cd->flac_bps = 0;

	API_CALL(cd, XA_API_CMD_GET_CONFIG_PARAM, XA_FLAC_DEC_CONFIG_PARAM_BITS_PER_SAMPLE,
		 &bps, ret);
	if (ret != LIB_NO_ERROR) {
		LOG_ERR_COMP(dev, "failed to get bits per sample: %#x", ret);
		return -EINVAL;
	}

	switch (bps) {
	case 8:
	case 12:
	case 16:
		ret = depth == IPC4_DEPTH_16BIT;
		break;
	case 20:
	case 24:
		ret = depth == IPC4_DEPTH_32BIT;
		break;
	default:
		ret = 0;
		break;
	}

	if (!ret) {
		LOG_ERR_COMP(dev, "Unsupported %d bit FLAC stream for %u bit output", bps, depth);
		return -EINVAL;
	}

	LOG_INF_COMP(dev, "%d bit FLAC stream, %u bit output, output buffer %u bytes",
		  bps, depth, mod->priv.mpd.out_buff_size);
	cd->flac_bps = bps;

	return 0;
}

/** Convert the FLAC decoder output in place to the pipeline sample format. */
static void cadence_flac_dec_convert_output(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;
	uint32_t samples;
	uint32_t i;

	if (!codec->mpd.produced)
		return;

	switch (cd->flac_bps) {
	case 12:
		{
			/* LSB aligned 32 bit to S16_LE */
			const int32_t *in = codec->mpd.out_buff;
			int16_t *out = codec->mpd.out_buff;

			samples = codec->mpd.produced / sizeof(int32_t);
			for (i = 0; i < samples; i++)
				out[i] = (int16_t)((uint32_t)in[i] << 4);
			codec->mpd.produced = samples * sizeof(int16_t);
		}
		break;
	case 20:
		{
			/* LSB aligned 32 bit to S32_LE */
			int32_t *buf = codec->mpd.out_buff;

			samples = codec->mpd.produced / sizeof(int32_t);
			for (i = 0; i < samples; i++)
				buf[i] = (int32_t)((uint32_t)buf[i] << 12);
		}
		break;
	default:
		/* 8 (in S16_LE), 16 and 24 bit are in the pipeline format */
		break;
	}
}

/**
 * Number of input bytes to pass to the codec in one call.
 *
 * Without the stream end a full input buffer is used. With the stream end
 * known only the remaining bytes of the stream are passed, the last buffer of
 * the stream can be partial and nothing is passed once the whole stream is
 * consumed.
 */
static size_t cadence_input_size(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;
	uint64_t remaining;

	if (!cd->stream_end)
		return codec->mpd.in_buff_size;

	if (cd->stream_pos >= cd->stream_end)
		return 0;

	remaining = cd->stream_end - cd->stream_pos;

	return MIN(remaining, (uint64_t)codec->mpd.in_buff_size);
}

static void cadence_release_input(struct processing_module *mod, struct sof_source *source,
				  size_t bytes)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);

	source_release_data(source, bytes);
	cd->stream_pos += bytes;
}

/** Notify the host and the sink once about the end of the stream. */
static void cadence_codec_notify_eos(struct processing_module *mod, struct sof_sink *sink)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;

	if (codec->mpd.eos_notification_sent)
		return;

	ipc_msg_send(cd->msg, NULL, false);
	codec->mpd.eos_notification_sent = true;

	/* Set EOS for the sink as we are not going to produce more data */
	audio_buffer_set_eos(sof_audio_buffer_from_sink(sink));
}

/**
 * Stop decoding the stream after a codec error.
 *
 * The error is returned once to report it to the host, the remaining input of
 * the stream is dropped to not to block the host and the end of stream is
 * signalled on drain to complete it.
 */
static int cadence_codec_fail(struct processing_module *mod, int ret)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);

	LOG_ERR_COMP(mod->dev, "codec error %#x, stop decoding the stream", ret);
	cd->failed = true;

	return ret;
}

static int cadence_codec_drop_input(struct processing_module *mod, struct sof_source *source,
				    struct sof_sink *sink)
{
	struct module_data *codec = &mod->priv;
	size_t avail = source_get_data_available(source);
	const void *data_ptr, *buffer_start;
	size_t buffer_size;
	int ret;

	if (avail) {
		ret = source_get_data(source, avail, &data_ptr, &buffer_start, &buffer_size);
		if (ret)
			return ret;

		cadence_release_input(mod, source, avail);
	}

	if (mod->dev->expect_eos) {
		codec->mpd.eos_reached = true;
		cadence_codec_notify_eos(mod, sink);
	}

	return 0;
}

static int cadence_codec_process(struct processing_module *mod, struct sof_source **sources,
				 int num_of_sources, struct sof_sink **sinks, int num_of_sinks)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct module_data *codec = &mod->priv;
	size_t in_size = source_get_data_available(sources[0]);
	size_t out_space = sink_get_free_size(sinks[0]);
	const void *source_buffer_start, *src_ptr;
	void *sink_buffer_start, *sink_ptr;
	size_t src_bytes, sink_bytes;
	uint32_t remaining = in_size;
	size_t input_size;
	int ret;

	if (cd->failed)
		return cadence_codec_drop_input(mod, sources[0], sinks[0]);

	input_size = cadence_input_size(mod);

	if (!codec->mpd.init_done) {
		if (!input_size || remaining < input_size)
			return -ENODATA;

		/* Acquire data from the source buffer */
		ret = source_get_data(sources[0], input_size, &src_ptr,
				      (const void **)&source_buffer_start, &src_bytes);
		if (ret) {
			LOG_ERR_COMP(dev, "cannot get data from source buffer");
			return ret;
		}

		cadence_copy_data_from_buffer(codec->mpd.in_buff, src_ptr, input_size,
					      src_bytes, source_buffer_start);

		codec->mpd.avail = input_size;
		ret = cadence_codec_init_process(mod);
		if (ret) {
			source_release_data(sources[0], 0);
			return cadence_codec_fail(mod, ret);
		}

		remaining -= codec->mpd.consumed;
		cadence_release_input(mod, sources[0], codec->mpd.consumed);
		input_size = cadence_input_size(mod);

		/*
		 * The codec may need more input to complete the initialization
		 * (e.g. FLAC metadata spanning multiple input buffers), do not
		 * start decoding until it is done.
		 */
		if (!codec->mpd.init_done) {
			codec->mpd.consumed = 0;
			return 0;
		}

		ret = cadence_flac_dec_check_output(mod);
		if (ret)
			return cadence_codec_fail(mod, ret);
	}

	codec->mpd.consumed = 0;

	/* Proceed only if we have enough data to fill the module buffer */
	if (remaining < input_size)
		return -ENODATA;

	if (input_size) {
		/* Acquire data from the source buffer */
		ret = source_get_data(sources[0], input_size, &src_ptr, &source_buffer_start,
				      &src_bytes);
		if (ret) {
			LOG_ERR_COMP(dev, "cannot get data from source buffer");
			return ret;
		}

		cadence_copy_data_from_buffer(codec->mpd.in_buff, src_ptr, input_size,
					      src_bytes, source_buffer_start);
	}

	codec->mpd.avail = input_size;
	if (!cd->stream_end && cadence_raw_aac_input_is_padding(mod))
		codec->mpd.avail = 0;

	LOG_DBG_COMP(dev, "cadence_codec_process() start");

	ret = cadence_codec_process_data(mod, NULL);
	if (ret) {
		source_release_data(sources[0], 0);
		return cadence_codec_fail(mod, ret);
	}

	if (codec->mpd.eos_reached)
		cadence_codec_notify_eos(mod, sinks[0]);

	cadence_flac_dec_convert_output(mod);
	cadence_stereo_to_mono(mod);

	/* do not proceed if not enough free space left */
	if (out_space < codec->mpd.produced) {
		source_release_data(sources[0], 0);
		return -ENOSPC;
	}

	ret = sink_get_buffer(sinks[0], codec->mpd.produced, &sink_ptr, &sink_buffer_start,
			      &sink_bytes);
	if (ret) {
		LOG_ERR_COMP(dev, "cannot get sink buffer");
		source_release_data(sources[0], 0);
		return ret;
	}

	/* Copy the produced samples into the output buffer */
	cadence_copy_data_to_buffer(sink_ptr, codec->mpd.produced, sink_bytes,
				    sink_buffer_start, codec->mpd.out_buff);

	cadence_release_input(mod, sources[0], codec->mpd.consumed);
	sink_commit_buffer(sinks[0], codec->mpd.produced);

	/* reset produced and consumed */
	codec->mpd.consumed = 0;
	codec->mpd.produced = 0;

	LOG_DBG_COMP(dev, "cadence_codec_process() done");

	return 0;
}

/**
 * Handle a stream control parameter blob.
 *
 * Return: 1 if the blob was handled, 0 if it does not contain stream
 * controls, negative error code on malformed blob.
 */
static int cadence_handle_compr_ctrl(struct processing_module *mod, const uint8_t *data,
				     size_t size)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	const struct module_param *param = (const struct module_param *)data;
	struct comp_dev *dev = mod->dev;

	if (size < sizeof(*param) || !sof_compr_ctrl_is_ctrl(param->id))
		return 0;

	while (size >= sizeof(*param)) {
		param = (const struct module_param *)data;

		if (param->size < sizeof(*param) || param->size > size) {
			LOG_ERR_COMP(dev, "invalid stream control size %u, %zu bytes left",
				 param->size, size);
			return -EINVAL;
		}

		if (!sof_compr_ctrl_is_ctrl(param->id)) {
			LOG_WRN_COMP(dev, "skipping non stream control %#x", param->id);
		} else {
			switch (sof_compr_ctrl_get_ctrl(param->id)) {
			case SOF_COMPR_CTRL_STREAM_END:
				if (param->size < sizeof(*param) + sizeof(cd->stream_end)) {
					LOG_ERR_COMP(dev, "invalid stream end size %u", param->size);
					return -EINVAL;
				}

				memcpy_s(&cd->stream_end, sizeof(cd->stream_end), param->data,
					 sizeof(cd->stream_end));
				LOG_INF_COMP(dev, "stream end %u, position %u",
					  (uint32_t)cd->stream_end,
					  (uint32_t)cd->stream_pos);
				break;
			default:
				LOG_WRN_COMP(dev, "unknown stream control %#x", param->id);
				break;
			}
		}

		data += param->size;
		size -= param->size;
	}

	return 1;
}

static int cadence_ipc4_set_configuration(struct processing_module *mod, uint32_t config_id,
					  enum module_cfg_fragment_position pos,
					  uint32_t data_offset_size, const uint8_t *fragment,
					  size_t fragment_size, uint8_t *response,
					  size_t response_size)
{
	int ret;

	/* Stream controls are sent in a single fragment and are not stored */
	if (pos == MODULE_CFG_FRAGMENT_SINGLE) {
		ret = cadence_handle_compr_ctrl(mod, fragment, fragment_size);
		if (ret)
			return ret < 0 ? ret : 0;
	}

	return cadence_codec_set_configuration(mod, config_id, pos, data_offset_size, fragment,
					       fragment_size, response, response_size);
}

static int cadence_codec_reset(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;

	codec->mpd.init_done = 0;
	codec->mpd.eos_reached = false;
	codec->mpd.eos_notification_sent = false;
	cd->stream_pos = 0;
	cd->stream_end = 0;
	cd->flac_bps = 0;
	cd->failed = false;

	return 0;
}

static bool cadence_is_ready_to_process(struct processing_module *mod,
					struct sof_source **sources, int num_of_sources,
					struct sof_sink **sinks, int num_of_sinks)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);
	struct module_data *codec = &mod->priv;

	/* nothing to do after the end of stream is signalled */
	if (codec->mpd.eos_notification_sent)
		return false;

	/* drop the input and signal the end of stream after an error */
	if (cd->failed)
		return source_get_data_available(sources[0]) || mod->dev->expect_eos;

	if (source_get_data_available(sources[0]) < cadence_input_size(mod) ||
	    sink_get_free_size(sinks[0]) < codec->mpd.out_buff_size)
		return false;

	return true;
}

static int ipc4_cadence_codec_free(struct processing_module *mod)
{
	struct cadence_codec_data *cd = module_get_private_data(mod);

	mod_ipc_msg_free(mod, cd->msg);

	return cadence_codec_free(mod);
}

static const struct module_interface cadence_codec_interface = {
	.init = cadence_codec_init,
	.prepare = cadence_codec_prepare,
	.process = cadence_codec_process,
	.set_configuration = cadence_ipc4_set_configuration,
	.reset = cadence_codec_reset,
	.free = ipc4_cadence_codec_free,
	.is_ready_to_process = cadence_is_ready_to_process,
};

DECLARE_MODULE_ADAPTER(cadence_codec_interface, cadence_codec_uuid, cadence_codec_tr);

#if defined(CONFIG_CADENCE_CODEC_AAC_DEC) || defined(CONFIG_CADENCE_CODEC_MP3_DEC) || \
	defined(CONFIG_CADENCE_CODEC_MP3_ENC) || defined(CONFIG_CADENCE_CODEC_VORBIS_DEC) || \
	defined(CONFIG_CADENCE_CODEC_FLAC_DEC) || defined(CONFIG_SOF_COMPRESS_CODEC_PCM_DEC)
static const uint32_t cadence_codec_info_items[] = {
#ifdef CONFIG_CADENCE_CODEC_AAC_DEC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_AAC, SOF_IPC_STREAM_PLAYBACK),
#endif
#ifdef CONFIG_CADENCE_CODEC_MP3_DEC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_MP3, SOF_IPC_STREAM_PLAYBACK),
#endif
#ifdef CONFIG_CADENCE_CODEC_MP3_ENC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_MP3, SOF_IPC_STREAM_CAPTURE),
#endif
#ifdef CONFIG_CADENCE_CODEC_VORBIS_DEC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_VORBIS, SOF_IPC_STREAM_PLAYBACK),
#endif
#ifdef CONFIG_CADENCE_CODEC_FLAC_DEC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_FLAC, SOF_IPC_STREAM_PLAYBACK),
#endif
#ifdef CONFIG_SOF_COMPRESS_CODEC_PCM_DEC
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_PCM, SOF_IPC_STREAM_PLAYBACK),
#endif
};
#endif

static __maybe_unused int sys_comp_cadence_codec_init(void)
{
	sys_comp_module_cadence_codec_interface_init();
#if defined(CONFIG_CADENCE_CODEC_AAC_DEC) || defined(CONFIG_CADENCE_CODEC_MP3_DEC) || \
	defined(CONFIG_CADENCE_CODEC_MP3_ENC) || defined(CONFIG_CADENCE_CODEC_VORBIS_DEC) || \
	defined(CONFIG_CADENCE_CODEC_FLAC_DEC) || defined(CONFIG_SOF_COMPRESS_CODEC_PCM_DEC)
	sof_codec_info_add_items(&cadence_codec_interface, cadence_codec_info_items,
				 ARRAY_SIZE(cadence_codec_info_items));
#endif
	return 0;
}

SOF_MODULE_INIT(cadence_codec, sys_comp_cadence_codec_init);
