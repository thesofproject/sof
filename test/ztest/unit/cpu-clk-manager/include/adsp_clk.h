/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 */

/*
 * Stand-in for the Intel ADSP SoC header of Zephyr: the performance state
 * interface used by zephyr/lib/clk.c, implemented by the test.
 */

#ifndef __TEST_ADSP_CLK_H__
#define __TEST_ADSP_CLK_H__

#include <stddef.h>
#include <stdint.h>

struct pstate;

size_t adsp_clock_pstates_get(const struct pstate *const **states);
uint32_t adsp_clock_pstate_frequency(const struct pstate *state);
const struct pstate *adsp_clock_pstate_current(void);

#endif /* __TEST_ADSP_CLK_H__ */
