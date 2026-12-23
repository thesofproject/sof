// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// These contents may have been developed with support from one or more
// Intel-operated generative artificial intelligence solutions.
//
// Platform and IPC functions used by src/audio/dai-zephyr.c, which the DAI
// group tests do not link. The DAI component driver is registered at boot, so
// all its operations are linked, but the tests only create, trigger and free
// DAIs: the functions of the other operations must never be called.

#include <zephyr/ztest.h>

#include <rtos/interrupt.h>
#include <rtos/timer.h>
#include <sof/audio/component.h>
#include <sof/audio/pipeline.h>
#include <sof/ipc/common.h>
#include <sof/lib/dai.h>
#include <sof/schedule/ll_schedule.h>
#include <ipc4/notification.h>
#include <copier/copier_gain.h>

#include <stdbool.h>
#include <stdint.h>

/* called on START and RELEASE, the tests do not check the wall clock */
void platform_dai_wallclock(struct comp_dev *dai, uint64_t *wallclock)
{
	*wallclock = 0;
}

/* called by dai_common_free(), the tests do not use LLP slots */
void dai_release_llp_slot(struct dai_data *dd)
{
}

/* not used by the tests */

int dai_config(struct dai_data *dd, struct comp_dev *dev, struct ipc_config_dai *common_cfg,
	       const void *spec_cfg)
{
	zassert_unreachable();
	return -ENOTSUP;
}

int dai_config_dma_channel(struct dai_data *dd, struct comp_dev *dev, const void *config)
{
	zassert_unreachable();
	return -ENOTSUP;
}

int ipc_dai_data_config(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
	return -ENOTSUP;
}

int dai_position(struct comp_dev *dev, struct sof_ipc_stream_posn *posn)
{
	zassert_unreachable();
	return -ENOTSUP;
}

void dai_dma_position_update(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
}

void dai_dma_release(struct dai_data *dd, struct comp_dev *dev)
{
	zassert_unreachable();
}

int copier_gain_input(struct comp_dev *dev, struct comp_buffer *buff,
		      struct copier_gain_params *gain_params,
		      enum copier_gain_envelope_dir dir, uint32_t stream_bytes)
{
	zassert_unreachable();
	return -ENOTSUP;
}

void pipeline_xrun(struct pipeline *p, struct comp_dev *dev, int32_t bytes)
{
	zassert_unreachable();
}

bool send_copier_gateway_xrun_notif_msg(uint32_t pipeline_id, enum sof_ipc_stream_direction dir)
{
	zassert_unreachable();
	return false;
}

/* the kernel-space LL lock, as in src/kernel/schedule/zephyr_ll-kernel.c */
uint32_t ll_sch_lock(int core)
{
	uint32_t flags;

	ARG_UNUSED(core);
	irq_local_disable(flags);
	return flags;
}

void ll_sch_unlock(int core, uint32_t key)
{
	ARG_UNUSED(core);
	irq_local_enable(key);
}
