/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2018 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *         Ranjani Sridharan <ranjani.sridharan@linux.intel.com>
 */

#if defined(__SOF_ATOMIC_H__) || defined(__POSIX_ZEPHYR_SYS_ATOMIC_H__)

#ifndef __ARCH_ATOMIC_H__
#define __ARCH_ATOMIC_H__

#include <stdint.h>

typedef struct {
	volatile int32_t value;
} atomic_t;

#if defined __GNUC__ && !defined __XCC__

static inline int32_t arch_atomic_read(const atomic_t *a)
{
	return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
}

/* The swap, add and sub functions return the previous value, like Zephyr */
static inline int32_t arch_atomic_swap(atomic_t *a, int32_t value)
{
	return __atomic_exchange_n(&a->value, value, __ATOMIC_SEQ_CST);
}

static inline int32_t arch_atomic_add(atomic_t *a, int32_t value)
{
	return __atomic_fetch_add(&a->value, value, __ATOMIC_SEQ_CST);
}

static inline int32_t arch_atomic_sub(atomic_t *a, int32_t value)
{
	return __atomic_fetch_sub(&a->value, value, __ATOMIC_SEQ_CST);
}

#elif defined __XCC__

/* fake locking: obviously this does nothing, and provides no real locking */
#define lock() do {} while (0)
#define unlock() do {} while (0)

/* Fake atomic functions for xt-run static single-thread testbench */

static inline int32_t arch_atomic_read(const atomic_t *a)
{
	return a->value;
}

static inline int32_t arch_atomic_swap(atomic_t *a, int32_t value)
{
	int32_t tmp;

	lock();
	tmp = a->value;
	a->value = value;
	unlock();
	return tmp;
}

static inline int32_t arch_atomic_add(atomic_t *a, int32_t value)
{
	int32_t tmp;

	lock();
	tmp = a->value;
	a->value += value;
	unlock();
	return tmp;
}

static inline int32_t arch_atomic_sub(atomic_t *a, int32_t value)
{
	int32_t tmp;

	lock();
	tmp = a->value;
	a->value -= value;
	unlock();
	return tmp;
}

#else

#error "Not gcc, not xt-xcc"

#endif

#endif /* __ARCH_ATOMIC_H__ */

#else

#error "This file shouldn't be included from outside of rtos/atomic.h or zephyr/sys/atomic.h"

#endif /* __SOF_ATOMIC_H__ || __POSIX_ZEPHYR_SYS_ATOMIC_H__ */
