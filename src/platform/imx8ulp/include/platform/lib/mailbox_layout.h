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

/* the mailbox is at the start of SDRAM1 */
#define SDRAM1_BASE	0x1a800000

/* Mailbox configuration */

/* IPC4: 8-byte header slot at the start of each box, before the payload */
#if CONFIG_IPC_MAJOR_4
#define SRAM_IPC4_HDR_SIZE	8
#else
#define SRAM_IPC4_HDR_SIZE	0
#endif

#define SRAM_OUTBOX_HDR_BASE	SDRAM1_BASE
#define SRAM_OUTBOX_BASE	(SRAM_OUTBOX_HDR_BASE + SRAM_IPC4_HDR_SIZE)
#define SRAM_OUTBOX_SIZE	(0x1000 - SRAM_IPC4_HDR_SIZE)
#define SRAM_OUTBOX_OFFSET	SRAM_IPC4_HDR_SIZE

#define SRAM_INBOX_HDR_BASE	(SRAM_OUTBOX_BASE + SRAM_OUTBOX_SIZE)
#define SRAM_INBOX_BASE		(SRAM_INBOX_HDR_BASE + SRAM_IPC4_HDR_SIZE)
#define SRAM_INBOX_SIZE		(0x1000 - SRAM_IPC4_HDR_SIZE)
#define SRAM_INBOX_OFFSET	(SRAM_OUTBOX_OFFSET + SRAM_OUTBOX_SIZE + SRAM_IPC4_HDR_SIZE)

#define SRAM_DEBUG_BASE		(SRAM_INBOX_BASE + SRAM_INBOX_SIZE)
#define SRAM_DEBUG_SIZE		0x2800
#define SRAM_DEBUG_OFFSET	(SRAM_INBOX_OFFSET + SRAM_INBOX_SIZE)

#define SRAM_EXCEPT_BASE	(SRAM_DEBUG_BASE + SRAM_DEBUG_SIZE)
#define SRAM_EXCEPT_SIZE	0x800
#define SRAM_EXCEPT_OFFSET	(SRAM_DEBUG_OFFSET + SRAM_DEBUG_SIZE)

#define SRAM_STREAM_BASE	(SRAM_EXCEPT_BASE + SRAM_EXCEPT_SIZE)
#define SRAM_STREAM_SIZE	0x1000
#define SRAM_STREAM_OFFSET	(SRAM_EXCEPT_OFFSET + SRAM_EXCEPT_SIZE)

/*
 * IPC4 SW registers (struct ipc4_fw_registers, over 2 KB) reuse the 4 KB
 * stream window: only IPC3 writes stream positions there. Must match the
 * kernel ipc4_fw_regs_offset.
 */
#define SRAM_SW_REG_BASE	SRAM_STREAM_BASE
#define SRAM_SW_REG_SIZE	SRAM_STREAM_SIZE
#define SRAM_SW_REG_OFFSET	SRAM_STREAM_OFFSET

#define SRAM_TRACE_BASE		(SRAM_STREAM_BASE + SRAM_STREAM_SIZE)
#define SRAM_TRACE_SIZE		0x1000
#define SRAM_TRACE_OFFSET (SRAM_STREAM_OFFSET + SRAM_STREAM_SIZE)

#endif /* __PLATFORM_LIB_MAILBOX_LAYOUT_H__ */
