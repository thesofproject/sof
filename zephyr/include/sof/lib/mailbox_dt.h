/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2026 NXP
 */

/**
 * @file
 * @brief SOF mailbox layout derived from the Zephyr devicetree
 */

#ifndef __ZEPHYR_SOF_LIB_MAILBOX_DT_H__
#define __ZEPHYR_SOF_LIB_MAILBOX_DT_H__

#ifndef SOF_MAILBOX_NODE
#error "define SOF_MAILBOX_NODE to the mailbox devicetree node before including mailbox_dt.h"
#endif

#include <rtos/cache.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/devicetree.h>

#define MAILBOX_SOF_BASE	((uintptr_t)DT_REG_ADDR(SOF_MAILBOX_NODE))

#if CONFIG_IPC_MAJOR_4
#define SRAM_IPC4_HDR_SIZE	8
#else
#define SRAM_IPC4_HDR_SIZE	0
#endif

#ifdef SOF_MAILBOX_LAYOUT_DSPBOX_FIRST
#ifndef SOF_MAILBOX_DEBUG_SIZE
#define SOF_MAILBOX_DEBUG_SIZE		0x800
#endif

#define MAILBOX_DSPBOX_HDR_BASE		MAILBOX_SOF_BASE
#define MAILBOX_DSPBOX_BASE		(MAILBOX_DSPBOX_HDR_BASE + SRAM_IPC4_HDR_SIZE)
#define MAILBOX_DSPBOX_SIZE		(0x1000 - SRAM_IPC4_HDR_SIZE)
#define MAILBOX_DSPBOX_OFFSET		SRAM_IPC4_HDR_SIZE

#define MAILBOX_HOSTBOX_HDR_BASE	(MAILBOX_DSPBOX_BASE + MAILBOX_DSPBOX_SIZE)
#define MAILBOX_HOSTBOX_BASE		(MAILBOX_HOSTBOX_HDR_BASE + SRAM_IPC4_HDR_SIZE)
#define MAILBOX_HOSTBOX_SIZE		(0x1000 - SRAM_IPC4_HDR_SIZE)
#define MAILBOX_HOSTBOX_OFFSET		(MAILBOX_DSPBOX_OFFSET + MAILBOX_DSPBOX_SIZE + \
					 SRAM_IPC4_HDR_SIZE)

#define MAILBOX_DEBUG_BASE		(MAILBOX_HOSTBOX_BASE + MAILBOX_HOSTBOX_SIZE)
#define MAILBOX_DEBUG_SIZE		SOF_MAILBOX_DEBUG_SIZE
#define MAILBOX_DEBUG_OFFSET		(MAILBOX_HOSTBOX_OFFSET + MAILBOX_HOSTBOX_SIZE)

#define MAILBOX_EXCEPTION_BASE		(MAILBOX_DEBUG_BASE + MAILBOX_DEBUG_SIZE)
#define MAILBOX_EXCEPTION_SIZE		0x800
#define MAILBOX_EXCEPTION_OFFSET	(MAILBOX_DEBUG_OFFSET + MAILBOX_DEBUG_SIZE)

#define MAILBOX_SW_REG_BASE		MAILBOX_EXCEPTION_BASE
#define MAILBOX_SW_REG_SIZE		MAILBOX_EXCEPTION_SIZE
#define MAILBOX_SW_REG_OFFSET		MAILBOX_EXCEPTION_OFFSET

#define MAILBOX_STREAM_BASE		(MAILBOX_EXCEPTION_BASE + MAILBOX_EXCEPTION_SIZE)
#define MAILBOX_STREAM_SIZE		0x1000
#define MAILBOX_STREAM_OFFSET		(MAILBOX_EXCEPTION_OFFSET + MAILBOX_EXCEPTION_SIZE)

#define MAILBOX_TRACE_BASE		(MAILBOX_STREAM_BASE + MAILBOX_STREAM_SIZE)
#define MAILBOX_TRACE_SIZE		0x1000
#define MAILBOX_TRACE_OFFSET		(MAILBOX_STREAM_OFFSET + MAILBOX_STREAM_SIZE)

#define SOF_MAILBOX_SIZE		(MAILBOX_HOSTBOX_SIZE + MAILBOX_DSPBOX_SIZE + \
					 2 * SRAM_IPC4_HDR_SIZE + MAILBOX_DEBUG_SIZE + \
					 MAILBOX_EXCEPTION_SIZE + MAILBOX_STREAM_SIZE + \
					 MAILBOX_TRACE_SIZE)
#else
#define MAILBOX_HOSTBOX_HDR_BASE	MAILBOX_SOF_BASE
#define MAILBOX_HOSTBOX_SIZE		(0x1000 - SRAM_IPC4_HDR_SIZE)
#define MAILBOX_HOSTBOX_BASE		(MAILBOX_SOF_BASE + SRAM_IPC4_HDR_SIZE)
#define MAILBOX_HOSTBOX_OFFSET		SRAM_IPC4_HDR_SIZE

#define MAILBOX_DSPBOX_HDR_BASE		(MAILBOX_SOF_BASE + 0x1000)
#define MAILBOX_DSPBOX_SIZE		(0x1000 - SRAM_IPC4_HDR_SIZE)
#define MAILBOX_DSPBOX_BASE		(MAILBOX_SOF_BASE + 0x1000 + SRAM_IPC4_HDR_SIZE)
#define MAILBOX_DSPBOX_OFFSET		(0x1000 + SRAM_IPC4_HDR_SIZE)

#define MAILBOX_STREAM_SIZE		0x1000
#define MAILBOX_STREAM_BASE		(MAILBOX_SOF_BASE + 0x2000)
#define MAILBOX_STREAM_OFFSET		0x2000

#define MAILBOX_DEBUG_SIZE		0x800
#define MAILBOX_DEBUG_BASE		(MAILBOX_SOF_BASE + 0x3000)
#define MAILBOX_DEBUG_OFFSET		0x3000

#define MAILBOX_SW_REG_SIZE		0x800
#define MAILBOX_SW_REG_BASE		(MAILBOX_SOF_BASE + 0x3800)
#define MAILBOX_SW_REG_OFFSET		0x3800
#endif

#define SRAM_OUTBOX_SIZE		MAILBOX_DSPBOX_SIZE
#define SRAM_INBOX_SIZE			MAILBOX_HOSTBOX_SIZE
#define SRAM_STREAM_BASE		MAILBOX_STREAM_BASE

static inline void mailbox_sw_reg_write(size_t offset, uint32_t src)
{
	volatile uint32_t *ptr;

#if CONFIG_IPC_MAJOR_4
	ptr = (volatile uint32_t *)(MAILBOX_SW_REG_BASE + offset);
	*ptr = src;
	dcache_writeback_region((__sparse_force void __sparse_cache *)(MAILBOX_SW_REG_BASE +
								       offset),
				sizeof(src));
#else
	ptr = (volatile uint32_t *)(MAILBOX_DEBUG_BASE + offset);
	*ptr = src;
#endif
}

static inline void mailbox_sw_reg_write64(size_t offset, uint64_t src)
{
	volatile uint64_t *ptr;

	ptr = (volatile uint64_t *)(MAILBOX_SW_REG_BASE + offset);
	*ptr = src;
	dcache_writeback_region((__sparse_force void __sparse_cache *)(MAILBOX_SW_REG_BASE +
								       offset),
				sizeof(src));
}

static inline uint32_t mailbox_sw_reg_read(size_t offset)
{
	volatile uint32_t *ptr;

	ptr = (volatile uint32_t *)(MAILBOX_SW_REG_BASE + offset);
	dcache_invalidate_region((__sparse_force void __sparse_cache *)(MAILBOX_SW_REG_BASE +
								       offset),
				 sizeof(uint32_t));

	return *ptr;
}

static inline uint64_t mailbox_sw_reg_read64(size_t offset)
{
	volatile uint64_t *ptr;

	ptr = (volatile uint64_t *)(MAILBOX_SW_REG_BASE + offset);
	dcache_invalidate_region((__sparse_force void __sparse_cache *)(MAILBOX_SW_REG_BASE +
								       offset),
				 sizeof(uint64_t));

	return *ptr;
}

static inline void mailbox_sw_regs_write(size_t offset, const void *src, size_t bytes)
{
	volatile uint8_t *dst = (volatile uint8_t *)(MAILBOX_SW_REG_BASE + offset);
	const uint8_t *s = src;
	size_t i;

	for (i = 0; i < bytes; i++)
		dst[i] = s[i];

	dcache_writeback_region((__sparse_force void __sparse_cache *)(MAILBOX_SW_REG_BASE +
								       offset),
				bytes);
}

#endif /* __ZEPHYR_SOF_LIB_MAILBOX_DT_H__ */
