/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 */

#ifndef __LMDK_ZEPHYR_SYS___ASSERT_H__
#define __LMDK_ZEPHYR_SYS___ASSERT_H__

#ifndef __ASSERT_NO_MSG
#define __ASSERT_NO_MSG(test) do { if (!(test)) while (1); } while (0)
#endif

#ifndef __ASSERT
#define __ASSERT(test, ...) __ASSERT_NO_MSG(test)
#endif

#endif /* __LMDK_ZEPHYR_SYS___ASSERT_H__ */
