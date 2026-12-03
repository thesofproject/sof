/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2018 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#ifndef __SOF_ATOMIC_H__
#define __SOF_ATOMIC_H__

#include <zephyr/sys/atomic.h>
#include <stdint.h>

/* SOF names for atomic_set() and atomic_get(), as in zephyr/include/rtos/atomic.h */
static inline void atomic_init(atomic_t *a, int32_t value)
{
	atomic_set(a, value);
}

static inline int32_t atomic_read(const atomic_t *a)
{
	return atomic_get(a);
}

#endif /* __SOF_ATOMIC_H__ */
