// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation. All rights reserved.

/*
 * KCPS budget to DSP core clock selection: src/kernel/lib/cpu-clk-manager.c on
 * top of zephyr/lib/clk.c, with the performance states of the SoC replaced by
 * the table below.
 */

#include <zephyr/ztest.h>
#include <zephyr/cpu_freq/cpu_freq.h>
#include <sof/lib/cpu-clk-manager.h>
#include <errno.h>

#include <adsp_clk.h>

#define IPLL_HZ		393216000U
#define WOVCRO_HZ	38400000U

/* kcps that the low clock still covers, and the first value it does not */
#define WOVCRO_KCPS	(WOVCRO_HZ / 1000)

static const uint32_t ipll_hz = IPLL_HZ;
static const uint32_t wovcro_hz = WOVCRO_HZ;

/* Highest performance first, as in devicetree */
static const struct pstate state_ipll = { .config = &ipll_hz };
static const struct pstate state_wovcro = { .config = &wovcro_hz };
static const struct pstate *const all_states[] = { &state_ipll, &state_wovcro };

static size_t state_count;
static const struct pstate *current_state;
static int set_calls;
static int set_result;

size_t adsp_clock_pstates_get(const struct pstate *const **states)
{
	*states = all_states;

	return state_count;
}

uint32_t adsp_clock_pstate_frequency(const struct pstate *state)
{
	return *(const uint32_t *)state->config;
}

const struct pstate *adsp_clock_pstate_current(void)
{
	return current_state;
}

int cpu_freq_pstate_set(const struct pstate *state)
{
	set_calls++;

	if (set_result < 0)
		return set_result;

	current_state = state;

	return 0;
}

/* The unit test build has no system call layer, call the implementation */
int z_impl_core_kcps_adjust(int core, int kcps_delta);
int z_impl_core_kcps_get(int core);
unsigned int z_impl_core_kcps_max(void);

int core_kcps_adjust(int core, int kcps_delta)
{
	return z_impl_core_kcps_adjust(core, kcps_delta);
}

int core_kcps_get(int core)
{
	return z_impl_core_kcps_get(core);
}

unsigned int core_kcps_max(void)
{
	return z_impl_core_kcps_max();
}

static void cpu_clk_manager_before(void *fixture)
{
	ARG_UNUSED(fixture);

	state_count = ARRAY_SIZE(all_states);
	set_result = 0;

	/* the budget is static in the code under test, release what a test left */
	for (int core = 0; core < CONFIG_CORE_COUNT; core++)
		core_kcps_adjust(core, -core_kcps_get(core));

	current_state = &state_ipll;
	set_calls = 0;
}

ZTEST(cpu_clk_manager, test_max_freq_is_fastest_state)
{
	zassert_equal(cpu_clk_max_freq(), IPLL_HZ);

	zassert_equal(core_kcps_max(), IPLL_HZ / 1000);

	state_count = 0;
	zassert_equal(cpu_clk_max_freq(), 0);
}

ZTEST(cpu_clk_manager, test_current_freq)
{
	zassert_equal(cpu_clk_freq(), IPLL_HZ);

	current_state = NULL;
	zassert_equal(cpu_clk_freq(), 0);
}

ZTEST(cpu_clk_manager, test_slowest_sufficient_clock)
{
	/* the low clock exactly covers the demand */
	zassert_ok(core_kcps_adjust(0, WOVCRO_KCPS));
	zassert_equal_ptr(current_state, &state_wovcro);
	zassert_equal(cpu_clk_freq(), WOVCRO_HZ);

	zassert_ok(core_kcps_adjust(0, 1));
	zassert_equal_ptr(current_state, &state_ipll);

	zassert_ok(core_kcps_adjust(0, -1));
	zassert_equal_ptr(current_state, &state_wovcro);
	zassert_equal(set_calls, 3);
}

ZTEST(cpu_clk_manager, test_no_switch_when_state_unchanged)
{
	zassert_ok(core_kcps_adjust(0, WOVCRO_KCPS + 1));
	zassert_ok(core_kcps_adjust(0, 1000));
	zassert_equal_ptr(current_state, &state_ipll);
	zassert_equal(set_calls, 0);
}

ZTEST(cpu_clk_manager, test_busiest_core_selects_shared_clock)
{
	zassert_ok(core_kcps_adjust(0, 10000));
	zassert_equal_ptr(current_state, &state_wovcro);

	zassert_ok(core_kcps_adjust(1, WOVCRO_KCPS + 1));
	zassert_equal_ptr(current_state, &state_ipll);

	/* the other core still needs the fast clock */
	zassert_ok(core_kcps_adjust(0, -10000));
	zassert_equal_ptr(current_state, &state_ipll);

	zassert_ok(core_kcps_adjust(1, -(int)(WOVCRO_KCPS + 1)));
	zassert_equal_ptr(current_state, &state_wovcro);
	zassert_equal(core_kcps_get(0), 0);
	zassert_equal(core_kcps_get(1), 0);
}

ZTEST(cpu_clk_manager, test_demand_above_fastest_clock)
{
	current_state = &state_wovcro;

	zassert_ok(core_kcps_adjust(0, IPLL_HZ / 1000 + 1));
	zassert_equal_ptr(current_state, &state_ipll);
	zassert_equal(core_kcps_get(0), IPLL_HZ / 1000 + 1);
}

ZTEST(cpu_clk_manager, test_low_clock_not_available)
{
	/* only the first, fastest state is offered */
	state_count = 1;

	zassert_ok(core_kcps_adjust(0, 10000));
	zassert_equal_ptr(current_state, &state_ipll);
	zassert_equal(set_calls, 0);
}

ZTEST(cpu_clk_manager, test_no_states)
{
	state_count = 0;

	zassert_equal(core_kcps_adjust(0, 10000), -ENODEV);
	zassert_equal(set_calls, 0);
}

ZTEST(cpu_clk_manager, test_switch_failure_is_reported)
{
	set_result = -ETIMEDOUT;

	zassert_equal(core_kcps_adjust(0, 10000), -ETIMEDOUT);
	zassert_equal_ptr(current_state, &state_ipll);
	/* the budget is accounted even if the clock could not follow */
	zassert_equal(core_kcps_get(0), 10000);
}

ZTEST_SUITE(cpu_clk_manager, NULL, NULL, cpu_clk_manager_before, NULL, NULL);
