// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Functions that src/audio/copier/copier.c uses for its host, DAI and IPC
// gateway copies and for its module adapter registration. The module copy
// tests don't link them: they must never be called.

#include <zephyr/ztest.h>

#include <ipc4/base-config.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>

#include "copier.h"
#include "dai_copier.h"
#include "host_copier.h"
#include "ipcgtw_copier.h"

/* host, DAI and IPC gateway copier code */

void copier_dai_adjust_params(const struct copier_data *cd, struct ipc4_audio_format *in_fmt,
			      struct ipc4_audio_format *out_fmt)
{
	zassert_unreachable();
}

int copier_dai_create(struct comp_dev *dev, struct copier_data *cd,
		      const struct ipc4_copier_module_cfg *copier, struct pipeline *pipeline)
{
	zassert_unreachable();
	return 0;
}

void copier_dai_free(struct processing_module *mod)
{
	zassert_unreachable();
}

int copier_dai_params(struct copier_data *cd, struct comp_dev *dev,
		      struct sof_ipc_stream_params *params, int dai_index)
{
	zassert_unreachable();
	return 0;
}

int copier_dai_prepare(struct comp_dev *dev, struct copier_data *cd)
{
	zassert_unreachable();
	return 0;
}

void copier_dai_reset(struct copier_data *cd, struct comp_dev *dev)
{
	zassert_unreachable();
}

int copier_dai_trigger(struct copier_data *cd, struct comp_dev *dev, int cmd)
{
	zassert_unreachable();
	return 0;
}

int copier_host_create(struct processing_module *mod,
		       const struct ipc4_copier_module_cfg *copier_cfg,
		       struct pipeline *pipeline)
{
	zassert_unreachable();
	return 0;
}

void copier_host_dma_cb(struct comp_dev *dev, size_t bytes)
{
	zassert_unreachable();
}

void copier_host_free(struct processing_module *mod)
{
	zassert_unreachable();
}

int copier_host_params(struct copier_data *cd, struct comp_dev *dev,
		       struct sof_ipc_stream_params *params)
{
	zassert_unreachable();
	return 0;
}

int copier_ipcgtw_create(struct processing_module *mod,
			 const struct ipc4_copier_module_cfg *copier, struct pipeline *pipeline)
{
	zassert_unreachable();
	return 0;
}

void copier_ipcgtw_free(struct processing_module *mod)
{
	zassert_unreachable();
}

int copier_ipcgtw_params(struct ipcgtw_data *ipcgtw_data, struct comp_dev *dev,
			 struct sof_ipc_stream_params *params)
{
	zassert_unreachable();
	return 0;
}

void copier_ipcgtw_reset(struct comp_dev *dev)
{
	zassert_unreachable();
}

int dai_common_copy(struct dai_data *dd, struct comp_dev *dev, pcm_converter_func *converter)
{
	zassert_unreachable();
	return 0;
}

int dai_common_get_hw_params(struct dai_data *dd, struct comp_dev *dev,
			     struct sof_ipc_stream_params *params, int dir)
{
	zassert_unreachable();
	return 0;
}

int dai_common_position(struct dai_data *dd, struct comp_dev *dev,
			struct sof_ipc_stream_posn *posn)
{
	zassert_unreachable();
	return 0;
}

int dai_common_ts_config_op(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

#if CONFIG_ZEPHYR_NATIVE_DRIVERS
int dai_common_ts_get(struct dai_data *dd, struct comp_dev *dev, struct dai_ts_data *tsd)
#else
int dai_common_ts_get(struct dai_data *dd, struct comp_dev *dev, struct timestamp_data *tsd)
#endif
{
	zassert_unreachable();
	return 0;
}

int dai_common_ts_start(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int dai_common_ts_stop(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int host_common_prepare(struct host_data *hd)
{
	zassert_unreachable();
	return 0;
}

void host_common_reset(struct host_data *hd, uint16_t state)
{
	zassert_unreachable();
}

int host_common_trigger(struct host_data *hd, struct comp_dev *dev, int cmd)
{
	zassert_unreachable();
	return 0;
}

/* module adapter, which registers and runs the copier module */

int module_adapter_bind(struct comp_dev *dev, const struct bind_info *bind_data)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_copy(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

void module_adapter_free(struct comp_dev *dev)
{
	zassert_unreachable();
}

int module_adapter_get_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_get_hw_params(struct comp_dev *dev, struct sof_ipc_stream_params *params,
				 int dir)
{
	zassert_unreachable();
	return 0;
}

uint64_t module_adapter_get_total_data_processed(struct comp_dev *dev, uint32_t stream_no,
						 bool input)
{
	zassert_unreachable();
	return 0;
}

struct comp_dev *module_adapter_new(const struct comp_driver *drv,
				    const struct comp_ipc_config *config, const void *spec)
{
	zassert_unreachable();
	return NULL;
}

int module_adapter_params(struct comp_dev *dev, struct sof_ipc_stream_params *params)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_position(struct comp_dev *dev, struct sof_ipc_stream_posn *posn)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_prepare(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_reset(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_set_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_trigger(struct comp_dev *dev, int cmd)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_ts_config_op(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

#if CONFIG_ZEPHYR_NATIVE_DRIVERS
int module_adapter_ts_get_op(struct comp_dev *dev, struct dai_ts_data *tsd)
#else
int module_adapter_ts_get_op(struct comp_dev *dev, struct timestamp_data *tsd)
#endif
{
	zassert_unreachable();
	return 0;
}

int module_adapter_ts_start_op(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_ts_stop_op(struct comp_dev *dev)
{
	zassert_unreachable();
	return 0;
}

int module_adapter_unbind(struct comp_dev *dev, const struct bind_info *unbind_data)
{
	zassert_unreachable();
	return 0;
}

int module_get_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t *data_offset, char *data)
{
	zassert_unreachable();
	return 0;
}

int module_set_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t data_offset, const char *data)
{
	zassert_unreachable();
	return 0;
}

void *z_impl_mod_alloc_ext(struct processing_module *mod, uint32_t flags, size_t size,
			   size_t alignment)
{
	zassert_unreachable();
	return NULL;
}

int z_impl_mod_free(struct processing_module *mod, const void *ptr)
{
	zassert_unreachable();
	return 0;
}

/* IPC4 helpers of the gateway and configuration code */

void ipc4_update_buffer_format(struct comp_buffer *buf_c, const struct ipc4_audio_format *fmt)
{
	zassert_unreachable();
}

struct comp_dev *pipeline_get_dai_comp_latency(uint32_t pipeline_id, uint32_t *latency)
{
	zassert_unreachable();
	return NULL;
}

