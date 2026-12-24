/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 *
 * Author: Krzysztof Frydryk <frydryk.krzysztof@intel.com>
 */

/**
 * \file include/sof/lib/cpu-clk-manager.h
 * \brief CPU clk manager definition
 * \author Krzysztof Frydryk <krzysztofx.frydryk@intel.com>
 */

#ifndef __SOF_LIB_CPU_CLK_MANAGER_H__
#define __SOF_LIB_CPU_CLK_MANAGER_H__

#include <stdint.h>
#include <zephyr/toolchain.h>

/*
 * The declared KCPS (kilo cycles per second) usage of the cores sets the
 * DSP clock. These are system calls: the IPC code, which runs in user
 * space with user-space LL, updates the usage when pipelines start and
 * stop. Only the SOF IPC thread may call them from user space.
 */

#if defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)

/**
 * \brief Declare KCPS usage on core
 *
 * Declare KCPS (kilo cycles per second) CPU usage on core and adjust
 * CPU clock according to sum of declared consumptions.
 *
 * Declared consumption can be negative in case of freeing CPS.
 *
 * @param core The core to which consumption should be pinned
 * @param kcps_delta declared usage. Can be negative.
 * @return 0 on success, negative error code otherwise.
 */
__syscall int core_kcps_adjust(int core, int kcps_delta);

/**
 * \brief Get KCPS usage on core
 *
 * Get declared KCPS usage on core
 *
 * @param core The core which consumption should be returned
 * @return KCPS usage of the core, or a negative error code.
 */
__syscall int core_kcps_get(int core);

/**
 * \brief Get the base KCPS usage of a running core
 *
 * @param core The core
 * @return Base KCPS usage of the core.
 */
__syscall unsigned int core_kcps_base(int core);

/**
 * \brief Get the KCPS of a core at its maximum clock
 *
 * @return KCPS of a core running at its maximum clock.
 */
__syscall unsigned int core_kcps_max(void);

#include <zephyr/syscalls/cpu-clk-manager.h>

#else

/* builds without the full Zephyr application, such as the unit tests */
int core_kcps_adjust(int core, int kcps_delta);
int core_kcps_get(int core);
unsigned int core_kcps_base(int core);
unsigned int core_kcps_max(void);

#endif

#endif /*__SOF_LIB_CPU_CLK_MANAGER_H__ */
