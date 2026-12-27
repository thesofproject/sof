// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2024 Intel Corporation.
//
// Author: Ievgen Ganakov <ievgen.ganakov@intel.com>

#include <sof/lib/cold.h>
#include <zephyr/logging/log.h>
#include <ipc4/base-config.h>
#include <sof/audio/component.h>
#include <sof/lib/dai.h>
#include <module/module/base.h>
#include <sof/tlv.h>
#include <ipc4/dmic.h>
#include "copier.h"
#include "copier_gain.h"

LOG_MODULE_DECLARE(copier, CONFIG_SOF_LOG_LEVEL);

/**
 * \brief Minimum DMIC gateway blob size, in dwords, holding the global config.
 *
 * The gateway blob length is host-controlled and expressed in dwords. The DMIC
 * fade/silence parameters live in the global config part of the blob, so a blob
 * shorter than this cannot be dereferenced for them.
 */
#define DMIC_GLOBAL_CFG_MIN_BLOB_WORDS \
       ((offsetof(struct dmic_config_data, dmic_blob) + \
         offsetof(struct dmic_config_blob, global_cfg) + \
         sizeof(union dmic_global_cfg)) / sizeof(uint32_t))

__cold int copier_gain_set_params(struct comp_dev *dev, struct copier_gain_params *gain_params,
				  uint32_t fade_period, enum sof_ipc_dai_type dai_type)
{
	struct processing_module *mod = comp_mod(dev);
	struct copier_data *cd = module_get_private_data(mod);
	struct ipc4_base_module_cfg *ipc4_cfg = &cd->config.base;
	uint32_t sampling_freq = ipc4_cfg->audio_fmt.sampling_frequency;
	uint32_t frames = sampling_freq / dev->pipeline->period;
	int ret;

	assert_can_be_cold();

	/* Set basic gain parameters */
	copier_gain_set_basic_params(dev, gain_params, ipc4_cfg);

	switch (dai_type) {
	case SOF_DAI_INTEL_DMIC:
		{
			struct dmic_config_data *dmic_cfg;
			union dmic_global_cfg *dmic_glb_cfg;

			if (cd->config.gtw_cfg.config_length < DMIC_GLOBAL_CFG_MIN_BLOB_WORDS) {
				LOG_ERR_COMP(dev, "DMIC gateway blob too short: %u dwords",
					 cd->config.gtw_cfg.config_length);
				return -EINVAL;
			}

			dmic_cfg = (void *)cd->config.gtw_cfg.config_data;
			dmic_glb_cfg = &dmic_cfg->dmic_blob.global_cfg;

			/* Get fade period from DMIC blob */
			fade_period = dmic_glb_cfg->ext_global_cfg.fade_in_period;
			/* Convert and assign silence and fade length values */
			gain_params->silence_sg_length =
				frames * dmic_glb_cfg->ext_global_cfg.silence_period;
			gain_params->fade_sg_length = frames * fade_period;
		}
		break;
	default:
		LOG_INF_COMP(dev, "Apply default fade period for dai type %d", dai_type);
		break;
	}

	/* Set fade parameters */
	ret = copier_gain_set_fade_params(dev, gain_params, ipc4_cfg, fade_period, frames);
	if (ret)
		LOG_ERR_COMP(dev, "Failed to set fade params");

	return ret;
}

int copier_gain_input(struct comp_dev *dev, struct comp_buffer *buff,
		      struct copier_gain_params *gain_params,
		      enum copier_gain_envelope_dir dir, uint32_t stream_bytes)
{
	enum sof_ipc_frame frame_fmt = audio_stream_get_frm_fmt(&buff->stream);
	uint32_t frames = stream_bytes / audio_stream_frame_bytes(&buff->stream);
	enum copier_gain_state state;

	if (!gain_params)
		return -EINVAL;

	state = copier_gain_eval_state(gain_params);

	LOG_DBG_COMP(dev, "copier selected gain state %d", state);

	switch (frame_fmt) {
	case SOF_IPC_FRAME_S16_LE:
		return copier_gain_input16(buff, state, dir, gain_params, frames);
	case SOF_IPC_FRAME_S32_LE:
		return copier_gain_input32(buff, state, dir, gain_params, frames);
	default:
		LOG_ERR_COMP(dev, "unsupported frame format %d for copier gain", frame_fmt);
		return -EINVAL;
	}
}

enum copier_gain_state copier_gain_eval_state(struct copier_gain_params *gain_params)
{
	enum copier_gain_state state = STATIC_GAIN;

	if (gain_params->silence_sg_count < gain_params->silence_sg_length)
		state = MUTE;
	else if ((gain_params->fade_in_sg_count < gain_params->fade_sg_length) &&
		 (gain_params->fade_sg_length != 0))
		state = TRANS_GAIN;

	return state;
}

__cold int copier_gain_dma_control(union ipc4_connector_node_id node, const char *config_data,
				   size_t config_size, enum sof_ipc_dai_type dai_type)
{
	struct sof_tlv *tlv = (struct sof_tlv *)config_data;
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *icd;
	struct comp_dev *dev;
	sys_dnode_t *clist;
	int ret;

	assert_can_be_cold();

	SYS_DLIST_FOR_EACH_NODE(&ipc->comp_list, clist) {
		struct gain_dma_control_data *gain_data = NULL;
		void *tlv_val = NULL;

		icd = container_of(clist, struct ipc_comp_dev, list);

		if (!icd || icd->type != COMP_TYPE_COMPONENT)
			continue;

		dev = icd->cd;

		if (!dev || dev->ipc_config.type != SOF_COMP_DAI)
			continue;

		struct processing_module *mod = comp_mod(dev);
		struct copier_data *cd = module_get_private_data(mod);

		switch (dai_type) {
		case SOF_DAI_INTEL_DMIC:
			if (cd->dd[0]->dai->index != node.f.v_index)
				continue;

			if (!config_size) {
				LOG_ERR_COMP(dev, "Config length for DMIC couldn't be zero");
				return -EINVAL;
			}

			/* Gain coefficients for DMIC */
			tlv_val = tlv_value_ptr_get(tlv, DMIC_SET_GAIN_COEFFICIENTS);
			if (!tlv_val) {
				LOG_ERR_COMP(dev, "No gain coefficients in DMA_CONTROL ipc");
				return -EINVAL;
			}
			gain_data = tlv_val;
			break;
		default:
			LOG_WRN_COMP(dev, "Gain DMA control: no dai type=%d found", dai_type);
			break;
		}

		struct ipc4_copier_module_cfg *copier_cfg = cd->dd[0]->dai_spec_config;
		const uint32_t channels = copier_cfg->base.audio_fmt.channels_count;

		ret = copier_set_gain(dev, cd->dd[0]->gain_data, gain_data, channels);
		if (ret)
			LOG_ERR_COMP(dev, "Gain DMA control: failed to set gain");
		return ret;
	}

	return -ENODEV;
}

__cold int copier_set_gain(struct comp_dev *dev, struct copier_gain_params *gain_params,
			   struct gain_dma_control_data *gain_data, uint32_t channels)
{
	uint16_t static_gain[MAX_GAIN_COEFFS_CNT];
	int ret;

	assert_can_be_cold();

	if (!gain_data) {
		LOG_ERR_COMP(dev, "Gain data is NULL");
		return -EINVAL;
	}

	if (channels == 0 || channels > MAX_GAIN_COEFFS_CNT) {
		LOG_ERR_COMP(dev, "invalid channels count %u", channels);
		return -EINVAL;
	}

	/* Set gain coefficients */
	LOG_INF_COMP(dev, "Update gain coefficients from DMA_CONTROL ipc");

	size_t gain_coef_size = channels * sizeof(uint16_t);

	ret = memcpy_s(static_gain, sizeof(static_gain), gain_data->gain_coeffs,
		       gain_coef_size);
	if (ret) {
		LOG_ERR_COMP(dev, "memcpy_s failed with error %d", ret);
		return ret;
	}

	for (int i = channels; i < MAX_GAIN_COEFFS_CNT; i++)
		static_gain[i] = static_gain[i % channels];

	ret = memcpy_s(gain_params->gain_coeffs, sizeof(static_gain),
		       static_gain, sizeof(static_gain));
	if (ret) {
		LOG_ERR_COMP(dev, "memcpy_s failed with error %d", ret);
		return ret;
	}

	gain_params->unity_gain = copier_is_unity_gain(gain_params);

	return 0;
}
