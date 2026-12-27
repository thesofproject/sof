/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2021 MediaTek. All rights reserved.
 *
 * Author: Bo Pan <bo.pan@mediatek.com>
 *         YC Hung <yc.hung@mediatek.com>
 */

#ifndef __SOF_DRIVERS_AFE_DAI_H__
#define __SOF_DRIVERS_AFE_DAI_H__

#include <zephyr/sys/util.h>
#include <sof/common.h>
#include <sof/lib/dma.h>
#include <zephyr/logging/log.h>
#include <user/trace.h>
#include <stdint.h>

#define AFE_HS_GET_DAI(hs) FIELD_GET(GENMASK(7, 0), hs)
#define AFE_HS_SET_DAI(dai) FIELD_PREP(GENMASK(7, 0), dai)
#define AFE_HS_GET_IRQ(hs) FIELD_GET(GENMASK(15, 8), hs)
#define AFE_HS_SET_IRQ(irq) FIELD_PREP(GENMASK(15, 8), irq)
#define AFE_HS_GET_CHAN(hs) FIELD_GET(GENMASK(23, 16), hs)
#define AFE_HS_SET_CHAN(chan) FIELD_PREP(GENMASK(23, 16), chan)
#define AFE_HANDSHAKE(dai, irq, channel)\
	(AFE_HS_SET_DAI(dai) | AFE_HS_SET_CHAN(channel) | AFE_HS_SET_IRQ(irq))

extern const struct dai_driver afe_dai_driver;
#endif /* __SOF_DRIVERS_AFE_MEMIF_H__ */

