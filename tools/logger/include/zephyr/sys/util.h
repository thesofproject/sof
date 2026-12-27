/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Stub for <zephyr/sys/util.h> for sof-logger, which builds SOF headers
 * without Zephyr.
 */

#ifndef __POSIX_ZEPHYR_SYS_UTIL_H__
#define __POSIX_ZEPHYR_SYS_UTIL_H__

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (__CHAR_BIT__ * __SIZEOF_LONG__)
#endif

#ifndef BITS_PER_LONG_LONG
#define BITS_PER_LONG_LONG (__CHAR_BIT__ * __SIZEOF_LONG_LONG__)
#endif

#ifndef BIT
#define BIT(n) (1UL << (n))
#endif

#ifndef BIT64
#define BIT64(n) (1ULL << (n))
#endif

#ifndef BIT_MASK
#define BIT_MASK(n) (BIT(n) - 1UL)
#endif

#ifndef BIT64_MASK
#define BIT64_MASK(n) (BIT64(n) - 1ULL)
#endif

#ifndef GENMASK
#define GENMASK(h, l) \
	(((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#endif

#ifndef GENMASK64
#define GENMASK64(h, l) \
	(((~0ULL) - (1ULL << (l)) + 1) & (~0ULL >> (BITS_PER_LONG_LONG - 1 - (h))))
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

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#ifndef IS_ALIGNED
#define IS_ALIGNED(ptr, align) (((uintptr_t)(ptr)) % (align) == 0)
#endif

#ifndef IS_POWER_OF_TWO
#define IS_POWER_OF_TWO(x) (((x) != 0U) && (((x) & ((x) - 1U)) == 0U))
#endif

#ifndef ROUND_UP
#define ROUND_UP(x, align) \
	((((unsigned long)(x) + ((unsigned long)(align) - 1)) / (unsigned long)(align)) * \
	 (unsigned long)(align))
#endif

#ifndef ROUND_DOWN
#define ROUND_DOWN(x, align) \
	(((unsigned long)(x) / (unsigned long)(align)) * (unsigned long)(align))
#endif

#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif

#ifndef IS_ENABLED
#define IS_ENABLED(config) IS_ENABLED_STEP_1(config)
#define IS_ENABLED_DUMMY_1 0,
#define IS_ENABLED_STEP_1(config) IS_ENABLED_STEP_2(IS_ENABLED_DUMMY_ ## config)
#define IS_ENABLED_STEP_2(values) IS_ENABLED_STEP_3(values 1, 0)
#define IS_ENABLED_STEP_3(ignore, value, ...) (!!(value))
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

#ifndef KB
#define KB(x) (((size_t)(x)) << 10)
#endif

#ifndef MB
#define MB(x) (KB(x) << 10)
#endif

#endif /* __POSIX_ZEPHYR_SYS_UTIL_H__ */
