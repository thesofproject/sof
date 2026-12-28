/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 */

/**
 * @file sof/kernel/lib/clk.h
 * @brief RTOS DSP clock frequency management interfaces.
 * @ingroup rtos_api
 */

#ifndef __SOF_KERNEL_LIB_CLK_H__
#define __SOF_KERNEL_LIB_CLK_H__

#ifndef CONFIG_SOF_ZEPHYR_NO_SOF_CLOCK

#include <zephyr/kernel.h>

#define __SOF_LIB_CLK_H__
#include <platform/lib/clk.h>

/* TODO: most of the below is tied to the CLK drivers that need wrapped */
#include <rtos/sof.h>
#include <stdbool.h>
#include <stdint.h>

struct freq_table {
	uint32_t freq;
	uint32_t ticks_per_msec;
};

struct clock_info {
	uint32_t freqs_num;
	const struct freq_table *freqs;
	uint32_t default_freq_idx;
	uint32_t current_freq_idx;
	uint32_t lowest_freq_idx;	/* lowest possible clock */

	/* persistent change clock value in active state, caller must hold clk_lock */
	int (*set_freq)(int clock, int freq_idx);
};

uint32_t clock_get_freq(int clock);

void clock_set_freq(int clock, uint32_t hz);

static inline struct clock_info *clocks_get(void)
{
	return sof_get()->clocks;
}

#endif /* CONFIG_SOF_ZEPHYR_NO_SOF_CLOCK */

#endif /* __SOF_KERNEL_LIB_CLK_H__ */
