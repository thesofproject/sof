/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2024 Intel Corporation. All rights reserved.
 *
 * Author: Baofeng Tian <Baofeng.tian@intel.com>
 */

#ifndef __POSIX_ZEPHYR_TOOLCHAIN_COMMON_H__
#define __POSIX_ZEPHYR_TOOLCHAIN_COMMON_H__

#define Z_STRINGIFY(x) #x
#define STRINGIFY(s) Z_STRINGIFY(s)

#define _DO_CONCAT(x, y) x ## y
#define _CONCAT(x, y) _DO_CONCAT(x, y)

#ifndef BUILD_ASSERT
#define BUILD_ASSERT(EXPR, MSG...) _Static_assert((EXPR), "" MSG)
#endif

#endif /* __POSIX_ZEPHYR_TOOLCHAIN_COMMON_H__ */
