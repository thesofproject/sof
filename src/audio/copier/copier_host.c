// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright 2023 Intel Corporation. All rights reserved.
//
// Author: Baofeng Tian <baofeng.tian@intel.com>

#include <rtos/alloc.h>
#include <sof/lib/cold.h>
#include <sof/tlv.h>
#include <zephyr/logging/log.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/lib/mailbox.h>
#include <ipc4/gateway.h>
#include <ipc4/fw_reg.h>
#include <ipc4/notification.h>
#include "copier.h"
#include "host_copier.h"

#include <stddef.h>

LOG_MODULE_DECLARE(copier, CONFIG_SOF_LOG_LEVEL);

#if CONFIG_HOST_DMA_STREAM_SYNCHRONIZATION

/* NOTE: The code that modifies and checks the contents of the list can be executed on different
 * cores. But since adding and removing modules is done exclusively via IPC, and we never add or
 * remove more than one module, these functions do not require synchronization.
 */
struct fpi_sync_group {
	uint32_t id;
	uint32_t period;
	uint32_t ref_count;
	sys_dnode_t item;
};

static APP_SYSUSER_DATA sys_dlist_t group_list_head = SYS_DLIST_STATIC_INIT(&group_list_head);

__cold static struct fpi_sync_group *find_group_by_id(uint32_t id)
{
	sys_dnode_t *item;

	assert_can_be_cold();

	SYS_DLIST_FOR_EACH_NODE(&group_list_head, item) {
		struct fpi_sync_group *group = CONTAINER_OF(item, struct fpi_sync_group, item);

		if (group->id == id)
			return group;
	}

	return NULL;
}

__cold static int add_to_fpi_sync_group(struct comp_dev *parent_dev,
					struct host_data *hd,
					struct ipc4_copier_sync_group *sync_group)
{
	struct fpi_sync_group *group = find_group_by_id(sync_group->group_id);

	assert_can_be_cold();

	if (group) {
		if (group->period != sync_group->fpi_update_period_usec) {
			LOG_ERR_COMP(parent_dev, "incorrect period %u for group %u (currently %u)",
				 group->id, group->period, sync_group->fpi_update_period_usec);
			return -EINVAL;
		}

		group->ref_count++;
	} else {
		/* The group is shared by every gateway that joins it, so it is not a
		 * resource of the module that creates it: mod_free_all() would release
		 * it with that module while the other members are still linked to it.
		 */
		group = sof_heap_alloc(sof_sys_user_heap_get(),
				       SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
				       sizeof(*group), 0);
		if (!group) {
			LOG_ERR_COMP(parent_dev, "Failed to alloc memory for new group");
			return -ENOMEM;
		}
		memset(group, 0, sizeof(*group));

		group->id = sync_group->group_id;
		group->period = sync_group->fpi_update_period_usec;
		group->ref_count = 1;
		sys_dlist_append(&group_list_head, &group->item);
	}

	hd->is_grouped = true;
	hd->group_id = group->id;
	hd->period_in_cycles = k_us_to_cyc_ceil64(group->period);
	LOG_DBG_COMP(parent_dev, "gtw added to group %u with period %u", group->id, group->period);
	return 0;
}

__cold static void delete_from_fpi_sync_group(struct host_data *hd)
{
	struct fpi_sync_group *group = find_group_by_id(hd->group_id);

	assert_can_be_cold();

	if (!group)
		return;

	group->ref_count--;
	if (group->ref_count == 0) {
		sys_dlist_remove(&group->item);
		sof_heap_free(sof_sys_user_heap_get(), group);
	}
}
#endif

/* Playback only */
__cold static int init_pipeline_reg(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	struct copier_data *cd = module_get_private_data(mod);
	struct ipc4_pipeline_registers pipe_reg;
	uint32_t gateway_id;

	assert_can_be_cold();

	gateway_id = cd->config.gtw_cfg.node_id.f.v_index;
	if (gateway_id >= IPC4_MAX_PIPELINE_REG_SLOTS) {
		LOG_ERR_COMP(dev, "gateway_id %u out of array bounds.", gateway_id);
		return -EINVAL;
	}

	/* pipeline position is stored in memory windows 0 at the following offset
	 * please check struct ipc4_fw_registers definition. The number of
	 * pipeline reg depends on the host dma count for playback
	 */
	cd->pipeline_reg_offset = offsetof(struct ipc4_fw_registers, pipeline_regs);
	cd->pipeline_reg_offset += gateway_id * sizeof(struct ipc4_pipeline_registers);

	pipe_reg.stream_start_offset = (uint64_t)-1;
	pipe_reg.stream_end_offset = (uint64_t)-1;
	mailbox_sw_regs_write(cd->pipeline_reg_offset, &pipe_reg, sizeof(pipe_reg));
	return 0;
}

#if CONFIG_IMX
static int copier_host_imx_dma_setup(struct host_data *hd,
				     const struct ipc4_copier_module_cfg *copier_cfg)
{
	uint32_t total = copier_cfg->gtw_cfg.config_length << 2;
	uint32_t prefix = sizeof(struct sof_ipc4_gtw_attributes);
	struct sof_ipc4_imx_host_config *host_cfg = NULL;
	uint32_t host_cfg_len = 0;

	if (total > prefix) {
		int ret = tlv_value_get_checked((const uint8_t *)copier_cfg->gtw_cfg.config_data +
						prefix, total - prefix, GTW_IMX_HOST_CONFIG_ID,
						(void **)&host_cfg, &host_cfg_len);

		if (ret == -EINVAL)
			return ret;
	}

	if (host_cfg && host_cfg_len >= sizeof(*host_cfg) && host_cfg->phy_addr) {
		struct dma_sg_elem *host_elem;

		host_elem = sof_heap_alloc(hd->alloc_ctx.heap, SOF_MEM_FLAG_USER,
					   sizeof(*host_elem), 0);
		if (!host_elem)
			return -ENOMEM;

		host_elem->src = host_cfg->phy_addr;
		host_elem->dest = host_cfg->phy_addr;
		host_elem->size = host_cfg->dma_buffer_size;

		hd->host.elem_array.count = 1;
		hd->host.elem_array.elems = host_elem;
		hd->host_period_bytes = host_cfg->host_period_bytes;
	}

	hd->copy_type = COMP_COPY_ONE_SHOT;

	return 0;
}
#endif

/* if copier is linked to host gateway, it will manage host dma.
 * Sof host component can support this case so copier reuses host
 * component to support host gateway.
 */
__cold int copier_host_create(struct processing_module *mod,
			      const struct ipc4_copier_module_cfg *copier_cfg,
			      struct pipeline *pipeline)
{
	struct copier_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct comp_ipc_config *config = &dev->ipc_config;
	struct ipc_config_host ipc_host;
	struct host_data *hd;
	int dir = cd->direction;
	int ret;
	enum sof_ipc_frame in_frame_fmt, out_frame_fmt;
	enum sof_ipc_frame in_valid_fmt, out_valid_fmt;

	assert_can_be_cold();

	config->type = SOF_COMP_HOST;
	cd->gtw_type = ipc4_gtw_host;

	ret = audio_stream_fmt_conversion(copier_cfg->base.audio_fmt.depth,
					  copier_cfg->base.audio_fmt.valid_bit_depth,
					  &in_frame_fmt, &in_valid_fmt,
					  copier_cfg->base.audio_fmt.s_type);
	if (ret) {
		LOG_ERR_COMP(dev, "failed with input format: depth %d, valid %d, type %d",
			 copier_cfg->base.audio_fmt.depth,
			 copier_cfg->base.audio_fmt.valid_bit_depth,
			 copier_cfg->base.audio_fmt.s_type);
		return ret;
	}

	ret = audio_stream_fmt_conversion(copier_cfg->out_fmt.depth,
					  copier_cfg->out_fmt.valid_bit_depth,
					  &out_frame_fmt, &out_valid_fmt,
					  copier_cfg->out_fmt.s_type);
	if (ret) {
		LOG_ERR_COMP(dev, "failed with output format: depth %d, valid %d, type %d",
			 copier_cfg->out_fmt.depth, copier_cfg->out_fmt.valid_bit_depth,
			 copier_cfg->out_fmt.s_type);
		return ret;
	}

	memset(&ipc_host, 0, sizeof(ipc_host));
	ipc_host.direction = dir;
	ipc_host.dma_buffer_size = copier_cfg->gtw_cfg.dma_buffer_size;
	ipc_host.feature_mask = copier_cfg->copier_feature_mask;

	hd = mod_zalloc(mod, sizeof(*hd));
	if (!hd)
		return -ENOMEM;

	ret = host_common_new(hd, dev, &ipc_host, config->id);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "copier: host new failed with exit");
		goto e_data;
	}

#if CONFIG_IMX
	if (copier_cfg->gtw_cfg.node_id.f.v_index >= IPC4_MAX_HOST_BYTE_CNT_SLOTS) {
		LOG_ERR_COMP(dev, "host gateway id %u exceeds byte counter slots",
			     copier_cfg->gtw_cfg.node_id.f.v_index);
		ret = -EINVAL;
		goto e_conv;
	}

	ret = copier_host_imx_dma_setup(hd, copier_cfg);
	if (ret < 0)
		goto e_conv;
#endif

#if CONFIG_HOST_DMA_STREAM_SYNCHRONIZATION
	/* Size of a configuration without optional parameters. */
	const uint32_t basic_size = sizeof(*copier_cfg) +
				    (copier_cfg->gtw_cfg.config_length - 1) * sizeof(uint32_t);
	/* Additional data size */
	const uint32_t tlv_buff_size = config->ipc_config_size - basic_size;
	const uint32_t min_tlv_size = sizeof(struct ipc4_copier_sync_group) + 2 * sizeof(uint32_t);

	if (tlv_buff_size >= min_tlv_size) {
		const uint32_t tlv_addr = (uint32_t)copier_cfg + basic_size;
		uint32_t value_size = 0;
		void *value_ptr = NULL;

		tlv_value_get((void *)tlv_addr, tlv_buff_size, HDA_SYNC_FPI_UPDATE_GROUP,
			      &value_ptr, &value_size);

		if (value_ptr) {
			struct ipc4_copier_sync_group *sync_group;

			if (value_size != sizeof(struct ipc4_copier_sync_group)) {
				ret = -EINVAL;
				goto e_conv;
			}

			sync_group = (struct ipc4_copier_sync_group *)((void *)value_ptr);

			ret = add_to_fpi_sync_group(dev, hd, sync_group);
			if (ret < 0)
				goto e_conv;
		}
	}
#endif

	cd->converter[IPC4_COPIER_GATEWAY_PIN] =
		get_converter_func(&copier_cfg->base.audio_fmt,
				   &copier_cfg->out_fmt,
				   ipc4_gtw_host, IPC4_DIRECTION(dir), DUMMY_CHMAP);
	if (!cd->converter[IPC4_COPIER_GATEWAY_PIN]) {
		LOG_ERR_COMP(dev, "failed to get converter for host, dir %d", dir);
		ret = -EINVAL;
		goto e_conv;
	}

	cd->endpoint_num++;
	cd->hd = hd;

	if (cd->direction == SOF_IPC_STREAM_PLAYBACK) {
		config->frame_fmt = in_frame_fmt;
		pipeline->source_comp = dev;
		ret = init_pipeline_reg(dev);
		if (ret)
			goto e_conv;

		/* set max sink count for playback */
		mod->max_sinks = IPC4_COPIER_MODULE_OUTPUT_PINS_COUNT;
	} else {
		config->frame_fmt = out_frame_fmt;
		pipeline->sink_comp = dev;
	}

	return 0;

e_conv:
#if CONFIG_HOST_DMA_STREAM_SYNCHRONIZATION
	if (hd->is_grouped)
		delete_from_fpi_sync_group(hd);
#endif
	host_common_free(hd);
e_data:
	mod_free(mod, hd);

	return ret;
}

__cold void copier_host_free(struct processing_module *mod)
{
	struct copier_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

#if CONFIG_HOST_DMA_STREAM_SYNCHRONIZATION
	if (cd->hd->is_grouped)
		delete_from_fpi_sync_group(cd->hd);
#endif
	host_common_free(cd->hd);
	mod_free(mod, cd->hd);
}

#if CONFIG_IMX
static uint32_t copier_host_imx_cnt_offset(const struct copier_data *cd)
{
	uint32_t gtw_id = cd->config.gtw_cfg.node_id.f.v_index;

	return offsetof(struct ipc4_fw_registers, host_byte_cnt) + gtw_id * sizeof(uint64_t);
}

static void copier_host_imx_reset_pos(struct copier_data *cd)
{
	uint64_t zero = 0;

	mailbox_sw_regs_write(copier_host_imx_cnt_offset(cd), &zero, sizeof(zero));
}

static void copier_host_imx_update_pos(struct copier_data *cd, size_t bytes)
{
	uint32_t gtw_id = cd->config.gtw_cfg.node_id.f.v_index;

	mailbox_sw_regs_write(copier_host_imx_cnt_offset(cd), &cd->hd->total_data_processed,
			      sizeof(cd->hd->total_data_processed));

	if (!cd->hd->host_period_bytes)
		return;

	cd->hd->report_pos += bytes;
	if (cd->hd->report_pos >= cd->hd->host_period_bytes) {
		cd->hd->report_pos -= cd->hd->host_period_bytes;
		send_host_period_elapsed_notif_msg(gtw_id);
	}
}
#endif

/* This is called by DMA driver every time when DMA completes its current
 * transfer between host and DSP.
 */
void copier_host_dma_cb(struct comp_dev *dev, size_t bytes)
{
	struct processing_module *mod = comp_mod(dev);
	struct copier_data *cd = module_get_private_data(mod);
	int ret, frames;

	LOG_DBG_COMP(dev, "%p", dev);

	/* update position */
	host_common_update(cd->hd, dev, bytes);

#if CONFIG_IMX
	copier_host_imx_update_pos(cd, bytes);
#endif

	/* callback for one shot copy */
	if (cd->hd->copy_type == COMP_COPY_ONE_SHOT)
		host_common_one_shot(cd->hd, bytes);

	/* Apply attenuation since copier copy missed this with host device
	 * remove. Attenuation has to be applied in HOST Copier only with
	 * playback scenario.
	 */
	if (cd->attenuation && dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		frames = bytes / audio_stream_frame_bytes(&cd->hd->dma_buffer->stream);

		ret = apply_attenuation(dev, cd, cd->hd->local_buffer, frames);
		if (ret < 0)
			LOG_DBG_COMP(dev, "apply attenuation failed! %d", ret);

		buffer_stream_writeback(cd->hd->local_buffer, bytes);
	}
#if CONFIG_INTEL_ADSP_MIC_PRIVACY
	if (cd->mic_priv)
		mic_privacy_process(dev, cd->mic_priv, cd->hd->local_buffer, bytes);
#endif
}

static void copier_notifier_cb(void *arg, enum notify_id type, void *data)
{
	struct dma_cb_data *next = data;
	uint32_t bytes = next->elem.size;

	copier_host_dma_cb(arg, bytes);
}

int copier_host_params(struct copier_data *cd, struct comp_dev *dev,
		       struct sof_ipc_stream_params *params)
{
#if CONFIG_IMX
	/* keep host_period_bytes from the TLV; IPC4 params lack it */
	uint32_t host_period_bytes = cd->hd->host_period_bytes;
#endif
	int ret;

#if CONFIG_IMX
	/* the host DMA descriptor is freed on reset, rebuild it */
	if (!cd->hd->host.elem_array.count) {
		ret = copier_host_imx_dma_setup(cd->hd, &cd->config);
		if (ret < 0)
			return ret;
		host_period_bytes = cd->hd->host_period_bytes;
	}

	copier_host_imx_reset_pos(cd);
#endif

	component_set_nearest_period_frames(dev, params->rate);
	ret = host_common_params(cd->hd, dev, params,
				 copier_notifier_cb);
#if CONFIG_IMX
	cd->hd->host_period_bytes = host_period_bytes;
#endif

	cd->hd->process = cd->converter[IPC4_COPIER_GATEWAY_PIN];

	return ret;
}
