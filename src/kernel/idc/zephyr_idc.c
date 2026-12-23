// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Intel Corporation. All rights reserved.

/*
 * Use P4WQ to implement IDC for SOF. We create a P4 work queue per core and
 * when the primary core sends a message to a secondary core, a work item from
 * a static per-core array is queued accordingly. The secondary core is then
 * woken up, it executes irc_handler(), which eventually calls idc_cmd() just
 * like in the native SOF case. One work item per secondary core is enough
 * because IDC on SOF is always synchronous, the primary core always waits for
 * secondary cores to complete operation, so no races can occur.
 *
 * Design:
 * - use K_P4WQ_ARRAY_DEFINE() to statically create one queue with one thread
 *	per DSP core.
 * - k_p4wq_submit()
 *	runs on primary CPU
 *	send tasks to other CPUs.
 */

#include <zephyr/kernel.h>
#include <zephyr/cache.h>

#include <zephyr/sys/p4wq.h>
#include <sof/kernel/rtos/idc.h>
#include <sof/init.h>
#include <sof/lib/cpu.h>
#include <sof/lib/memory.h>
#include <sof/ipc/common.h>
#include <sof/schedule/edf_schedule.h>
#include <rtos/alloc.h>
#include <rtos/spinlock.h>
#include <ipc/topology.h>
#include <sof/trace/trace.h>
#include <sof/lib/uuid.h>

#include <sof/debug/telemetry/performance_monitor.h>

LOG_MODULE_REGISTER(zephyr_idc, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(zephyr_idc);

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(zephyr_idc_tr, SOF_UUID(zephyr_idc_uuid), LOG_LEVEL_INFO);

/*
 * Inter-CPU communication is only used in
 * - IPC
 * - Notifier
 * - Power management (IDC_MSG_POWER_UP, IDC_MSG_POWER_DOWN)
 */

#if !CONFIG_MULTICORE || !defined(CONFIG_SMP)

void idc_init_thread(void)
{
}

int idc_send_msg(struct idc_msg *msg, uint32_t mode)
{
	return -ENOTSUP;
}

#else

K_P4WQ_ARRAY_DEFINE(q_zephyr_idc, CONFIG_CORE_COUNT, SOF_STACK_SIZE,
		    K_P4WQ_USER_CPU_MASK);

struct zephyr_idc_msg {
	struct k_p4wq_work work;
	struct idc_msg msg;
};

static void idc_handler(struct k_p4wq_work *work)
{
	struct zephyr_idc_msg *zmsg = container_of(work, struct zephyr_idc_msg, work);
	struct idc *idc = *idc_get();
	struct ipc *ipc = ipc_get();
	struct idc_msg *msg = &zmsg->msg;
	int payload = -1;
	k_spinlock_key_t key;

	__ASSERT_NO_MSG(!sys_cache_is_ptr_cached(msg));

	if (msg->size == sizeof(int)) {
		const int idc_handler_memcpy_err __unused =
			memcpy_s(&payload, sizeof(payload), msg->payload, msg->size);
		__ASSERT_NO_MSG(!idc_handler_memcpy_err);
	}

	idc->received_msg.core = msg->core;
	idc->received_msg.header = msg->header;
	idc->received_msg.extension = msg->extension;

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	/* Increment performance counters */
	io_perf_monitor_update_data(idc->io_perf_in_msg_count, 1);
#endif

	switch (msg->header) {
	case IDC_MSG_POWER_UP:
		/* Run the core initialisation? */
		secondary_core_init(sof_get());
		break;
	default:
		idc_cmd(&idc->received_msg);
		break;
	case IDC_MSG_IPC:
		idc_cmd(&idc->received_msg);
		/* Signal the host */
		key = k_spin_lock(&ipc_ks(ipc)->lock);
		ipc_ks(ipc)->task_mask &= ~IPC_TASK_SECONDARY_CORE;
		ipc_complete_cmd(ipc);
		k_spin_unlock(&ipc_ks(ipc)->lock, key);
	}
}

/*
 * Used for *target* CPUs, since the initiator (usually core 0) can launch
 * several IDC messages at once. Also we need 2 work items per target core,
 * because the p4wq thread might just have returned from the work handler, but
 * hasn't released the work buffer yet (hasn't set thread pointer to NULL).
 * Then submitting the same work item again can result in an assertion failure.
 */
static struct zephyr_idc_msg idc_work[CONFIG_CORE_COUNT * 2];
/* Protect the above array */
static K_MUTEX_DEFINE(idc_mutex);

static int idc_send_msg_kernel(struct idc_msg *msg, uint32_t mode)
{
	struct idc *idc = *idc_get();
	struct idc_payload *payload = idc_payload_get(idc, msg->core);
	unsigned int target_cpu = msg->core;
	struct zephyr_idc_msg *zmsg = idc_work + target_cpu * 2;
	struct idc_msg *msg_cp = &zmsg->msg;
	struct k_p4wq_work *work = &zmsg->work;
	int ret;
	int idc_send_memcpy_err __unused;

	if (!cpu_is_core_enabled(target_cpu)) {
		tr_err(&zephyr_idc_tr, "Core %u is down, cannot send IDC message", target_cpu);
		return -EACCES;
	}

	k_mutex_lock(&idc_mutex, K_FOREVER);

	if (unlikely(work->thread)) {
		/* See comment above the idc_work[] array. */
		zmsg++;
		work = &zmsg->work;
		msg_cp = &zmsg->msg;
	}

	idc_send_memcpy_err = memcpy_s(msg_cp, sizeof(*msg_cp), msg, sizeof(*msg));
	__ASSERT_NO_MSG(!idc_send_memcpy_err);

	/* Same priority as the IPC thread which is an EDF task and under Zephyr */
	work->priority = CONFIG_EDF_THREAD_PRIORITY;
	work->deadline = 0;
	work->handler = idc_handler;
	work->sync = mode == IDC_BLOCKING;

	if (msg->payload) {
		idc_send_memcpy_err = memcpy_s(payload->data, sizeof(payload->data),
					       msg->payload, msg->size);
		__ASSERT_NO_MSG(!idc_send_memcpy_err);

		/* Sending a message to another core, write back local payload cache */
		sys_cache_data_flush_range(payload->data, MIN(sizeof(payload->data), msg->size));
	}

	/* Temporarily store sender core ID */
	msg_cp->core = cpu_get_id();

	__ASSERT_NO_MSG(!sys_cache_is_ptr_cached(msg_cp));

	k_p4wq_submit(q_zephyr_idc + target_cpu, work);

	k_mutex_unlock(&idc_mutex);

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	/* Increment performance counters */
	io_perf_monitor_update_data(idc->io_perf_out_msg_count, 1);
#endif

	switch (mode) {
	case IDC_BLOCKING:
		ret = k_p4wq_wait(work, K_USEC(CONFIG_IDC_TIMEOUT_US));
		if (!ret)
			/* message was sent and executed successfully, get status code */
			ret = idc_msg_status_get(msg->core);
		break;
	case IDC_POWER_UP:
	case IDC_NON_BLOCKING:
	default:
		ret = 0;
	}

	return ret;
}

int idc_send_msg(struct idc_msg *msg, uint32_t mode)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	/*
	 * IDC uses kernel objects and data. User-space threads instead pass
	 * the message to the user-space IPC thread of the target core. Such
	 * messages are always processed synchronously.
	 */
	if (k_is_user_context())
		return ipc_user_xcore_send(msg);
#endif

	return idc_send_msg_kernel(msg, mode);
}

__cold void idc_init_thread(void)
{
	char thread_name[] = "idc_p4wq0";
	int cpu = cpu_get_id();

	assert_can_be_cold();

	k_p4wq_enable_static_thread(q_zephyr_idc + cpu,
				    _p4threads_q_zephyr_idc + cpu, BIT(cpu));

	thread_name[sizeof(thread_name) - 2] = '0' + cpu;
	k_thread_name_set(_p4threads_q_zephyr_idc + cpu, thread_name);
	/*
	 * Assign SOF system heap to the IDC thread. Otherwise by default it
	 * uses the Zephyr heap for DP stack allocation
	 */
	k_thread_heap_assign(_p4threads_q_zephyr_idc + cpu, sof_sys_heap_get());
}

#endif /* CONFIG_MULTICORE */
