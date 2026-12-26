// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2024 Google LLC.
//
// Author: Eddy Hsu <eddyhsu@google.com>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/format.h>
#include <sof/audio/pipeline.h>
#include <rtos/init.h>

#include "google_ctc_audio_processing.h"

LOG_MODULE_DECLARE(google_ctc_audio_processing, CONFIG_SOF_LOG_LEVEL);

int ctc_set_config(struct processing_module *mod, uint32_t param_id,
		   enum module_cfg_fragment_position pos,
		   uint32_t data_offset_size,
		   const uint8_t *fragment,
		   size_t fragment_size, uint8_t *response,
		   size_t response_size)
{
	struct sof_ipc4_control_msg_payload *ctl = (struct sof_ipc4_control_msg_payload *)fragment;
	struct google_ctc_audio_processing_comp_data *cd = module_get_private_data(mod);
	int ret;
	struct google_ctc_config *config;
	size_t size;

	switch (param_id) {
	case 0:
		break;
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID:
		if (ctl->id == 0 && ctl->num_elems == 1) {
			cd->enabled = ctl->chanv[0].value;
			LOG_INF_COMP(mod->dev, "enabled = %d", cd->enabled);
			return 0;
		}
		LOG_ERR_COMP(mod->dev, "Illegal control id = %d, num_elems = %d",
			 ctl->id, ctl->num_elems);
		return -EINVAL;
	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
	default:
		LOG_ERR_COMP(mod->dev, "Only binary and switch controls supported");
		return -EINVAL;
	}

	ret = comp_data_blob_set(cd->tuning_handler, pos, data_offset_size,
				 fragment, fragment_size);
	if (ret)
		return ret;

	if (comp_is_new_data_blob_available(cd->tuning_handler)) {
		config = comp_get_data_blob(cd->tuning_handler, &size, NULL);
		if (size != CTC_BLOB_CONFIG_SIZE) {
			LOG_ERR_COMP(mod->dev,
				 "Invalid config size = %zu",
				 size);
			return -EINVAL;
		}
		if (config->size != CTC_BLOB_CONFIG_SIZE) {
			LOG_ERR_COMP(mod->dev,
				 "Invalid config->size = %d",
				 config->size);
			return -EINVAL;
		}
		cd->reconfigure = true;
	}

	return 0;
}

int ctc_get_config(struct processing_module *mod,
		   uint32_t param_id, uint32_t *data_offset_size,
		   uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	struct google_ctc_audio_processing_comp_data *cd = module_get_private_data(mod);

	LOG_INF_COMP(mod->dev, "%u", cdata->cmd);

	return comp_data_blob_get_cmd(cd->tuning_handler, cdata, fragment_size);
}
