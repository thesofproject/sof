// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Krzysztof Frydryk <frydryk.krzysztof@intel.com>

#include <zephyr/spinlock.h>
#include <rtos/sof.h>
#include <stdint.h>
#include <sof/lib/cpu-clk-manager.h>
#include <rtos/clk.h>
#include <sof/lib/cpu.h>
#include <sof/math/numbers.h>
#include <errno.h>
#include <zephyr/sys/util.h>

/* CPS budget data */
static struct kcps_budget_data {
	/* uncache only */
	int kcps_consumption[CONFIG_CORE_COUNT];	/* Sum of declared consumptions on core */
	struct k_spinlock lock;
} kcps_data;

#ifndef CONFIG_SOF_ZEPHYR_CPU_FREQ
static int request_freq_change(unsigned int core, int freq)
{
	int current_freq;
	int selected_freq_id;
	struct clock_info *clk;

	clk = clocks_get() + core;

	for (selected_freq_id = 0; selected_freq_id < clk->freqs_num; selected_freq_id++) {
		if (freq < clk->freqs[selected_freq_id].freq)
			break;
	}

	/* if no entry was larger than the requested frequency the loop ends with
	 * selected_freq_id == clk->freqs_num; clamp to the last valid entry
	 * before indexing
	 */
	if (selected_freq_id == clk->freqs_num)
		selected_freq_id = clk->freqs_num - 1;

	/* don't change clock frequency if already using proper clock */
	current_freq = clock_get_freq(core);
	if (clk->freqs[selected_freq_id].freq != current_freq)
		clock_set_freq(core, freq);

	return 0;
}
#endif /* CONFIG_SOF_ZEPHYR_CPU_FREQ */

static int max_core_consumption(void)
{
	int result = 0;
	unsigned int core;

	for (core = 0; core < CONFIG_CORE_COUNT; core++)
		result = MAX(result, kcps_data.kcps_consumption[core]);

	return result;
}

int z_impl_core_kcps_adjust(int adjusted_core_id, int kcps_delta)
{
	k_spinlock_key_t key;
	int freq;
	int ret = 0;

	if (adjusted_core_id < 0 || adjusted_core_id >= CONFIG_CORE_COUNT)
		return -EINVAL;

	key = k_spin_lock(&kcps_data.lock);
	kcps_data.kcps_consumption[adjusted_core_id] += kcps_delta;

	/* set clock according to maximum requested mcps budget */
	freq = max_core_consumption();

#ifdef CONFIG_SOF_ZEPHYR_CPU_FREQ
	/* All cores share the clock. Convert kcps to cps. */
	ret = cpu_clk_request(MIN((uint32_t)MAX(freq, 0) * 1000, cpu_clk_max_freq()));
#else
	for (unsigned int core_id = 0; core_id < CONFIG_CORE_COUNT; core_id++) {
		/* Convert kcps to cps */
		ret = request_freq_change(core_id, MIN(freq * 1000, CLK_MAX_CPU_HZ));
		if (ret < 0)
			break;
	}
#endif

	k_spin_unlock(&kcps_data.lock, key);

	return ret;
}

int z_impl_core_kcps_get(int core)
{
	k_spinlock_key_t key;
	int ret;

	if (core < 0 || core >= CONFIG_CORE_COUNT)
		return -EINVAL;

	key = k_spin_lock(&kcps_data.lock);
	ret = kcps_data.kcps_consumption[core];
	k_spin_unlock(&kcps_data.lock, key);
	return ret;
}

unsigned int z_impl_core_kcps_base(int core)
{
	return core == PLATFORM_PRIMARY_CORE_ID ? PRIMARY_CORE_BASE_CPS_USAGE :
		SECONDARY_CORE_BASE_CPS_USAGE;
}

unsigned int z_impl_core_kcps_max(void)
{
#ifdef CONFIG_SOF_ZEPHYR_CPU_FREQ
	return cpu_clk_max_freq() / 1000;
#else
	return CLK_MAX_CPU_HZ / 1000;
#endif
}

#ifdef CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

/* only the IPC thread updates the budget, when pipelines start and stop */
int z_vrfy_core_kcps_adjust(int core, int kcps_delta)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);
	K_OOPS(core < 0 || core >= CONFIG_CORE_COUNT);

	return z_impl_core_kcps_adjust(core, kcps_delta);
}
#include <zephyr/syscalls/core_kcps_adjust_mrsh.c>

int z_vrfy_core_kcps_get(int core)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);
	K_OOPS(core < 0 || core >= CONFIG_CORE_COUNT);

	return z_impl_core_kcps_get(core);
}
#include <zephyr/syscalls/core_kcps_get_mrsh.c>

unsigned int z_vrfy_core_kcps_base(int core)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	return z_impl_core_kcps_base(core);
}
#include <zephyr/syscalls/core_kcps_base_mrsh.c>

unsigned int z_vrfy_core_kcps_max(void)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	return z_impl_core_kcps_max();
}
#include <zephyr/syscalls/core_kcps_max_mrsh.c>
#endif /* CONFIG_USERSPACE */
