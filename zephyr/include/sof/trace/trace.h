// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Intel Corporation. All rights reserved.
//

#ifndef __SOF_TRACE_TRACE1_H__
#define __SOF_TRACE_TRACE1_H__

#ifndef ZEPHYR_INCLUDE_LOGGING_LOG_H_
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>
#endif

/* SOF trace header */
#include "../../../../src/include/sof/trace/trace.h"

struct timer;
/**
 * @brief Get high-resolution 64-bit hardware timer value for trace timestamping.
 * @param timer Pointer to hardware timer descriptor.
 * @return 64-bit current timer count.
 */
uint64_t platform_timer_get(struct timer *timer);

#endif /* __INCLUDE_TRACE__ */
