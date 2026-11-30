/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#ifndef __ZEPHYR_RTOS_WAIT_H__
#define __ZEPHYR_RTOS_WAIT_H__

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/kernel.h>

int poll_for_register_delay(uint32_t reg, uint32_t mask,
			    uint32_t val, uint64_t us);

/* TODO: this is tmp used by some IMX IPC drivers that have not transitioned
 * to Zephyr. To be removed after drivers migrated to Zephyr. It's xtensa only too.
 */
static inline void wait_for_interrupt(int level)
{
	__asm__ volatile("waiti 0");
}

#endif /* __ZEPHYR_RTOS_WAIT_H__ */
