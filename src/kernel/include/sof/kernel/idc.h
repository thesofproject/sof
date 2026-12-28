/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2018 Intel Corporation. All rights reserved.
 *
 * Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>
 */

/**
 * \file sof/kernel/idc.h
 * \brief IDC header file
 * \authors Tomasz Lauda <tomasz.lauda@linux.intel.com>
 */

#ifndef __ZEPHYR_RTOS_IDC_H__
#define __ZEPHYR_RTOS_IDC_H__

#include <stdint.h>
#include <sof/lib/cache.h>
#include <sof/ipc/idc_msg.h>

#include <sof/debug/telemetry/performance_monitor.h>

/** \brief ROM wake version parsed by ROM during core wake up. */
#define IDC_ROM_WAKE_VERSION	0x2

/** \brief IDC power up message. */
#define IDC_MSG_POWER_UP	(IDC_TYPE(0x1) | \
					IDC_HEADER(IDC_ROM_WAKE_VERSION))

/** \brief Max IDC message payload size in bytes. */
#define IDC_MAX_PAYLOAD_SIZE	(DCACHE_LINE_SIZE * 2)

/**
 * \brief IDC message payload.
 *
 * Placed in coherent (SHARED_DATA) memory and shared across cores.
 */
struct idc_payload {
	uint8_t data[IDC_MAX_PAYLOAD_SIZE];
} __aligned(DCACHE_LINE_SIZE);

/** \brief IDC data. */
struct idc {
	struct idc_msg received_msg;	/**< received message */
	struct idc_payload *payload;
#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	/* io performance measurement */
	struct io_perf_data_item *io_perf_in_msg_count;
	struct io_perf_data_item *io_perf_out_msg_count;
#endif
};

static inline struct idc_payload *idc_payload_get(struct idc *idc,
						  uint32_t core)
{
	return idc->payload + core;
}

void idc_cmd(struct idc_msg *msg);

int idc_msg_status_get(uint32_t core);

int idc_init(void);

void idc_init_thread(void);

struct idc **idc_get(void);

#endif /* __ZEPHYR_RTOS_IDC_H__ */
