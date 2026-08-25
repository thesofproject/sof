/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2024 NXP
 */

#ifdef __SOF_PLATFORM_H__

#ifndef __PLATFORM_PLATFORM_H__
#define __PLATFORM_PLATFORM_H__

/* refers to M7 core clock - one core, one clock */
#define PLATFORM_DEFAULT_CLOCK 0

#define HOST_PAGE_SIZE 4096

/* local buffer size of DMA tracing (also used by the IPC4 trace-xfer helper) */
#define DMA_TRACE_LOCAL_SIZE	HOST_PAGE_SIZE

#define PLATFORM_PAGE_TABLE_SIZE 256

/* WAKEUP domain MU7 side B */
#define PLATFORM_IPC_INTERRUPT 207

#endif /* __PLATFORM_PLATFORM_H__ */

#else

#error "This file shouldn't be included from outside of sof/kernel/platform.h"

#endif /* __SOF_PLATFORM_H__ */
