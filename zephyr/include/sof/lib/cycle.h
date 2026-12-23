/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

/**
 * \file zephyr/include/sof/lib/cycle.h
 * \brief 64-bit hardware cycle counter for kernel and user-space code
 */

#ifndef __SOF_LIB_CYCLE_H__
#define __SOF_LIB_CYCLE_H__

#include <stdint.h>
#include <zephyr/kernel.h>

/*
 * sof_cycle_get_64() is a system call: the hardware timer that
 * k_cycle_get_64() reads, such as the Intel ADSP wall clock registers, is
 * not mapped for user threads. The DAI timestamps given to the host must
 * be in hardware timer cycles, so user-space code can't use
 * k_uptime_ticks() for them instead. In supervisor context, and in
 * builds without user space, the call is the inline z_impl body.
 */
#if defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
__syscall uint64_t sof_cycle_get_64(void);

static inline uint64_t z_impl_sof_cycle_get_64(void)
#else
static inline uint64_t sof_cycle_get_64(void)
#endif
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER))
		return k_cycle_get_64();
	else
		return k_ticks_to_cyc_floor64(k_uptime_ticks());
}

#if defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
#include <zephyr/syscalls/cycle.h>
#endif

#endif /* __SOF_LIB_CYCLE_H__ */
