// SPDX-License-Identifier: BSD-3-Clause
//
//Copyright(c) 2023, 2026 AMD. All rights reserved.
//
//Author:	Basavaraj Hiregoudar <basavaraj.hiregoudar@amd.com>
//		SaiSurya, Ch <saisurya.chakkaveeravenkatanaga@amd.com>
//      Sivasubramanian <sravisar@amd.com>

#include <sof/audio/component.h>
#include <sof/kernel/drivers/acp_dai_dma.h>
#include <rtos/interrupt.h>
#include <rtos/alloc.h>
#include <sof/lib/dai.h>
#include <sof/lib/dma.h>
#include <sof/lib/uuid.h>
#include <ipc/dai.h>
#include <ipc/topology.h>
#include <platform/fw_scratch_mem.h>
#include <sof/lib/io.h>
#include <platform/chip_offset_byte.h>

SOF_DEFINE_REG_UUID(btdai);

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(btdai_tr, SOF_UUID(btdai_uuid), LOG_LEVEL_INFO);
LOG_MODULE_REGISTER(acp_bt_dai, CONFIG_SOF_LOG_LEVEL);

static inline int btdai_set_config(struct dai *dai, struct ipc_config_dai *common_config,
				   const void *spec_config)
{
	/* nothing to do */
	return 0;
}

static int btdai_trigger(struct dai *dai, int cmd, int direction)
{
	/* nothing to do */
	return 0;
}

static int btdai_probe(struct dai *dai)
{
	/* TODO */
	return 0;
}

static int btdai_remove(struct dai *dai)
{
	/* TODO */
	return 0;
}

static int btdai_get_fifo(struct dai *dai, int direction, int stream_id)
{
	switch (direction) {
	case DAI_DIR_PLAYBACK:
	case DAI_DIR_CAPTURE:
		return dai_fifo(dai, direction);
	default:
		dai_err(dai, "Not a valid direction");
		return -EINVAL;
	}
}

static int btdai_get_handshake(struct dai *dai, int direction, int stream_id)
{
	return dai->plat_data.fifo[direction].handshake;
}

static int btdai_get_hw_params(struct dai *dai,
			       struct sof_ipc_stream_params *params, int dir)
{
	/* supported parameters */
	params->rate = ACP_DEFAULT_SAMPLE_RATE;
	params->channels = ACP_DEFAULT_NUM_CHANNELS;
	params->buffer_fmt = SOF_IPC_BUFFER_INTERLEAVED;
	params->frame_fmt = SOF_IPC_FRAME_S16_LE;
	return 0;
}

const struct dai_driver acp_btdai_driver = {
	.type	  = SOF_DAI_AMD_BT,
	.uid	  = SOF_UUID(btdai_uuid),
	.dma_dev  = SOF_DMA_DEV_BT,
	.dma_caps = SOF_DMA_CAP_BT,
	.ops = {
		.trigger		= btdai_trigger,
		.set_config		= btdai_set_config,
		.probe			= btdai_probe,
		.remove			= btdai_remove,
		.get_fifo		= btdai_get_fifo,
		.get_handshake		= btdai_get_handshake,
		.get_hw_params		= btdai_get_hw_params,
	},
};
