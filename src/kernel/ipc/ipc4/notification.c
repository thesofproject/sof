// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2023 Intel Corporation. All rights reserved.
 *
 * Author: Piotr Makaruk <piotr.makaruk@intel.com>
 *	   Adrian Warecki <adrian.warecki@intel.com>
 */

#include <sof/common.h>
#include <sof/ipc/msg.h>
#include <stdbool.h>
#include <ipc4/header.h>
#include <ipc4/module.h>
#include <ipc4/notification.h>
#include <sof/ipc/notification_pool.h>
#include <rtos/atomic.h>
#include <rtos/symbol.h>

#ifdef __ZEPHYR__
#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#endif

static uint32_t notification_mask = 0xFFFFFFFF;

static bool is_notif_filtered_out(uint32_t event_type)
{
	uint32_t notif_idx;

	switch (event_type) {
	case SOF_IPC4_GATEWAY_UNDERRUN_DETECTED:
		notif_idx = IPC4_UNDERRUN_AT_GATEWAY_NOTIFICATION_MASK_IDX;
		break;
	case SOF_IPC4_MIXER_UNDERRUN_DETECTED:
		notif_idx = IPC4_UNDERRUN_AT_MIXER_NOTIFICATION_MASK_IDX;
		break;
	case SOF_IPC4_GATEWAY_OVERRUN_DETECTED:
		notif_idx = IPC4_OVERRUN_AT_GATEWAY_NOTIFICATION_MASK_IDX;
		break;
	default:
		return false;
	}

	return (notification_mask & BIT(notif_idx)) == 0;
}

bool z_impl_send_resource_notif(uint32_t resource_id, uint32_t event_type,
				uint32_t resource_type, void *data, uint32_t data_size)
{
	struct ipc_msg *msg;

	if (is_notif_filtered_out(event_type))
		return true; //silently ignore

	msg = ipc_notification_pool_get(IPC4_RESOURCE_EVENT_SIZE);
	if (!msg)
		return false;

	struct ipc4_resource_event_data_notification *notif = msg->tx_data;
	union ipc4_notification_header header;

	header.r.notif_type = SOF_IPC4_NOTIFY_RESOURCE_EVENT;
	header.r.type = SOF_IPC4_GLB_NOTIFICATION;
	header.r.rsp = SOF_IPC4_MESSAGE_DIR_MSG_REQUEST;
	header.r.msg_tgt = SOF_IPC4_MESSAGE_TARGET_FW_GEN_MSG;
	msg->header = header.dat;

	notif->resource_id = resource_id;
	notif->event_type = event_type;
	notif->resource_type = resource_type;
	memset(&notif->event_data, 0, sizeof(notif->event_data));
	if (data && data_size) {
		int ret = memcpy_s(&notif->event_data, sizeof(notif->event_data), data, data_size);

		if (ret) {
			/* Most likely a simple coding mistake:
			 * Using a data type that is not included in the event_data union.
			 * Return true to prevent an infinite re-try loop in non-debug builds
			 */
			__ASSERT_NO_MSG(false);
			return true;
		}
	}

	ipc_msg_send(msg, msg->tx_data, false);

	return true;
}

void ipc4_update_notification_mask(uint32_t ntfy_mask, uint32_t enabled_mask)
{
	notification_mask &= enabled_mask | (~ntfy_mask);
	notification_mask |= enabled_mask & ntfy_mask;
}

bool z_impl_send_module_notif_msg(uint16_t module_id, uint16_t instance_id,
				  uint32_t event_id, const void *data, uint32_t data_size)
{
	struct sof_ipc4_notify_module_data *mod_data;
	union ipc4_notification_header header;
	struct ipc_msg *msg;
	size_t total_size;

	if ((!data && data_size) || (data && !data_size))
		return false;

	if (data_size > SOF_IPC_MSG_MAX_SIZE - sizeof(*mod_data))
		return false;

	total_size = sizeof(*mod_data) + data_size;
	msg = ipc_notification_pool_get(total_size);
	if (!msg)
		return false;

	header.dat = 0;
	header.r.notif_type = SOF_IPC4_MODULE_NOTIFICATION;
	header.r.type = SOF_IPC4_GLB_NOTIFICATION;
	header.r.rsp = SOF_IPC4_MESSAGE_DIR_MSG_REQUEST;
	header.r.msg_tgt = SOF_IPC4_MESSAGE_TARGET_FW_GEN_MSG;
	msg->header = header.dat;
	msg->extension = 0;

	mod_data = msg->tx_data;
	mod_data->instance_id = instance_id;
	mod_data->module_id = module_id;
	mod_data->event_id = event_id;
	mod_data->event_data_size = data_size;
	if (data && data_size)
		memcpy_s(mod_data->event_data, data_size, data, data_size);

	ipc_msg_send(msg, msg->tx_data, false);
	return true;
}
EXPORT_SYMBOL(z_impl_send_module_notif_msg);

static atomic_t g_ultrasound_presence;

void z_impl_ultrasound_set_presence(bool present)
{
	atomic_set(&g_ultrasound_presence, present ? 1 : 0);
}
EXPORT_SYMBOL(z_impl_ultrasound_set_presence);

bool z_impl_ultrasound_get_presence(void)
{
	return atomic_read(&g_ultrasound_presence) != 0;
}
EXPORT_SYMBOL(z_impl_ultrasound_get_presence);

#ifdef CONFIG_USERSPACE
static inline bool z_vrfy_send_resource_notif(uint32_t resource_id, uint32_t event_type,
					      uint32_t resource_type, void *data,
					      uint32_t data_size)
{
	/*
	 * No caller check: DP threads report module processing errors with
	 * this, see dp_task_run(). The kernel picks the message, the caller
	 * only passes scalars and a bounded payload.
	 */

	/* Validate event_type is a known resource event */
	K_OOPS(K_SYSCALL_VERIFY(event_type < SOF_IPC4_INVALID_RESOURCE_EVENT_TYPE));

	/* Validate resource_type is a known resource type */
	K_OOPS(K_SYSCALL_VERIFY(resource_type < SOF_IPC4_INVALID_RESOURCE_TYPE));

	/* data and data_size must be consistent */
	K_OOPS(K_SYSCALL_VERIFY((!data && !data_size) || (data && data_size)));

	/* Payload must fit in the event_data union and the IPC message */
	K_OOPS(K_SYSCALL_VERIFY(data_size <= sizeof(union ipc4_resource_event_data)));
	K_OOPS(K_SYSCALL_VERIFY(data_size <= SOF_IPC_MSG_MAX_SIZE));

	if (data && data_size)
		K_OOPS(K_SYSCALL_MEMORY_READ(data, data_size));

	return z_impl_send_resource_notif(resource_id, event_type, resource_type, data, data_size);
}
#include <zephyr/syscalls/send_resource_notif_mrsh.c>

static inline bool z_vrfy_send_module_notif_msg(uint16_t module_id, uint16_t instance_id,
						uint32_t event_id, const void *data,
						uint32_t data_size)
{
	/* data and data_size must be consistent */
	K_OOPS(K_SYSCALL_VERIFY((!data && !data_size) || (data && data_size)));

	/* Payload must fit in an IPC4 module notification message without overflow */
	K_OOPS(K_SYSCALL_VERIFY(data_size <=
				SOF_IPC_MSG_MAX_SIZE - sizeof(struct sof_ipc4_notify_module_data)));

	if (data && data_size)
		K_OOPS(K_SYSCALL_MEMORY_READ(data, data_size));

	return z_impl_send_module_notif_msg(module_id, instance_id, event_id, data, data_size);
}
#include <zephyr/syscalls/send_module_notif_msg_mrsh.c>

static inline void z_vrfy_ultrasound_set_presence(bool present)
{
	z_impl_ultrasound_set_presence(present);
}
#include <zephyr/syscalls/ultrasound_set_presence_mrsh.c>

static inline bool z_vrfy_ultrasound_get_presence(void)
{
	return z_impl_ultrasound_get_presence();
}
#include <zephyr/syscalls/ultrasound_get_presence_mrsh.c>
#endif /* CONFIG_USERSPACE */
