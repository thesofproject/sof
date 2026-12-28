/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 */

/**
 * @file sof/lib/cache.h
 * @brief RTOS cache line size alignment definitions.
 * @ingroup rtos_api
 */

#ifndef __ZEPHYR_SOF_LIB_CACHE_H__
#define __ZEPHYR_SOF_LIB_CACHE_H__

#define __SOF_LIB_CACHE_H__

#if !defined(__ASSEMBLER__) && !defined(LINKER)

#include <zephyr/cache.h>
#include <zephyr/debug/sparse.h>

/* sanity check - make sure CONFIG_DCACHE_LINE_SIZE is valid */
#if !defined(CONFIG_DCACHE_LINE_SIZE_DETECT) && (CONFIG_DCACHE_LINE_SIZE > 0)
#define DCACHE_LINE_SIZE CONFIG_DCACHE_LINE_SIZE
#else
#if defined(CONFIG_LIBRARY) || defined(CONFIG_ZEPHYR_POSIX)
#define DCACHE_LINE_SIZE 64
#else
#error "Invalid cache configuration."
#endif /* defined(CONFIG_LIBRARY) || defined(CONFIG_ZEPHYR_POSIX) */
#endif /* !defined(CONFIG_DCACHE_LINE_SIZE_DETECT) && (CONFIG_DCACHE_LINE_SIZE > 0) */

/** Alignment that keeps a buffer on data cache lines of its own */
#define PLATFORM_DCACHE_ALIGN	DCACHE_LINE_SIZE

#endif /* !defined(__ASSEMBLER__) && !defined(LINKER) */

#endif /* __ZEPHYR_SOF_LIB_CACHE_H__ */
