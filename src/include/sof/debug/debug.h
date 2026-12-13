/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2016 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *         Keyon Jie <yang.jie@linux.intel.com>
 */

/**
 * \file include/sof/debug/debug.h
 * \brief Firmware ready debug capability flags.
 * \ingroup debug_stream_api
 */

#ifndef __SOF_DEBUG_DEBUG_H__
#define __SOF_DEBUG_DEBUG_H__

#include <sof/common.h>
#include <rtos/panic.h>
#include <rtos/cache.h>
#include <sof/lib/cpu.h>
#include <rtos/sof.h>
#include <rtos/string.h>
#include <ipc/info.h>
#include <ipc/trace.h>

#include <stddef.h>
#include <stdint.h>

#if CONFIG_DEBUG
/** Firmware ready flags describing debug capabilities (build flags) */
#define DEBUG_SET_FW_READY_FLAGS SOF_IPC_INFO_BUILD
#else
#define DEBUG_SET_FW_READY_FLAGS 0
#endif

#endif /* __SOF_DEBUG_DEBUG_H__ */
