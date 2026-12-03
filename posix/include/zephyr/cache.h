/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Stub for <zephyr/cache.h> used by the non-Zephyr host builds (the host
 * library and the testbench), which compile the shared code against
 * posix/include. Zephyr builds, native_sim included, use the Zephyr header.
 *
 * The host has no cache to maintain, so these return -ENOTSUP, like Zephyr
 * built without CONFIG_CACHE_MANAGEMENT.
 */

#ifndef __POSIX_ZEPHYR_CACHE_H__
#define __POSIX_ZEPHYR_CACHE_H__

#include <errno.h>
#include <stddef.h>

static inline int sys_cache_data_flush_range(void *addr, size_t size)
{
	(void)addr;
	(void)size;
	return -ENOTSUP;
}

static inline int sys_cache_data_invd_range(void *addr, size_t size)
{
	(void)addr;
	(void)size;
	return -ENOTSUP;
}

static inline int sys_cache_data_flush_and_invd_range(void *addr, size_t size)
{
	(void)addr;
	(void)size;
	return -ENOTSUP;
}

static inline int sys_cache_instr_invd_range(void *addr, size_t size)
{
	(void)addr;
	(void)size;
	return -ENOTSUP;
}

#endif /* __POSIX_ZEPHYR_CACHE_H__ */
