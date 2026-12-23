/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 */

/**
 * @file rtos/timer.h
 * @brief RTOS cycle counter, hardware timer, and timestamp utilities.
 * @ingroup rtos_api
 */

#ifndef __ZEPHYR_RTOS_TIMER_H__
#define __ZEPHYR_RTOS_TIMER_H__

#include <stdint.h>
#include <zephyr/kernel.h>
#include <sof/lib/cpu.h>
#include <sof/lib/cycle.h>
#include <rtos/sof.h>

struct comp_dev;
struct sof_ipc_stream_posn;

/* get timestamp for host stream DMA position */
void platform_host_timestamp(struct comp_dev *host,
			     struct sof_ipc_stream_posn *posn);

/* get timestamp for DAI stream DMA position */
void platform_dai_timestamp(struct comp_dev *dai,
			    struct sof_ipc_stream_posn *posn);

/* get current wallclock for componnent */
void platform_dai_wallclock(struct comp_dev *dai, uint64_t *wallclock);

#endif /* __ZEPHYR_RTOS_TIMER_H__ */
