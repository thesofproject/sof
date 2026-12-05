// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>
// Author: Adrian Bonislawski <adrian.bonislawski@intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/sink_source_utils.h>
#include <rtos/panic.h>
#include <sof/ipc/msg.h>
#include <rtos/cache.h>
#include <rtos/init.h>
#include <sof/lib/cold.h>
#include <sof/lib/notifier.h>
#include <sof/lib/uuid.h>
#include <sof/list.h>
#include <rtos/string.h>
#include <sof/ut.h>
#include <sof/trace/trace.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "up_down_mixer_coef.h"
#include "up_down_mixer.h"

LOG_MODULE_REGISTER(up_down_mixer, CONFIG_SOF_LOG_LEVEL);

/* these ids aligns windows driver requirement to support windows driver */
SOF_DEFINE_REG_UUID(up_down_mixer);

int32_t custom_coeffs[UP_DOWN_MIX_COEFFS_LENGTH];

__cold static int set_downmix_coefficients(struct processing_module *mod,
					   const struct ipc4_audio_format *format,
					   const enum ipc4_channel_config out_channel_config,
					   const downmix_coefficients downmix_coefficients)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int ret;

	assert_can_be_cold();

	if (cd->downmix_coefficients) {
		ret = memcpy_s(&custom_coeffs, sizeof(custom_coeffs), downmix_coefficients,
			       sizeof(int32_t) * UP_DOWN_MIX_COEFFS_LENGTH);

		if (ret < 0)
			return ret;

		cd->downmix_coefficients = custom_coeffs;

		return 0;
	}

	switch (format->ch_cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
	case IPC4_CHANNEL_CONFIG_STEREO:
	case IPC4_CHANNEL_CONFIG_2_POINT_1:
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		cd->downmix_coefficients = k_lo_ro_downmix32bit;
		break;
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
		if (format->depth == IPC4_DEPTH_16BIT)
			cd->downmix_coefficients = k_half_scaled_lo_ro_downmix16bit;
		else
			cd->downmix_coefficients = k_half_scaled_lo_ro_downmix32bit;
		break;
	case IPC4_CHANNEL_CONFIG_QUATRO:
		if (out_channel_config == IPC4_CHANNEL_CONFIG_MONO) {
			cd->downmix_coefficients = (format->depth == IPC4_DEPTH_16BIT) ?
						    k_quatro_mono_scaled_lo_ro_downmix16bit :
						    k_quatro_mono_scaled_lo_ro_downmix32bit;
		} else { /*out_channel_config == IPC4_CHANNEL_CONFIG_STEREO*/
			cd->downmix_coefficients = (format->depth == IPC4_DEPTH_16BIT) ?
						    k_half_scaled_lo_ro_downmix16bit :
						    k_half_scaled_lo_ro_downmix32bit;
		}
		break;
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		if (format->depth == IPC4_DEPTH_16BIT) {
			cd->downmix_coefficients = k_scaled_lo_ro_downmix16bit;
		} else {
			if (out_channel_config == IPC4_CHANNEL_CONFIG_5_POINT_1)
				cd->downmix_coefficients = k_lo_ro_downmix32bit;
			else
				cd->downmix_coefficients = k_scaled_lo_ro_downmix32bit;
		}
		break;
	case IPC4_CHANNEL_CONFIG_5_POINT_0:
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		cd->downmix_coefficients = k_scaled_lo_ro_downmix32bit;
		break;
	default:
		comp_err(dev, "invalid channel config.");
		return -EINVAL;
	}

	return 0;
}

__cold static up_down_mixer_routine select_mix_out_stereo(struct comp_dev *dev,
							  const struct ipc4_audio_format *format)
{
	assert_can_be_cold();

	if (format->depth == IPC4_DEPTH_16BIT) {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_MONO:
			return shiftcopy16bit_mono;
		case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		case IPC4_CHANNEL_CONFIG_STEREO:
			return shiftcopy16bit_stereo;
		case IPC4_CHANNEL_CONFIG_2_POINT_1:
		case IPC4_CHANNEL_CONFIG_3_POINT_0:
		case IPC4_CHANNEL_CONFIG_3_POINT_1:
		case IPC4_CHANNEL_CONFIG_QUATRO:
		case IPC4_CHANNEL_CONFIG_4_POINT_0:
		case IPC4_CHANNEL_CONFIG_5_POINT_0:
			return downmix16bit;
		case IPC4_CHANNEL_CONFIG_5_POINT_1:
			return downmix16bit_5_1;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			/*
			 * This is a strange situation. We will allow to process it
			 * in the release code (hoping for the best) with downmix16bit,
			 * but will log err in debug to double check if everything is ok
			 */
			return NULL;
		}
	} else {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_MONO:
			return shiftcopy32bit_mono;
		case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		case IPC4_CHANNEL_CONFIG_STEREO:
			return shiftcopy32bit_stereo;
		case IPC4_CHANNEL_CONFIG_2_POINT_1:
			return downmix32bit_2_1;
		case IPC4_CHANNEL_CONFIG_3_POINT_0:
			return downmix32bit_3_0;
		case IPC4_CHANNEL_CONFIG_3_POINT_1:
			return downmix32bit_3_1;
		case IPC4_CHANNEL_CONFIG_QUATRO:
			return downmix32bit;
		case IPC4_CHANNEL_CONFIG_4_POINT_0:
			return downmix32bit_4_0;
		case IPC4_CHANNEL_CONFIG_5_POINT_0:
			return downmix32bit_5_0_mono;
		case IPC4_CHANNEL_CONFIG_5_POINT_1:
			return downmix32bit_5_1;
		case IPC4_CHANNEL_CONFIG_7_POINT_1:
			return downmix32bit_7_1;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			/*
			 * This is a strange situation. We will allow to process it
			 * in the release code (hoping for the best) with downmix32bit,
			 * but will log err in debug to double check if everything is ok.
			 */
			return NULL;
		}
	}
}

__cold static up_down_mixer_routine select_mix_out_mono(struct comp_dev *dev,
							const struct ipc4_audio_format *format)
{
	assert_can_be_cold();

	if (format->depth == IPC4_DEPTH_16BIT) {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_STEREO:
			return downmix16bit_stereo;
		case IPC4_CHANNEL_CONFIG_3_POINT_1:
		case IPC4_CHANNEL_CONFIG_QUATRO:
		case IPC4_CHANNEL_CONFIG_4_POINT_0:
			return downmix16bit_4ch_mono;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			/*
			 * This is a strange situation. We will allow to process it
			 * in the release code (hoping for the best) with downmix16bit,
			 * but will log err in debug to double check if everything is ok
			 */
			return NULL;
		}
	} else {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		case IPC4_CHANNEL_CONFIG_STEREO:
			return downmix32bit_stereo;
		case IPC4_CHANNEL_CONFIG_3_POINT_1:
			return downmix32bit_3_1_mono;
		case IPC4_CHANNEL_CONFIG_QUATRO:
			return downmix32bit_quatro_mono;
		case IPC4_CHANNEL_CONFIG_4_POINT_0:
			return downmix32bit_4_0_mono;
		case IPC4_CHANNEL_CONFIG_5_POINT_0:
			return downmix32bit_5_0_mono;
		case IPC4_CHANNEL_CONFIG_5_POINT_1:
			return downmix32bit_5_1_mono;
		case IPC4_CHANNEL_CONFIG_7_POINT_1:
			return downmix32bit_7_1_mono;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			/*
			 * This is a strange situation. We will allow to process it
			 * in the release code (hoping for the best) with downmix32bit,
			 * but will log err in debug to double check if everything is ok.
			 */
			return NULL;
		}
	}
}

__cold static up_down_mixer_routine select_mix_out_5_1(struct comp_dev *dev,
						       const struct ipc4_audio_format *format)
{
	assert_can_be_cold();

	if (format->depth == IPC4_DEPTH_16BIT) {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_MONO:
			return upmix16bit_1_to_5_1;
		case IPC4_CHANNEL_CONFIG_STEREO:
			return upmix16bit_2_0_to_5_1;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			return NULL;
		}
	} else {
		switch (format->ch_cfg) {
		case IPC4_CHANNEL_CONFIG_MONO:
			return upmix32bit_1_to_5_1;
		case IPC4_CHANNEL_CONFIG_STEREO:
			return upmix32bit_2_0_to_5_1;
		case IPC4_CHANNEL_CONFIG_QUATRO:
			return upmix32bit_quatro_to_5_1;
		case IPC4_CHANNEL_CONFIG_4_POINT_0:
			return upmix32bit_4_0_to_5_1;
		case IPC4_CHANNEL_CONFIG_7_POINT_1:
			return downmix32bit_7_1_to_5_1;
		case IPC4_CHANNEL_CONFIG_INVALID:
		default:
			comp_err(dev, "invalid channel config.");
			return NULL;
		}
	}
}

/**
 * \brief Resolve the output slots of the 5.1 surround pair.
 * \param[in,out] cd Component private data with out_channel_map already set.
 *
 * A 5.1 Surround map names the side pair instead of the surround pair, so when
 * both surround channels are absent the side pair takes their place. The slots
 * are stored once here so the mix routines do not repeat the lookup.
 */
__cold static void set_out_surround_slots(struct up_down_mixer_data *cd)
{
	cd->out_left_surround_slot = get_channel_location(cd->out_channel_map,
							  CHANNEL_LEFT_SURROUND);
	cd->out_right_surround_slot = get_channel_location(cd->out_channel_map,
							   CHANNEL_RIGHT_SURROUND);

	/* Must support also 5.1 Surround */
	if (cd->out_left_surround_slot == CHANNEL_INVALID &&
	    cd->out_right_surround_slot == CHANNEL_INVALID) {
		cd->out_left_surround_slot = get_channel_location(cd->out_channel_map,
								  CHANNEL_LEFT_SIDE);
		cd->out_right_surround_slot = get_channel_location(cd->out_channel_map,
								   CHANNEL_RIGHT_SIDE);
	}
}

/**
 * \brief Check that every channel the mix routines write lies inside the output frame.
 * \param[in] cd Component private data with out_channel_map and the surround slots set.
 * \param[in] out_channel_config Output channel configuration.
 * \return true if each produced channel maps to a slot below the output channel count.
 *
 * The 5.1 and 7.1 output routines place each channel at the slot returned by
 * get_channel_location() without any further check, so a channel missing from
 * the map (CHANNEL_INVALID) or mapped at or above the channel count is written
 * past the output frame. The map is host supplied when coefficients_select is
 * DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP or CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP.
 */
__cold static bool out_channel_map_valid(const struct up_down_mixer_data *cd,
					 enum ipc4_channel_config out_channel_config)
{
	const channel_map map = cd->out_channel_map;

	switch (out_channel_config) {
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		return get_channel_location(map, CHANNEL_LEFT) < 6 &&
		       get_channel_location(map, CHANNEL_CENTER) < 6 &&
		       get_channel_location(map, CHANNEL_RIGHT) < 6 &&
		       cd->out_left_surround_slot < 6 &&
		       cd->out_right_surround_slot < 6 &&
		       get_channel_location(map, CHANNEL_LFE) < 6;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		/* All eight channels present means every slot is below 8 */
		return get_channel_location(map, CHANNEL_LEFT) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_CENTER) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_RIGHT) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_LEFT_SURROUND) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_RIGHT_SURROUND) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_LFE) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_LEFT_SIDE) != CHANNEL_INVALID &&
		       get_channel_location(map, CHANNEL_RIGHT_SIDE) != CHANNEL_INVALID;
	default:
		/* The mono and stereo output routines do not use the output map */
		return true;
	}
}

__cold static int init_mix(struct processing_module *mod,
			   const struct ipc4_audio_format *format,
			   enum ipc4_channel_config out_channel_config,
			   const downmix_coefficients downmix_coefficients)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	assert_can_be_cold();

	if (!format)
		return -EINVAL;

	if (out_channel_config == IPC4_CHANNEL_CONFIG_MONO) {
		/* Select dowm mixing routine. */
		cd->mix_routine = select_mix_out_mono(dev, format);

		/* Update audio format. */
		cd->out_fmt[0].channels_count = 1;
		cd->out_fmt[0].ch_cfg = IPC4_CHANNEL_CONFIG_MONO;
		cd->out_fmt[0].ch_map = create_channel_map(IPC4_CHANNEL_CONFIG_MONO);

	} else if (out_channel_config == IPC4_CHANNEL_CONFIG_STEREO) {
		/* DOWN_MIX */
		if (format->interleaving_style != IPC4_CHANNELS_INTERLEAVED ||
		    format->depth == IPC4_DEPTH_8BIT)
			return -EINVAL;

		/* Select dowm mixing routine. */
		cd->mix_routine = select_mix_out_stereo(dev, format);

		/* Update audio format. */
		cd->out_fmt[0].channels_count = 2;
		cd->out_fmt[0].ch_cfg = IPC4_CHANNEL_CONFIG_STEREO;
		cd->out_fmt[0].ch_map = create_channel_map(IPC4_CHANNEL_CONFIG_STEREO);

	} else if (out_channel_config == IPC4_CHANNEL_CONFIG_5_POINT_1) {
		/* Select dowm mixing routine. */
		cd->mix_routine = select_mix_out_5_1(dev, format);

		/* Update audio format. */
		cd->out_fmt[0].channels_count = 6;
		cd->out_fmt[0].ch_cfg = IPC4_CHANNEL_CONFIG_5_POINT_1;
		cd->out_fmt[0].ch_map = create_channel_map(IPC4_CHANNEL_CONFIG_5_POINT_1);

	} else if (out_channel_config == IPC4_CHANNEL_CONFIG_7_POINT_1 &&
		   format->ch_cfg == IPC4_CHANNEL_CONFIG_STEREO) {
		/* Select up mixing routine. */
		cd->mix_routine = upmix32bit_2_0_to_7_1;

		if (format->depth == IPC4_DEPTH_16BIT)
			return -EINVAL;
	} else {
		return -EINVAL;
	}

	/* select_mix_out_*() return NULL for unsupported in/out combos */
	if (!cd->mix_routine) {
		comp_err(dev, "unsupported channel configuration (in=%d out=%d)",
			 format->ch_cfg, out_channel_config);
		return -EINVAL;
	}

	set_out_surround_slots(cd);
	if (!out_channel_map_valid(cd, out_channel_config)) {
		comp_err(dev, "invalid output channel map 0x%08x for out=%d",
			 cd->out_channel_map, out_channel_config);
		return -EINVAL;
	}

	/* Update audio format. */
	cd->out_fmt[0].valid_bit_depth = IPC4_DEPTH_24BIT;
	cd->out_fmt[0].depth = IPC4_DEPTH_32BIT;

	cd->in_channel_no = format->channels_count;
	cd->in_channel_map = format->ch_map;
	cd->in_channel_config = format->ch_cfg;

	return set_downmix_coefficients(mod, format, out_channel_config, downmix_coefficients);
}

__cold static int up_down_mixer_free(struct processing_module *mod)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	if (!cd)
		return 0;

	mod_free(mod, cd->buf_in);
	mod_free(mod, cd->buf_out);
	mod_free(mod, cd);

	return 0;
}

__cold static int up_down_mixer_init(struct processing_module *mod)
{
	struct module_config *dst = &mod->priv.cfg;
	const struct ipc4_up_down_mixer_module_cfg *up_down_mixer = dst->init_data;
	struct module_data *mod_data = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct up_down_mixer_data *cd;
	int ret;

	assert_can_be_cold();

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	mod_data->private = cd;

	cd->buf_in = mod_balloc(mod, mod->priv.cfg.base_cfg.ibs);
	cd->buf_out = mod_balloc(mod, mod->priv.cfg.base_cfg.obs);
	if (!cd->buf_in || !cd->buf_out) {
		ret = -ENOMEM;
		goto err;
	}

	switch (up_down_mixer->coefficients_select) {
	case DEFAULT_COEFFICIENTS:
		cd->out_channel_map = create_channel_map(up_down_mixer->out_channel_config);
		ret = init_mix(mod, &mod->priv.cfg.base_cfg.audio_fmt,
			       up_down_mixer->out_channel_config, NULL);
		break;
	case CUSTOM_COEFFICIENTS:
		cd->out_channel_map = create_channel_map(up_down_mixer->out_channel_config);
		ret = init_mix(mod, &mod->priv.cfg.base_cfg.audio_fmt,
			       up_down_mixer->out_channel_config, up_down_mixer->coefficients);
		break;
	case DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP:
		cd->out_channel_map = up_down_mixer->channel_map;
		ret = init_mix(mod, &mod->priv.cfg.base_cfg.audio_fmt,
			       up_down_mixer->out_channel_config, NULL);
		break;
	case CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP:
		cd->out_channel_map = up_down_mixer->channel_map;
		ret = init_mix(mod, &mod->priv.cfg.base_cfg.audio_fmt,
			       up_down_mixer->out_channel_config, up_down_mixer->coefficients);
		break;
	default:
		comp_err(dev, "unsupported coefficient type");
		ret = -EINVAL;
		break;
	}

	if (ret < 0) {
		comp_err(dev, "failed to initialize up_down_mix");
		goto err;
	}

	return 0;

err:
	up_down_mixer_free(mod);
	return ret;
}

/*
 * Mix frames from the read position of the input circular buffer to the
 * write position of the output circular buffer. The mix routines work on
 * contiguous spans, so the frames are split at the wrap points of both
 * buffers. The buffers hold whole frames, so a frame never straddles a wrap
 * point.
 */
static int
up_down_mixer_process(struct processing_module *mod,
		      struct sof_source **input_buffers, int num_input_buffers,
		      struct sof_sink **output_buffers, int num_output_buffers)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);
	struct sof_source *source = input_buffers[0];
	struct sof_sink *sink = output_buffers[0];
	struct comp_dev *dev = mod->dev;
	const size_t in_frame_bytes = source_get_frame_bytes(source);
	const size_t out_frame_bytes = sink_get_frame_bytes(sink);
	const uint8_t *x, *x_start, *x_end;
	uint8_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	uint32_t frames, remaining, n;
	int ret = 0;
	int ret2;

	comp_dbg(dev, "entry");

	if (!in_frame_bytes || !out_frame_bytes) {
		return -EINVAL;
	}

	frames = MIN(source_get_data_frames_available(source), sink_get_free_frames(sink));
	if (!frames) {
		return 0;
	}

	ret = source_get_data(source, frames * in_frame_bytes, (const void **)&x,
			      (const void **)&x_start, &x_size);
	if (ret) {
		return -ENODATA;
	}

	ret = sink_get_buffer(sink, frames * out_frame_bytes, (void **)&y,
			      (void **)&y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return -ENODATA;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	for (remaining = frames; remaining; remaining -= n) {
		n = MIN(remaining, cir_buf_bytes_without_wrap(x, x_end) / in_frame_bytes);
		n = MIN(n, cir_buf_bytes_without_wrap(y, y_end) / out_frame_bytes);
		if (!n) {
			comp_err(dev, "a frame straddles the buffer wrap point");
			frames -= remaining;
			ret = -EINVAL;
			break;
		}

		cd->mix_routine(cd, x, n * in_frame_bytes, y);
		x = source_cir_buf_wrap(x + n * in_frame_bytes, x_start, x_end);
		y = cir_buf_wrap(y + n * out_frame_bytes, y_start, y_end);
	}

	ret2 = release_source_and_commit_sink(source, frames * in_frame_bytes,
					      sink, frames * out_frame_bytes);

	return ret ? ret : ret2;
}

static const struct module_interface up_down_mixer_interface = {
	.init = up_down_mixer_init,
	.process = up_down_mixer_process,
	.free = up_down_mixer_free
};

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(up_down_mixer_comp_tr, SOF_UUID(up_down_mixer_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(up_down_mixer_interface, up_down_mixer_uuid, up_down_mixer_comp_tr);
SOF_MODULE_INIT(up_down_mixer, sys_comp_module_up_down_mixer_interface_init);
