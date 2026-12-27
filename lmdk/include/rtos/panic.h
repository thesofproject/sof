/* SPDX-License-Identifier: BSD-3-Clause
 * 
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 * 
 * Author: Piotr Hoppe <piotr.hoppe@intel.com>
 */

#ifndef __LMDK_RTOS_PANIC_H__
#define __LMDK_RTOS_PANIC_H__

#include <zephyr/sys/__assert.h>

#ifdef __cplusplus
extern "C" {
#endif

/* runtime assertion */
#define assert(x) __ASSERT_NO_MSG(x)

#ifdef __cplusplus
}
#endif

#endif /* __LMDK_RTOS_PANIC_H__ */

