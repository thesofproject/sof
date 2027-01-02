/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2021 NXP
 *
 * Zhang Peng <peng.zhang_8@nxp.com>
 */

/**
 * \file platform/lib/mailbox_layout.h
 * \brief Layout of the host memory windows used by the mailbox
 *
 * User-space code can include this, through sof/lib/mailbox.h. The rest
 * of the platform memory map is in platform/lib/memory.h.
 */

#ifndef __PLATFORM_LIB_MAILBOX_LAYOUT_H__
#define __PLATFORM_LIB_MAILBOX_LAYOUT_H__

#include <zephyr/devicetree.h>

#define SOF_MAILBOX_NODE		DT_NODELABEL(sram1)
#define SOF_MAILBOX_LAYOUT_DSPBOX_FIRST
#define SOF_MAILBOX_DEBUG_SIZE		0x2800
#include <sof/lib/mailbox_dt.h>

#define SDRAM1_BASE	DT_REG_ADDR(SOF_MAILBOX_NODE)

#endif /* __PLATFORM_LIB_MAILBOX_LAYOUT_H__ */
