// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2018 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>
//         Rander Wang <rander.wang@intel.com>
//         Janusz Jankowski <janusz.jankowski@linux.intel.com>

#include <sof/lib/cycle.h>
#include <sof/kernel/lib/clk.h>
#include <sof/lib/memory.h>
#include <sof/lib/uuid.h>
#include <sof/kernel/platform.h>
#include <zephyr/spinlock.h>
#include <zephyr/logging/log.h>
#include <stdint.h>

LOG_MODULE_REGISTER(clock, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(clock);

static struct k_spinlock clk_lock;

static inline uint32_t clock_get_nearest_freq_idx(const struct freq_table *tab,
						  uint32_t size, uint32_t hz)
{
	uint32_t i;

	/* find lowest available frequency that is >= requested hz */
	for (i = 0; i < size; i++) {
		if (hz <= tab[i].freq)
			return i;
	}

	/* not found, so return max frequency */
	return size - 1;
}

uint32_t clock_get_freq(int clock)
{
	struct clock_info *clk_info = clocks_get() + clock;
	uint32_t freq = clk_info->freqs[clk_info->current_freq_idx].freq;

	return freq;
}

void clock_set_freq(int clock, uint32_t hz)
{
	struct clock_info *clk_info = clocks_get() + clock;
	uint32_t idx;
	k_spinlock_key_t key;

	/* atomic context for changing clocks */
	key = k_spin_lock(&clk_lock);

	/* get nearest frequency that is >= requested Hz */
	idx = clock_get_nearest_freq_idx(clk_info->freqs, clk_info->freqs_num,
					 hz);

	if (clk_info->current_freq_idx != idx &&
	    (!clk_info->set_freq ||
	     clk_info->set_freq(clock, idx) == 0)) {
		LOG_INF("clock %d set freq %dHz freq_idx %d old %d",
			clock, hz, idx, clk_info->current_freq_idx);

		/* update clock frequency */
		clk_info->current_freq_idx = idx;
	}

	k_spin_unlock(&clk_lock, key);
}
