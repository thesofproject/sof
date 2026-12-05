// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>
// Author: Adrian Bonislawski <adrian.bonislawski@intel.com>

#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/source_api.h>
#include <sof/lib/uuid.h>
#include <sof/math/numbers.h>
#include <sof/trace/trace.h>
#include <rtos/init.h>
#include <rtos/string.h>
#include <ipc4/base-config.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "up_down_mixer_coef.h"
#include "up_down_mixer.h"

LOG_MODULE_REGISTER(up_down_mixer, CONFIG_SOF_LOG_LEVEL);

/* these ids aligns windows driver requirement to support windows driver */
SOF_DEFINE_REG_UUID(up_down_mixer);

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(up_down_mixer_comp_tr, SOF_UUID(up_down_mixer_uuid), LOG_LEVEL_INFO);

/* No slot */
#define UDM_NO_SLOT	0xff

#define CH(ch)		(1U << CHANNEL_##ch)
#define CH_ALL		(CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(LEFT_SURROUND) | \
			 CH(RIGHT_SURROUND) | CH(LEFT_SIDE) | CH(RIGHT_SIDE) | CH(LFE))

/*
 * Input channel configurations: channel count and the channels present, as a
 * bit mask of enum ipc4_channel_index. CHANNEL_CENTER_SURROUND of 4.0 has the
 * value of CHANNEL_LEFT_SURROUND. The mono channel is taken as the centre and
 * the dual mono channels as left and right, by position.
 */
static const struct udm_config {
	enum ipc4_channel_config cfg;
	uint8_t channels;
	uint8_t set;
} udm_configs[] = {
	{ IPC4_CHANNEL_CONFIG_MONO, 1, CH(CENTER) },
	{ IPC4_CHANNEL_CONFIG_DUAL_MONO, 2, CH(LEFT) | CH(RIGHT) },
	{ IPC4_CHANNEL_CONFIG_STEREO, 2, CH(LEFT) | CH(RIGHT) },
	{ IPC4_CHANNEL_CONFIG_2_POINT_1, 3, CH(LEFT) | CH(RIGHT) | CH(LFE) },
	{ IPC4_CHANNEL_CONFIG_3_POINT_0, 3, CH(LEFT) | CH(CENTER) | CH(RIGHT) },
	{ IPC4_CHANNEL_CONFIG_3_POINT_1, 4, CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(LFE) },
	{ IPC4_CHANNEL_CONFIG_QUATRO, 4,
	  CH(LEFT) | CH(RIGHT) | CH(LEFT_SURROUND) | CH(RIGHT_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_4_POINT_0, 4,
	  CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(CENTER_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_5_POINT_0, 5,
	  CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(LEFT_SURROUND) | CH(RIGHT_SURROUND) },
	{ IPC4_CHANNEL_CONFIG_5_POINT_1, 6,
	  CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(LEFT_SURROUND) | CH(RIGHT_SURROUND) |
	  CH(LFE) },
	{ IPC4_CHANNEL_CONFIG_7_POINT_1, 8, CH_ALL },
};

static const struct udm_config *udm_find_config(enum ipc4_channel_config cfg)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(udm_configs); i++) {
		if (udm_configs[i].cfg == cfg) {
			return &udm_configs[i];
		}
	}

	return NULL;
}

/*
 * Slot of each input channel. The mono and dual mono slots are taken by
 * position. A 5.1 or 5.0 map may name the side pair instead of the surround
 * pair; the side pair is then used as the surround pair, and the function
 * returns 1.
 */
static int udm_in_slots(const struct udm_config *in, channel_map map, uint8_t *slot)
{
	int side_pair = 0;
	int ch;

	memset(slot, UDM_NO_SLOT, UP_DOWN_MIXER_MAX_CHANNELS);

	switch (in->cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		slot[CHANNEL_CENTER] = 0;
		return 0;
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		slot[CHANNEL_LEFT] = 0;
		slot[CHANNEL_RIGHT] = 1;
		return 0;
	default:
		break;
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if (in->set & (1U << ch)) {
			slot[ch] = get_channel_location(map, ch);
		}
	}

	if (in->cfg != IPC4_CHANNEL_CONFIG_7_POINT_1 &&
	    (in->set & CH(RIGHT_SURROUND)) &&
	    slot[CHANNEL_LEFT_SURROUND] == CHANNEL_INVALID &&
	    slot[CHANNEL_RIGHT_SURROUND] == CHANNEL_INVALID) {
		slot[CHANNEL_LEFT_SURROUND] = get_channel_location(map, CHANNEL_LEFT_SIDE);
		slot[CHANNEL_RIGHT_SURROUND] = get_channel_location(map, CHANNEL_RIGHT_SIDE);
		side_pair = 1;
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if ((in->set & (1U << ch)) && slot[ch] >= in->channels) {
			return -EINVAL;
		}
	}

	return side_pair;
}

/*
 * Slot of each output channel. The mono output channel is the centre. A 5.1
 * map may name the side pair instead of the surround pair; the surround pair
 * is then written to the side pair slots.
 */
static int udm_out_slots(enum ipc4_channel_config out_cfg, channel_map map, uint8_t *slot)
{
	uint8_t set, channels;
	int ch;

	memset(slot, UDM_NO_SLOT, UP_DOWN_MIXER_MAX_CHANNELS);

	switch (out_cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		slot[CHANNEL_CENTER] = 0;
		return 0;
	case IPC4_CHANNEL_CONFIG_STEREO:
		set = CH(LEFT) | CH(RIGHT);
		channels = 2;
		break;
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		set = CH(LEFT) | CH(CENTER) | CH(RIGHT) | CH(LEFT_SURROUND) |
		      CH(RIGHT_SURROUND) | CH(LFE);
		channels = 6;
		break;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		set = CH_ALL;
		channels = 8;
		break;
	default:
		return -EINVAL;
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if (set & (1U << ch)) {
			slot[ch] = get_channel_location(map, ch);
		}
	}

	if (out_cfg == IPC4_CHANNEL_CONFIG_5_POINT_1 &&
	    slot[CHANNEL_LEFT_SURROUND] == CHANNEL_INVALID &&
	    slot[CHANNEL_RIGHT_SURROUND] == CHANNEL_INVALID) {
		slot[CHANNEL_LEFT_SURROUND] = get_channel_location(map, CHANNEL_LEFT_SIDE);
		slot[CHANNEL_RIGHT_SURROUND] = get_channel_location(map, CHANNEL_RIGHT_SIDE);
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if ((set & (1U << ch)) && slot[ch] >= channels) {
			return -EINVAL;
		}
	}

	return 0;
}

/* Add in_slot * coef to the output slot; zero coefficients add nothing */
static void udm_add(struct up_down_mixer_matrix *m, uint8_t out_slot, uint8_t in_slot,
		    int32_t coef)
{
	struct up_down_mixer_row *row = &m->rows[out_slot];

	if (!coef) {
		return;
	}

	assert(row->num_terms < UP_DOWN_MIXER_MAX_CHANNELS);
	row->in_slot[row->num_terms] = in_slot;
	row->coef[row->num_terms] = coef;
	row->num_terms++;
}

static const int32_t *udm_default_stereo(enum ipc4_channel_config in_cfg)
{
	switch (in_cfg) {
	case IPC4_CHANNEL_CONFIG_2_POINT_1:
		return udm_stereo_2_1;
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
	case IPC4_CHANNEL_CONFIG_QUATRO:
		return udm_stereo_3ch;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return udm_stereo_7_1;
	default:
		return udm_stereo_4ch;
	}
}

static const int32_t *udm_default_mono(enum ipc4_channel_config in_cfg)
{
	switch (in_cfg) {
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
		return udm_mono_3ch;
	case IPC4_CHANNEL_CONFIG_QUATRO:
		return udm_mono_quatro;
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		return udm_mono_4_0;
	case IPC4_CHANNEL_CONFIG_5_POINT_0:
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		return udm_mono_5ch;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return udm_mono_7_1;
	default:
		return udm_mono_2ch;
	}
}

/*
 * Stereo output. Mono is copied to both channels, stereo and dual mono are
 * copied. Otherwise each output is the weighted sum of its side channels and
 * of the centre channels (C, LFE and the 4.0 Cs), which go to both outputs
 * with the same weight.
 */
static void udm_build_stereo(struct up_down_mixer_matrix *m, const struct udm_config *in,
			     const uint8_t *in_slot, const uint8_t *out_slot,
			     const int32_t *coefs)
{
	const uint8_t left = out_slot[CHANNEL_LEFT];
	const uint8_t right = out_slot[CHANNEL_RIGHT];
	const int32_t *w;
	int ch;

	switch (in->cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		udm_add(m, left, in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		udm_add(m, right, in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		return;
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
	case IPC4_CHANNEL_CONFIG_STEREO:
		udm_add(m, left, in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		udm_add(m, right, in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		return;
	default:
		break;
	}

	w = coefs ? coefs : udm_default_stereo(in->cfg);

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if (!(in->set & (1U << ch))) {
			continue;
		}

		switch (ch) {
		case CHANNEL_LEFT:
		case CHANNEL_LEFT_SIDE:
			udm_add(m, left, in_slot[ch], w[ch]);
			break;
		case CHANNEL_RIGHT:
		case CHANNEL_RIGHT_SURROUND:
		case CHANNEL_RIGHT_SIDE:
			udm_add(m, right, in_slot[ch], w[ch]);
			break;
		case CHANNEL_LEFT_SURROUND:
			/* the 4.0 centre surround goes to both outputs */
			udm_add(m, left, in_slot[ch], w[ch]);
			if (in->cfg == IPC4_CHANNEL_CONFIG_4_POINT_0) {
				udm_add(m, right, in_slot[ch], w[ch]);
			}
			break;
		default:
			/* centre and LFE */
			udm_add(m, left, in_slot[ch], w[ch]);
			udm_add(m, right, in_slot[ch], w[ch]);
			break;
		}
	}
}

/* Mono output: mono is copied, otherwise the weighted sum of all channels */
static void udm_build_mono(struct up_down_mixer_matrix *m, const struct udm_config *in,
			   const uint8_t *in_slot, const uint8_t *out_slot,
			   const int32_t *coefs)
{
	const uint8_t mono = out_slot[CHANNEL_CENTER];
	const int32_t *w;
	int ch;

	if (in->cfg == IPC4_CHANNEL_CONFIG_MONO) {
		udm_add(m, mono, in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		return;
	}

	w = coefs ? coefs : udm_default_mono(in->cfg);

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if (in->set & (1U << ch)) {
			udm_add(m, mono, in_slot[ch], w[ch]);
		}
	}
}

/*
 * 5.1 and 7.1 outputs: the channels present in both configurations are
 * copied and the others are silent, except that mono goes to the front and
 * surround pairs, stereo and dual mono go to the front and surround pairs,
 * the 4.0 centre surround is split to the surround pair at -3 dB, and the
 * 7.1 surround and side pairs are mixed to the 5.1 surround pair at -6 dB each.
 */
static void udm_build_multichannel(struct up_down_mixer_matrix *m,
				   const struct udm_config *in, enum ipc4_channel_config out_cfg,
				   const uint8_t *in_slot, const uint8_t *out_slot)
{
	int ch;

	switch (in->cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		udm_add(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_CENTER],
			UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_CENTER],
			UDM_COEF_ONE);
		return;
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
	case IPC4_CHANNEL_CONFIG_STEREO:
		udm_add(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_RIGHT],
			UDM_COEF_ONE);
		return;
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		udm_add(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_CENTER], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_CENTER_SURROUND],
			UDM_COEF_0_707);
		udm_add(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_CENTER_SURROUND],
			UDM_COEF_0_707);
		return;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		if (out_cfg != IPC4_CHANNEL_CONFIG_5_POINT_1) {
			break;
		}

		udm_add(m, out_slot[CHANNEL_LEFT], in_slot[CHANNEL_LEFT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_CENTER], in_slot[CHANNEL_CENTER], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_RIGHT], in_slot[CHANNEL_RIGHT], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_LFE], in_slot[CHANNEL_LFE], UDM_COEF_ONE);
		udm_add(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_LEFT_SURROUND],
			UDM_COEF_HALF);
		udm_add(m, out_slot[CHANNEL_LEFT_SURROUND], in_slot[CHANNEL_LEFT_SIDE],
			UDM_COEF_HALF);
		udm_add(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_RIGHT_SURROUND],
			UDM_COEF_HALF);
		udm_add(m, out_slot[CHANNEL_RIGHT_SURROUND], in_slot[CHANNEL_RIGHT_SIDE],
			UDM_COEF_HALF);
		return;
	default:
		break;
	}

	for (ch = 0; ch < UP_DOWN_MIXER_MAX_CHANNELS; ch++) {
		if (out_slot[ch] != UDM_NO_SLOT && in_slot[ch] != UDM_NO_SLOT) {
			udm_add(m, out_slot[ch], in_slot[ch], UDM_COEF_ONE);
		}
	}
}

/*
 * Integer samples only: 16-bit, 24-bit LSB-aligned in a 32-bit container, or
 * 32-bit. SOF handles the MSB and LSB integer types alike.
 */
static bool udm_input_format_supported(const struct ipc4_audio_format *fmt)
{
	switch (fmt->s_type) {
	case IPC4_TYPE_MSB_INTEGER:
	case IPC4_TYPE_LSB_INTEGER:
	case IPC4_TYPE_SIGNED_INTEGER:
		break;
	default:
		return false;
	}

	switch (fmt->depth) {
	case IPC4_DEPTH_16BIT:
		return fmt->valid_bit_depth == IPC4_DEPTH_16BIT;
	case IPC4_DEPTH_32BIT:
		return fmt->valid_bit_depth == IPC4_DEPTH_24BIT ||
		       fmt->valid_bit_depth == IPC4_DEPTH_32BIT;
	default:
		return false;
	}
}

int up_down_mixer_build_matrix(struct up_down_mixer_matrix *m,
			       const struct ipc4_audio_format *in_fmt,
			       enum ipc4_channel_config out_cfg, channel_map out_map,
			       const int32_t *coefs)
{
	const struct udm_config *in = udm_find_config(in_fmt->ch_cfg);
	uint8_t in_slot[UP_DOWN_MIXER_MAX_CHANNELS];
	uint8_t out_slot[UP_DOWN_MIXER_MAX_CHANNELS];
	int32_t side_coefs[UP_DOWN_MIXER_MAX_CHANNELS];
	uint32_t out_channels;
	int ret;
	int i;

	memset(m, 0, sizeof(*m));

	if (!in || in_fmt->channels_count != in->channels ||
	    !udm_input_format_supported(in_fmt) ||
	    in_fmt->interleaving_style != IPC4_CHANNELS_INTERLEAVED) {
		return -EINVAL;
	}

	switch (out_cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		out_channels = 1;
		break;
	case IPC4_CHANNEL_CONFIG_STEREO:
		out_channels = 2;
		break;
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		out_channels = 6;
		break;
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		out_channels = 8;
		break;
	default:
		return -EINVAL;
	}

	/* custom coefficients define the stereo and mono downmix only */
	if (coefs && out_channels > 2) {
		return -EINVAL;
	}

	ret = udm_in_slots(in, in_fmt->ch_map, in_slot);
	if (ret < 0) {
		return ret;
	}

	/*
	 * A side pair in the surround slots takes the default surround weights,
	 * but its custom weights are the side ones.
	 */
	if (ret && coefs) {
		memcpy(side_coefs, coefs, sizeof(side_coefs));
		side_coefs[CHANNEL_LEFT_SURROUND] = coefs[CHANNEL_LEFT_SIDE];
		side_coefs[CHANNEL_RIGHT_SURROUND] = coefs[CHANNEL_RIGHT_SIDE];
		coefs = side_coefs;
	}

	ret = udm_out_slots(out_cfg, out_map, out_slot);
	if (ret < 0) {
		return ret;
	}

	m->in_channels = in->channels;
	m->out_channels = out_channels;

	switch (out_cfg) {
	case IPC4_CHANNEL_CONFIG_MONO:
		udm_build_mono(m, in, in_slot, out_slot, coefs);
		break;
	case IPC4_CHANNEL_CONFIG_STEREO:
		udm_build_stereo(m, in, in_slot, out_slot, coefs);
		break;
	default:
		udm_build_multichannel(m, in, out_cfg, in_slot, out_slot);
		break;
	}

	/* 1.0 is not exact in Q1.31: a row with a single 1.0 term is a copy */
	for (i = 0; i < UP_DOWN_MIXER_MAX_CHANNELS; i++) {
		struct up_down_mixer_row *row = &m->rows[i];

		row->copy = row->num_terms == 1 && row->coef[0] == UDM_COEF_ONE;
	}

	return 0;
}

__cold static int up_down_mixer_free(struct processing_module *mod)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	if (cd) {
		mod_free(mod, cd);
	}

	return 0;
}

__cold static int up_down_mixer_init(struct processing_module *mod)
{
	const struct module_config *cfg = &mod->priv.cfg;
	const struct ipc4_up_down_mixer_module_cfg *init = cfg->init_data;
	const struct ipc4_audio_format *in_fmt = &cfg->base_cfg.audio_fmt;
	const size_t coefs_end = offsetof(struct ipc4_up_down_mixer_module_cfg, coefficients) +
				 sizeof(init->coefficients);
	const size_t map_end = offsetof(struct ipc4_up_down_mixer_module_cfg, channel_map) +
			       sizeof(init->channel_map);
	struct comp_dev *dev = mod->dev;
	struct up_down_mixer_data *cd;
	enum ipc4_channel_config out_cfg;
	const int32_t *coefs = NULL;
	channel_map out_map;
	size_t need;
	int ret;

	assert_can_be_cold();

	if (!init || cfg->size < offsetof(struct ipc4_up_down_mixer_module_cfg, coefficients)) {
		comp_err(dev, "invalid init data size %u", (uint32_t)cfg->size);
		return -EINVAL;
	}

	out_cfg = init->out_channel_config;

	switch (init->coefficients_select) {
	case DEFAULT_COEFFICIENTS:
		need = 0;
		break;
	case CUSTOM_COEFFICIENTS:
		need = coefs_end;
		coefs = init->coefficients;
		break;
	case DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP:
		need = map_end;
		break;
	case CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP:
		need = map_end;
		coefs = init->coefficients;
		break;
	default:
		comp_err(dev, "unsupported coefficient type %d", init->coefficients_select);
		return -EINVAL;
	}

	if (cfg->size < need) {
		comp_err(dev, "init data size %u, need %u", (uint32_t)cfg->size, (uint32_t)need);
		return -EINVAL;
	}

	out_map = need == map_end ? init->channel_map : create_channel_map(out_cfg);

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd) {
		return -ENOMEM;
	}

	ret = up_down_mixer_build_matrix(&cd->matrix, in_fmt, out_cfg, out_map, coefs);
	if (ret < 0) {
		comp_err(dev, "unsupported conversion: in cfg %d map %#x depth %u, out cfg %d map %#x, custom %d",
			 in_fmt->ch_cfg, in_fmt->ch_map, in_fmt->depth, out_cfg, out_map,
			 coefs ? 1 : 0);
		mod_free(mod, cd);
		return ret;
	}

	mod->priv.private = cd;

	cd->in_valid_bits = in_fmt->valid_bit_depth;
	cd->in_frame_bytes = cd->matrix.in_channels * (in_fmt->depth >> 3);
	cd->out_frame_bytes = cd->matrix.out_channels * sizeof(int32_t);

	/* the kernels produce Q1.31 for every input format */
	cd->out_fmt = *in_fmt;
	cd->out_fmt.depth = IPC4_DEPTH_32BIT;
	cd->out_fmt.valid_bit_depth = IPC4_DEPTH_32BIT;
	cd->out_fmt.channels_count = cd->matrix.out_channels;
	cd->out_fmt.ch_cfg = out_cfg;
	cd->out_fmt.ch_map = out_cfg == IPC4_CHANNEL_CONFIG_MONO ?
			     create_channel_map(IPC4_CHANNEL_CONFIG_MONO) : out_map;

	return 0;
}

/* Publish the input and output formats to the source and sink */
static int up_down_mixer_prepare(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct up_down_mixer_data *cd = module_get_private_data(mod);

	if (num_of_sources != 1 || num_of_sinks != 1) {
		comp_err(mod->dev, "need one source and one sink, got %d and %d",
			 num_of_sources, num_of_sinks);
		return -EINVAL;
	}

	ipc4_update_source_format(sources[0], &mod->priv.cfg.base_cfg.audio_fmt);
	ipc4_update_sink_format(sinks[0], &cd->out_fmt);

	return 0;
}

/* Run the kernel for the input sample format on contiguous frames */
static void mix(const struct up_down_mixer_data *cd, const void *in, void *out,
		uint32_t frames)
{
	switch (cd->in_valid_bits) {
	case IPC4_DEPTH_16BIT:
		up_down_mixer_mix_s16(&cd->matrix, in, out, frames);
		break;
	case IPC4_DEPTH_24BIT:
		up_down_mixer_mix_s24(&cd->matrix, in, out, frames);
		break;
	default:
		up_down_mixer_mix_s32(&cd->matrix, in, out, frames);
		break;
	}
}

/*
 * Mix frames from the read position of the input circular buffer to the
 * write position of the output circular buffer. The mix kernels work on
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
	const size_t in_frame_bytes = cd->in_frame_bytes;
	const size_t out_frame_bytes = cd->out_frame_bytes;
	const uint8_t *x, *x_start, *x_end;
	uint8_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	uint32_t frames, remaining, n;
	int ret;
	int ret2;

	comp_dbg(mod->dev, "entry");

	frames = MIN(source_get_data_available(source) / in_frame_bytes,
		     sink_get_free_size(sink) / out_frame_bytes);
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
			comp_err(mod->dev, "a frame straddles the buffer wrap point");
			frames -= remaining;
			ret = -EINVAL;
			break;
		}

		mix(cd, x, y, n);
		x = source_cir_buf_wrap(x + n * in_frame_bytes, x_start, x_end);
		y = cir_buf_wrap(y + n * out_frame_bytes, y_start, y_end);
	}

	ret2 = release_source_and_commit_sink(source, frames * in_frame_bytes,
					      sink, frames * out_frame_bytes);

	return ret ? ret : ret2;
}

static const struct module_interface up_down_mixer_interface = {
	.init = up_down_mixer_init,
	.prepare = up_down_mixer_prepare,
	.process = up_down_mixer_process,
	.free = up_down_mixer_free
};

DECLARE_MODULE_ADAPTER(up_down_mixer_interface, up_down_mixer_uuid, up_down_mixer_comp_tr);
SOF_MODULE_INIT(up_down_mixer, sys_comp_module_up_down_mixer_interface_init);
