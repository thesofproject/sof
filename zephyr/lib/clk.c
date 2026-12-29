// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Janusz Jankowski <janusz.jankowski@linux.intel.com>

/*
 * DSP core clock of the Intel ACE platforms. The clocks are Zephyr performance
 * states described in devicetree, see sof/lib/cpu-clk-manager.h.
 */

#include <sof/lib/cpu-clk-manager.h>
#include <sof/common.h>
#include <errno.h>
#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <adsp_clk.h>

LOG_MODULE_REGISTER(clock, CONFIG_SOF_LOG_LEVEL);

uint32_t cpu_clk_max_freq(void)
{
	const struct pstate *const *states;
	size_t count = adsp_clock_pstates_get(&states);
	uint32_t max_freq = 0;
	size_t i;

	for (i = 0; i < count; i++)
		max_freq = MAX(max_freq, adsp_clock_pstate_frequency(states[i]));

	return max_freq;
}

uint32_t cpu_clk_freq(void)
{
	const struct pstate *state = adsp_clock_pstate_current();

	return state ? adsp_clock_pstate_frequency(state) : 0;
}

int cpu_clk_request(uint32_t hz)
{
	const struct pstate *const *states;
	size_t count = adsp_clock_pstates_get(&states);
	const struct pstate *selected = NULL;
	const struct pstate *fastest = NULL;
	uint32_t selected_freq = 0;
	uint32_t fastest_freq = 0;
	uint32_t freq;
	size_t i;
	int ret;

	for (i = 0; i < count; i++) {
		freq = adsp_clock_pstate_frequency(states[i]);

		if (!fastest || freq > fastest_freq) {
			fastest = states[i];
			fastest_freq = freq;
		}

		/* the slowest clock that is fast enough */
		if (freq >= hz && (!selected || freq < selected_freq)) {
			selected = states[i];
			selected_freq = freq;
		}
	}

	if (!selected) {
		selected = fastest;
		selected_freq = fastest_freq;
	}

	if (!selected)
		return -ENODEV;

	if (selected == adsp_clock_pstate_current())
		return 0;

	ret = cpu_freq_pstate_set(selected);
	if (ret < 0) {
		LOG_ERR("core clock: selecting %u Hz for %u Hz failed: %d", selected_freq, hz, ret);
		return ret;
	}

	LOG_INF("core clock: %u Hz selected for %u Hz", selected_freq, hz);

	return 0;
}
