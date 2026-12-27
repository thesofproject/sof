/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2019 NXP
 *
 * Author: Daniel Baluta <daniel.baluta@nxp.com>
 */

#ifndef __SOF_DRIVERS_EDMA_H__
#define __SOF_DRIVERS_EDMA_H__

#include <zephyr/sys/util.h>

/* DMA channel field of the EDMA DAI handshake, which the IPC3 DAI code reads */
#define EDMA_HS_GET_CHAN(hs) FIELD_GET(GENMASK(13, 9), hs)

#endif /* __SOF_DRIVERS_EDMA_H__ */
