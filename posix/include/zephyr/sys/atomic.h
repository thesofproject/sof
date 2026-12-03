/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Stub for <zephyr/sys/atomic.h> used by the non-Zephyr host builds (the host
 * library and the testbench), which compile the shared code against
 * posix/include. Zephyr builds, native_sim included, use the Zephyr header.
 *
 * The functions have the Zephyr names and return values: atomic_set(),
 * atomic_add() and atomic_sub() return the previous value.
 */

#ifndef __POSIX_ZEPHYR_SYS_ATOMIC_H__
#define __POSIX_ZEPHYR_SYS_ATOMIC_H__

#include <arch/atomic.h>
#include <stdint.h>

typedef int32_t atomic_val_t;

static inline atomic_val_t atomic_get(const atomic_t *target)
{
	return arch_atomic_read(target);
}

static inline atomic_val_t atomic_set(atomic_t *target, atomic_val_t value)
{
	return arch_atomic_swap(target, value);
}

static inline atomic_val_t atomic_add(atomic_t *target, atomic_val_t value)
{
	return arch_atomic_add(target, value);
}

static inline atomic_val_t atomic_sub(atomic_t *target, atomic_val_t value)
{
	return arch_atomic_sub(target, value);
}

#endif /* __POSIX_ZEPHYR_SYS_ATOMIC_H__ */
