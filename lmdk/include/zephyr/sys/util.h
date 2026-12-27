/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Minimal stub for <zephyr/sys/util.h> used by standalone LMDK module builds
 * that compile SOF module headers without Zephyr.
 */

#ifndef __LMDK_ZEPHYR_SYS_UTIL_H__
#define __LMDK_ZEPHYR_SYS_UTIL_H__

#include <stddef.h>
#include <stdint.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b) ((a) < (b) ? (b) : (a))
#endif

#ifndef ROUND_DOWN
#define ROUND_DOWN(x, align) \
	(((unsigned long)(x) / (unsigned long)(align)) * (unsigned long)(align))
#endif

#ifndef ROUND_UP
#define ROUND_UP(x, align) \
	((((unsigned long)(x) + ((unsigned long)(align) - 1)) / (unsigned long)(align)) * \
	 (unsigned long)(align))
#endif

#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif

#ifndef IS_POWER_OF_TWO
#define IS_POWER_OF_TWO(x) (((x) != 0U) && (((x) & ((x) - 1U)) == 0U))
#endif

#ifndef IS_ALIGNED
#define IS_ALIGNED(ptr, align) (((uintptr_t)(ptr)) % (align) == 0)
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#ifndef BIT
#define BIT(n) (1UL << (n))
#endif

#ifndef BIT64
#define BIT64(n) (1ULL << (n))
#endif

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (__CHAR_BIT__ * __SIZEOF_LONG__)
#endif

#ifndef GENMASK
#define GENMASK(h, l) \
	(((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#endif

#ifndef LSB_GET
#define LSB_GET(value) ((value) & -(value))
#endif

#ifndef FIELD_GET
#define FIELD_GET(mask, value) (((value) & (mask)) / LSB_GET(mask))
#endif

#ifndef FIELD_PREP
#define FIELD_PREP(mask, value) (((value) * LSB_GET(mask)) & (mask))
#endif

#ifndef KB
#define KB(x) (((size_t)(x)) << 10)
#endif

#ifndef MB
#define MB(x) (KB(x) << 10)
#endif

#endif /* __LMDK_ZEPHYR_SYS_UTIL_H__ */
