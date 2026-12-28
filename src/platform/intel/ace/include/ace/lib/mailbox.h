/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *         Keyon Jie <yang.jie@linux.intel.com>
 */

#ifdef __PLATFORM_LIB_MAILBOX_H__

#ifndef __ACE_LIB_MAILBOX_H__
#define __ACE_LIB_MAILBOX_H__

#include <platform/lib/mailbox_layout.h>
#include <zephyr/cache.h>
#include <zephyr/debug/sparse.h>
#include <sof/lib/string.h>
#include <stddef.h>
#include <stdint.h>

#define MAILBOX_HOSTBOX_BASE	SRAM_INBOX_BASE

/*
 * IPC4 has no stream position mailbox, see mailbox_stream_write(): the
 * size only sets how many pipeline position offsets pipeline_new() hands
 * out.
 */
#define MAILBOX_STREAM_SIZE	0x1000

 /* window 1 inbox/downlink and FW registers */
#define MAILBOX_HOSTBOX_SIZE	SRAM_INBOX_SIZE

 /* window 0 */
#define MAILBOX_DSPBOX_SIZE	SRAM_OUTBOX_SIZE
#define MAILBOX_DSPBOX_BASE	SRAM_OUTBOX_BASE

#define MAILBOX_SW_REG_SIZE	SRAM_SW_REG_SIZE
#define MAILBOX_SW_REG_BASE	SRAM_SW_REG_BASE

static inline void mailbox_sw_reg_write(size_t offset, uint32_t src)
{
	volatile uint32_t *ptr;
	uint32_t __sparse_cache *ptr_c;

	ptr_c = (uint32_t __sparse_cache *)(MAILBOX_SW_REG_BASE + offset);
	ptr = sys_cache_uncached_ptr_get(ptr_c);
	*ptr = src;
}

static inline uint32_t mailbox_sw_reg_read(size_t offset)
{
	volatile uint32_t *ptr;
	uint32_t __sparse_cache *ptr_c;

	ptr_c = (uint32_t __sparse_cache *)(MAILBOX_SW_REG_BASE + offset);
	ptr = sys_cache_uncached_ptr_get(ptr_c);

	return *ptr;
}

static inline uint64_t mailbox_sw_reg_read64(size_t offset)
{
	volatile uint64_t *ptr;
	uint64_t __sparse_cache *ptr_c;

	ptr_c = (uint64_t __sparse_cache *)(MAILBOX_SW_REG_BASE + offset);
	ptr = sys_cache_uncached_ptr_get(ptr_c);

	return *ptr;
}

static inline void mailbox_sw_regs_write(size_t offset, const void *src, size_t bytes)
{
	uint32_t __sparse_cache *ptr_c;
	uint32_t *ptr;

	ptr_c = (uint32_t __sparse_cache *)(MAILBOX_SW_REG_BASE + offset);
	ptr = sys_cache_uncached_ptr_get(ptr_c);
	memcpy_s(ptr, MAILBOX_SW_REG_SIZE - offset, src, bytes);
}

#endif /* __ACE_LIB_MAILBOX_H__ */

#else

#error "This file shouldn't be included from outside of platform/lib/mailbox.h"

#endif /* __PLATFORM_LIB_MAILBOX_H__ */
