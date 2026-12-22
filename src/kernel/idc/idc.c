// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Intel Corporation. All rights reserved.
//
// Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>

#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/kernel/idc.h>
#include <sof/kernel/ipc/driver.h>
#include <sof/ipc/msg.h>
#include <sof/ipc/topology.h>
#include <sof/ipc/schedule.h>
#include <sof/lib/cycle.h>
#include <rtos/alloc.h>
#include <sof/kernel/lib/clk.h>
#include <sof/lib/cpu.h>
#include <sof/lib/memory.h>
#include <sof/lib/notifier.h>
#include <sof/lib/uuid.h>
#include <sof/kernel/platform.h>
#include <sof/schedule/edf_schedule.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/schedule/schedule.h>
#include <rtos/task.h>
#include <zephyr/logging/log.h>
#include <ipc/header.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <errno.h>
#include <stdint.h>

#include <sof/debug/telemetry/performance_monitor.h>

LOG_MODULE_REGISTER(idc, CONFIG_SOF_LOG_LEVEL);

/** \brief IDC message payload per core. */
static struct idc_payload static_payload[CONFIG_CORE_COUNT];

SOF_DEFINE_REG_UUID(idc);

/* unused with Zephyr, generates no output */

/**
 * \brief Sets IDC command status after execution.
 * \param[in] status Status to be set.
 * \param[in] core Id of the core for this status.
 */
static void idc_msg_status_set(int status, uint32_t core)
{
	struct idc *idc = *idc_get();
	struct idc_payload *payload = idc_payload_get(idc, core);

	*(uint32_t *)payload->data = status;
}

/**
 * \brief Retrieves IDC command status after sending message.
 * \param[in] core Id of the core for this status.
 * \return Last IDC message status.
 */
int idc_msg_status_get(uint32_t core)
{
	struct idc *idc = *idc_get();
	struct idc_payload *payload = idc_payload_get(idc, core);

	return *(uint32_t *)payload->data;
}

/**
 * \brief Executes IDC IPC processing message.
 */
static void idc_ipc(void)
{
	struct ipc *ipc = ipc_get();

	ipc_cmd(ipc_ks(ipc)->comp_data);
}

static void idc_prepare_d0ix(void)
{
}

/**
 * \brief Executes IDC message based on type.
 * \param[in,out] msg Pointer to IDC message.
 */
void idc_cmd(struct idc_msg *msg)
{
	uint32_t type = iTS(msg->header);
	int ret = 0;

	switch (type) {
	case iTS(IDC_MSG_NOTIFY):
		notifier_notify_remote();
		break;
	case iTS(IDC_MSG_IPC):
		dbg_path_hot_start_watching();
		idc_ipc();
		dbg_path_hot_stop_watching();
		break;
	case iTS(IDC_MSG_BIND):
	case iTS(IDC_MSG_UNBIND):
	case iTS(IDC_MSG_GET_ATTRIBUTE):
	case iTS(IDC_MSG_FREE):
	case iTS(IDC_MSG_PARAMS):
	case iTS(IDC_MSG_PREPARE):
	case iTS(IDC_MSG_TRIGGER):
	case iTS(IDC_MSG_RESET):
	case iTS(IDC_MSG_PPL_STATE):
#ifdef CONFIG_SOF_USERSPACE_LL
		/*
		 * Kernel code does not run the component ops: the IPC user
		 * threads pass these messages to each other, see
		 * ipc_user_xcore_send().
		 */
		LOG_ERR("msg->header = %#x is for user threads", msg->header);
		ret = -EINVAL;
#else
		ret = idc_cmd_comp(msg, idc_payload_get(*idc_get(), cpu_get_id()));
#endif
		break;
	case iTS(IDC_MSG_PREPARE_D0ix):
		idc_prepare_d0ix();
		break;
	default:
		LOG_ERR("invalid msg->header = %u",
		       msg->header);
	}

	idc_msg_status_set(ret, cpu_get_id());
}

/* Runs on each CPU */
__cold int idc_init(void)
{
	struct idc **idc = idc_get();

	assert_can_be_cold();

	LOG_DBG("entry");

	/* initialize idc data */
	(*idc)->payload = static_payload;

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	struct io_perf_data_item init_data = {IO_PERF_IDC_ID,
					      cpu_get_id(),
					      IO_PERF_INPUT_DIRECTION,
					      IO_PERF_POWERED_UP_ENABLED,
					      IO_PERF_D0IX_POWER_MODE,
					      0, 0, 0 };
	io_perf_monitor_init_data(&(*idc)->io_perf_in_msg_count, &init_data);
	init_data.direction = IO_PERF_OUTPUT_DIRECTION;
	io_perf_monitor_init_data(&(*idc)->io_perf_out_msg_count, &init_data);
#endif

	/* process task */
	idc_init_thread();

	return 0;
}
