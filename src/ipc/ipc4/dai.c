// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
// Author: Rander Wang <rander.wang@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/ipc-config.h>
#include <sof/common.h>
#include <rtos/alloc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/mutex.h>
#include <sof/lib/dai.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/notifier.h>
#include <rtos/sof.h>
#include <sof/lib/cycle.h>
#include <ipc4/gateway.h>
#include <ipc/header.h>
#include <ipc4/alh.h>
#include <ipc4/ssp.h>
#include <ipc4/fw_reg.h>
#include <ipc/dai.h>
#include <ipc/dai-imx.h>
#include <sof/tlv.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sof/audio/module_adapter/module/generic.h>
#ifdef CONFIG_UAOL_INTEL_ADSP
#include <sof/audio/intel_uaol.h>
#endif

#include "../audio/copier/copier.h"
#include "../audio/copier/dai_copier.h"
#include <zephyr/sys/__assert.h>

LOG_MODULE_DECLARE(ipc_user, CONFIG_SOF_LOG_LEVEL);

static APP_SYSUSER_BSS SYS_MUTEX_DEFINE(llp_reading_slots_lock);

void dai_set_link_hda_config(uint16_t *link_config,
			     struct ipc_config_dai *common_config,
			     const void *spec_config)
{
#if CONFIG_ACE_VERSION_2_0_OR_LATER
	const struct ipc4_audio_format *gtw_fmt = common_config->gtw_fmt;
	union hdalink_cfg link_cfg;

	switch (common_config->type) {
	case SOF_DAI_INTEL_SSP:
		link_cfg.full = 0;
		link_cfg.part.dir = common_config->direction;
		link_cfg.part.stream = common_config->host_dma_config[0]->stream_id;
		break;
	case SOF_DAI_INTEL_DMIC:
		link_cfg.full = 0;
		if (gtw_fmt->depth == IPC4_DEPTH_16BIT) {
			/* 16bit dmic packs two 16bit samples into single 32bit word
			 * fw needs to adjust channel count to match final sample
			 * group size
			 */
			link_cfg.part.hchan = (gtw_fmt->channels_count - 1) / 2;
		} else {
			link_cfg.part.hchan = gtw_fmt->channels_count - 1;
		}
		link_cfg.part.stream = common_config->host_dma_config[0]->stream_id;
		break;
	case SOF_DAI_INTEL_UAOL:
		link_cfg.full = 0;
		link_cfg.part.hchan = gtw_fmt->channels_count - 1;
		/* UAOLxPCMSyCM has no direction bit, the stream selects it */
		link_cfg.part.stream = common_config->host_dma_config[0]->stream_id;
		break;
	default:
		/* other types of DAIs not need link_config */
		return;
	}
	*link_config = link_cfg.full;
#endif /* CONFIG_ACE_VERSION_2_0_OR_LATER */
}

#ifdef CONFIG_UAOL_INTEL_ADSP
/* Link config of the UAOL feedback stream: a single 3-byte sample per packet */
uint16_t dai_uaol_feedback_link_config(const struct ipc_config_dai *common_config)
{
	union hdalink_cfg link_cfg = { .full = 0 };
	const struct ipc_dma_config *fb_dma = common_config->host_dma_config[1];

	if (common_config->direction != SOF_IPC_STREAM_PLAYBACK || !fb_dma ||
	    !fb_dma->pre_allocated_by_host)
		return 0;

	link_cfg.part.stream = fb_dma->stream_id;

	return link_cfg.full;
}
#endif

int dai_config_dma_channel(struct dai_data *dd, struct comp_dev *dev, const void *spec_config)
{
	const struct ipc4_copier_module_cfg *copier_cfg = spec_config;
	struct ipc_config_dai *dai = &dd->ipc_config;
	int channel;

	switch (dai->type) {
	case SOF_DAI_IMX_SAI:
	case SOF_DAI_IMX_ESAI:
	case SOF_DAI_IMX_MICFIL:
		channel = dai_get_handshake(dd->dai, dev->direction,
					    dd->stream_id) & GENMASK(7, 0);
		break;
	case SOF_DAI_INTEL_SSP:
		__fallthrough;
	case SOF_DAI_INTEL_DMIC:
		channel = 0;
#if CONFIG_ACE_VERSION_2_0_OR_LATER
		if (dai->host_dma_config[0]->pre_allocated_by_host)
			channel = dai->host_dma_config[0]->dma_channel_id;
#endif
		break;
	case SOF_DAI_INTEL_HDA:
#if CONFIG_ACE_VERSION_2_0_OR_LATER
		if (copier_cfg->gtw_cfg.node_id.f.dma_type == ipc4_alh_link_output_class ||
		    copier_cfg->gtw_cfg.node_id.f.dma_type == ipc4_alh_link_input_class) {
			struct processing_module *mod = comp_mod(dev);
			struct copier_data *cd = module_get_private_data(mod);

			channel = SOF_DMA_CHAN_INVALID;
			const struct sof_alh_configuration_blob *alh_blob =
							(void *)cd->config.gtw_cfg.config_data;

			for (int i = 0; i < alh_blob->alh_cfg.count; i++) {
				if (dai->host_dma_config[i]->stream_id == dai->dai_index) {
					channel = dai->host_dma_config[i]->dma_channel_id;
					break;
				}
			}
			break;
		}
#endif /* CONFIG_ACE_VERSION_2_0_OR_LATER */
		channel = copier_cfg->gtw_cfg.node_id.f.v_index;
		break;
	case SOF_DAI_INTEL_ALH:
		/* As with HDA, the DMA channel is assigned in runtime,
		 * not during topology parsing.
		 */
		channel = 0;
		break;
#if CONFIG_ACE_VERSION_2_0_OR_LATER
	case SOF_DAI_INTEL_UAOL:
		channel = 0;
		if (dai->host_dma_config[0]->pre_allocated_by_host)
			channel = dai->host_dma_config[0]->dma_channel_id;
		break;
#endif
	default:
		/* other types of DAIs not handled for now */
		LOG_ERR_COMP(dev, "Unknown dai type %d", dai->type);
		channel = SOF_DMA_CHAN_INVALID;
		break;
	}

	return channel;
}

int ipc_dai_data_config(struct dai_data *dd, struct comp_dev *dev)
{
	struct ipc_config_dai *dai = &dd->ipc_config;
	struct ipc4_copier_module_cfg *copier_cfg = dd->dai_spec_config;
	struct dai *dai_p = dd->dai;

	if (!dai) {
		LOG_ERR_COMP(dev, "no dai!\n");
		return -EINVAL;
	}

	LOG_DBG_COMP(dev, "dai_data_config() dai type = %d index = %d dd %p",
		 dai->type, dai->dai_index, dd);

	/* cannot configure DAI while active */
	if (dev->state == COMP_STATE_ACTIVE) {
		LOG_INF_COMP(dev, "Component is in active state.");
		return 0;
	}

	switch (dai->type) {
	case SOF_DAI_INTEL_SSP:
		/* set dma burst elems to slot number */
		dd->config.burst_elems = copier_cfg->base.audio_fmt.channels_count;
		break;
	case SOF_DAI_INTEL_DMIC:
		/* Depth is passed by DMIC driver that retrieves it from blob */
		dd->config.burst_elems = dai_get_fifo_depth(dd->dai, dai->direction);
		LOG_DBG_COMP(dev, "dai_data_config() burst_elems = %d", dd->config.burst_elems);
		break;
	case SOF_DAI_INTEL_HDA:
		break;
	case SOF_DAI_INTEL_ALH:
		dd->stream_id = dai_get_stream_id(dai_p, dai->direction);
		/* SDW HW FIFO always requires 32bit MSB aligned sample data for
		 * all formats, such as 8/16/24/32 bits.
		 */
		dev->ipc_config.frame_fmt = SOF_IPC_FRAME_S32_LE;

		dd->config.burst_elems = dai_get_fifo_depth(dd->dai, dai->direction);

		LOG_DBG_COMP(dev, "dai_data_config() SOF_DAI_INTEL_ALH dev->ipc_config.frame_fmt: %d, stream_id: %d",
			 dev->ipc_config.frame_fmt, dd->stream_id);

		break;
#ifdef CONFIG_UAOL_INTEL_ADSP
	case SOF_DAI_INTEL_UAOL: {
		int ret = dai_get_uaol_stream_id(dd->dai, &dd->uaol.link_id,
						 &dd->uaol.stream_id);

		if (ret < 0) {
			LOG_ERR_COMP(dev, "Failed to get UAOL stream id: %d", ret);
			return ret;
		}
		break;
	}
#endif
	case SOF_DAI_IMX_SAI:
	case SOF_DAI_IMX_ESAI:
	case SOF_DAI_IMX_MICFIL:
		dd->config.burst_elems = dai_get_fifo_depth(dd->dai, dai->direction);
		break;
	default:
		/* other types of DAIs not handled for now */
		LOG_WRN_COMP(dev, "Unknown dai type %d", dai->type);
		return -EINVAL;
	}

	dai->dma_buffer_size = copier_cfg->gtw_cfg.dma_buffer_size;

	/* some DAIs may not need extra config */
	return 0;
}

/* dai config is not sent by ipc message */
int ipc_comp_dai_config(struct ipc *ipc, struct ipc_config_dai *common_config,
			void *spec_config)
{
	return 0;
}

void dai_dma_release(struct dai_data *dd, struct comp_dev *dev)
{
	int ret;

	/* cannot configure DAI while active */
	if (dev->state == COMP_STATE_ACTIVE) {
		LOG_INF_COMP(dev, "Component is in active state. Ignore resetting");
		return;
	}

	/* put the allocated DMA channel first */
	if (dd->chan_index >= 0) {
		struct ipc4_llp_reading_slot slot;

		if (dd->slot_info.node_id) {
			/* reset llp position to 0 in memory window for reset state. */
			memset_s(&slot, sizeof(slot), 0, sizeof(slot));
			slot.node_id = dd->slot_info.node_id;

			ret = sys_mutex_lock(&llp_reading_slots_lock, K_FOREVER);
			__ASSERT_NO_MSG(!ret);
			mailbox_sw_regs_write(dd->slot_info.reg_offset, &slot, sizeof(slot));
			ret = sys_mutex_unlock(&llp_reading_slots_lock);
			__ASSERT_NO_MSG(!ret);
		}

		/* The stop sequnece of host driver is first pause and then reset
		 * dma is released for reset state and need to change dma state from
		 * pause to stop.
		 * TODO: refine power management when stream is paused
		 */
		/* if reset is after pause dma has already been stopped */
		sof_dma_stop(dd->dma, dd->chan_index);

		sof_dma_release_channel(dd->dma, dd->chan_index);
		dd->chan_index = -EINVAL;
	}

#ifdef CONFIG_UAOL_INTEL_ADSP
	/* also stop and release the UAOL feedback DMA channel */
	if (dd->uaol.fb_chan_idx >= 0) {
		sof_dma_stop(dd->uaol.fb_dma, dd->uaol.fb_chan_idx);
		sof_dma_release_channel(dd->uaol.fb_dma, dd->uaol.fb_chan_idx);
		dd->uaol.fb_chan_idx = -EINVAL;
	}
#endif
}

void dai_release_llp_slot(struct dai_data *dd)
{
	struct ipc4_llp_reading_slot slot;
	int ret;

	if (!dd->slot_info.node_id)
		return;

	memset_s(&slot, sizeof(slot), 0, sizeof(slot));

	/* clear node id for released llp slot */
	ret = sys_mutex_lock(&llp_reading_slots_lock, K_FOREVER);
	__ASSERT_NO_MSG(!ret);
	mailbox_sw_regs_write(dd->slot_info.reg_offset, &slot, sizeof(slot));
	ret = sys_mutex_unlock(&llp_reading_slots_lock);
	__ASSERT_NO_MSG(!ret);

	dd->slot_info.reg_offset = 0;
	dd->slot_info.node_id = 0;
}

static int dai_get_unused_llp_slot(struct comp_dev *dev,
				   union ipc4_connector_node_id *node)
{
	struct ipc4_llp_reading_slot slot;
	uint32_t max_slot;
	uint32_t offset;
	int ret;
	int i;

	/* sdw with multiple gateways uses sndw_reading_slots */
	if (node->f.dma_type == ipc4_alh_link_output_class && is_multi_gateway(*node)) {
		offset = SRAM_REG_LLP_SNDW_READING_SLOTS;
		max_slot = IPC4_MAX_LLP_SNDW_READING_SLOTS - 1;
	} else {
		offset = SRAM_REG_LLP_GPDMA_READING_SLOTS;
		max_slot = IPC4_MAX_LLP_GPDMA_READING_SLOTS;
	}

	ret = sys_mutex_lock(&llp_reading_slots_lock, K_FOREVER);
	__ASSERT_NO_MSG(!ret);

	/* find unused llp slot offset with node_id of zero */
	for (i = 0; i < max_slot; i++, offset += sizeof(slot)) {
		uint32_t node_id;

		node_id = mailbox_sw_reg_read(offset);
		if (!node_id)
			break;
	}

	if (i >= max_slot) {
		LOG_ERR_COMP(dev, "can't find free slot");
		ret = sys_mutex_unlock(&llp_reading_slots_lock);
		__ASSERT_NO_MSG(!ret);
		return -EINVAL;
	}

	memset_s(&slot, sizeof(slot), 0, sizeof(slot));
	slot.node_id = node->dw & IPC4_NODE_ID_MASK;
	mailbox_sw_regs_write(offset, &slot, sizeof(slot));

	ret = sys_mutex_unlock(&llp_reading_slots_lock);
	__ASSERT_NO_MSG(!ret);

	return offset;
}

static int dai_init_llp_info(struct dai_data *dd, struct comp_dev *dev)
{
	struct ipc4_copier_module_cfg *copier_cfg;
	union ipc4_connector_node_id node;
	int ret;

	copier_cfg = dd->dai_spec_config;
	node = copier_cfg->gtw_cfg.node_id;

	/* HDA doesn't use llp slot */
	if (dd->ipc_config.type == SOF_DAI_INTEL_HDA)
		return 0;

	/* don't support more gateway like EVAD */
	if (node.f.dma_type >= ipc4_max_connector_node_id_type) {
		LOG_ERR_COMP(dev, "unsupported gateway %d", (int)node.f.dma_type);
		return -EINVAL;
	}

	ret = dai_get_unused_llp_slot(dev, &node);
	if (ret < 0)
		return ret;

	dd->slot_info.node_id = node.dw & IPC4_NODE_ID_MASK;
	dd->slot_info.reg_offset = ret;

	return 0;
}

__cold int dai_config(struct dai_data *dd, struct comp_dev *dev,
		      struct ipc_config_dai *common_config, const void *spec_config)
{
	const struct ipc4_copier_module_cfg *copier_cfg = spec_config;
	int size;
	int ret;

	assert_can_be_cold();

	/* ignore if message not for this DAI id/type */
	if (dd->ipc_config.dai_index != common_config->dai_index ||
	    dd->ipc_config.type != common_config->type)
		return 0;

	LOG_INF_COMP(dev, "dai type = %d index = %d dd %p",
		  common_config->type, common_config->dai_index, dd);

	/* cannot configure DAI while active */
	if (dev->state == COMP_STATE_ACTIVE) {
		LOG_INF_COMP(dev, "Component is in active state. Ignore config");
		return 0;
	}

	if (dd->chan_index >= 0) {
		LOG_INF_COMP(dev, "Configured. dma channel index %d, ignore...",
			  dd->chan_index);
		return 0;
	}

#if CONFIG_COMP_DAI_GROUP
	if (common_config->group_id) {
		ret = dai_assign_group(dd, dev, common_config->group_id);

		if (ret)
			return ret;
	}
#endif
	/* do nothing for asking for channel free, for compatibility. */
	if (dai_config_dma_channel(dd, dev, spec_config) == SOF_DMA_CHAN_INVALID)
		return 0;

	dd->dai_dev = dev;

	/* allocated dai_config if not yet */
	if (!dd->dai_spec_config) {
		size = sizeof(*copier_cfg);
		dd->dai_spec_config = sof_heap_alloc(dd->alloc_ctx.heap, SOF_MEM_FLAG_USER, size, 0);
		if (!dd->dai_spec_config) {
			LOG_ERR_COMP(dev, "No memory for size %d", size);
			return -ENOMEM;
		}

		memset(dd->dai_spec_config, 0, size);

		ret = memcpy_s(dd->dai_spec_config, size, copier_cfg, size);
		if (ret < 0) {
			sof_heap_free(dd->alloc_ctx.heap, dd->dai_spec_config);
			dd->dai_spec_config = NULL;
			return -EINVAL;
		}
	}

	ret = dai_init_llp_info(dd, dev);
	if (ret < 0)
		return ret;

#if CONFIG_IMX
	/* pass the DAI config TLV; dai_spec_config must stay the copier cfg */
	switch (common_config->type) {
	case SOF_DAI_IMX_SAI:
	case SOF_DAI_IMX_ESAI:
	case SOF_DAI_IMX_MICFIL: {
		uint32_t total = copier_cfg->gtw_cfg.config_length << 2;
		uint32_t prefix = sizeof(struct sof_ipc4_gtw_attributes);
		void *dai_cfg = NULL;
		uint32_t dai_cfg_len = 0;

		if (total > prefix &&
		    tlv_value_get_checked((const uint8_t *)copier_cfg->gtw_cfg.config_data +
						  prefix,
					  total - prefix, GTW_IMX_DAI_CONFIG_ID,
					  &dai_cfg, &dai_cfg_len) == -EINVAL) {
			LOG_ERR_COMP(dev, "malformed i.MX DAI config TLV (dai type %d)",
				     common_config->type);
			return -EINVAL;
		}

		if (!dai_cfg || dai_cfg_len < sizeof(struct sof_ipc_dai_config)) {
			LOG_ERR_COMP(dev, "missing i.MX DAI config TLV (dai type %d)",
				     common_config->type);
			return -EINVAL;
		}

		return dai_set_config(dd->dai, common_config, dai_cfg, dai_cfg_len);
	}
	default:
		break;
	}
#endif

	/* gtw_cfg.config_length is in words */
	size = copier_cfg->gtw_cfg.config_length << 2;

	return dai_set_config(dd->dai, common_config,
			      copier_cfg->gtw_cfg.config_data, size);
}

int dai_common_position(struct dai_data *dd, struct comp_dev *dev,
			struct sof_ipc_stream_posn *posn)
{
	struct dma_status status;
	int ret;

	/* total processed bytes count */
	posn->dai_posn = dd->total_data_processed;

	dd->wallclock = sof_cycle_get_64();
	posn->wallclock = dd->wallclock;

	ret = sof_dma_get_status(dd->dma, dd->chan_index, &status);
	if (ret < 0)
		return ret;

	posn->comp_posn = status.total_copied;

	return 0;
}

int dai_position(struct comp_dev *dev, struct sof_ipc_stream_posn *posn)
{
	struct dai_data *dd = comp_get_drvdata(dev);

	return dai_common_position(dd, dev, posn);
}

void dai_dma_position_update(struct dai_data *dd, struct comp_dev *dev)
{
	struct ipc4_llp_reading_slot slot;
	struct dma_status status;
	int ret;

	if (!dd->slot_info.node_id)
		return;

	ret = sof_dma_get_status(dd->dma, dd->chan_index, &status);
	if (ret < 0)
		return;

	dd->wallclock = sof_cycle_get_64();

	slot.node_id = dd->slot_info.node_id;
	slot.reading.llp_l = (uint32_t)status.total_copied;
	slot.reading.llp_u = (uint32_t)(status.total_copied >> 32);
	slot.reading.wclk_l = (uint32_t)dd->wallclock;
	slot.reading.wclk_u = (uint32_t)(dd->wallclock >> 32);

	mailbox_sw_regs_write(dd->slot_info.reg_offset, &slot, sizeof(slot));
}
