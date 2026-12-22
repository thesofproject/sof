// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>

#include <sof/common.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <sof/ipc/idc_msg.h>
#include <rtos/alloc.h>
#include <rtos/cache.h>
#include <sof/lib/cpu.h>
#include <sof/lib/memory.h>
#include <sof/lib/notifier.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <rtos/sof.h>
#include <zephyr/llext/symbol.h>
#include <ipc/topology.h>
#include <stdint.h>

LOG_MODULE_REGISTER(notifier, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(notifier);

/* unused with Zephyr, generates no output */

static struct notify_data notify_data_shared[CONFIG_CORE_COUNT];

struct callback_handle {
	void *receiver;
	void *caller;
	void (*cb)(void *arg, enum notify_id, void *data);
	sys_dnode_t list;
	uint32_t num_registrations;
};

int notifier_register(void *receiver, void *caller, enum notify_id type,
		      void (*cb)(void *arg, enum notify_id type, void *data))
{
	struct notify *notify = *arch_notify_get();
	struct callback_handle *handle;
	k_spinlock_key_t key;
	int ret = 0;

	__ASSERT_NO_MSG((unsigned int)type < NOTIFIER_ID_COUNT);

	key = k_spin_lock(&notify->lock);

	handle = rzalloc(SOF_MEM_FLAG_USER, sizeof(*handle));

	if (!handle) {
		LOG_ERR("callback handle allocation failed.");
		ret = -ENOMEM;
		goto out;
	}

	handle->receiver = receiver;
	handle->caller = caller;
	handle->cb = cb;
	handle->num_registrations = 1;

	sys_dlist_prepend(&notify->list[type], &handle->list);

out:
	k_spin_unlock(&notify->lock, key);
	return ret;
}
EXPORT_SYMBOL(notifier_register);

void notifier_unregister(void *receiver, void *caller, enum notify_id type)
{
	struct notify *notify = *arch_notify_get();
	sys_dnode_t *wlist;
	sys_dnode_t *tlist;
	struct callback_handle *handle;
	k_spinlock_key_t key;

	__ASSERT_NO_MSG((unsigned int)type < NOTIFIER_ID_COUNT);

	key = k_spin_lock(&notify->lock);

	/*
	 * Unregister all matching callbacks
	 * If receiver is NULL, unregister all callbacks with matching callers
	 * If caller is NULL, unregister all callbacks with matching receivers
	 *
	 * Event producer might force unregister all receivers by passing
	 * receiver NULL
	 * Event consumer might unregister from all callers by passing caller
	 * NULL
	 */
	SYS_DLIST_FOR_EACH_NODE_SAFE(&notify->list[type], wlist, tlist) {
		handle = container_of(wlist, struct callback_handle, list);
		if ((!receiver || handle->receiver == receiver) &&
		    (!caller || handle->caller == caller)) {
			if (!--handle->num_registrations) {
				sys_dlist_remove(&handle->list);
				rfree(handle);
			}
		}
	}

	k_spin_unlock(&notify->lock, key);
}
EXPORT_SYMBOL(notifier_unregister);

void notifier_unregister_all(void *receiver, void *caller)
{
	int i;

	for (i = 0; i < NOTIFIER_ID_COUNT; i++)
		notifier_unregister(receiver, caller, i);
}

static void notifier_notify(const void *caller, enum notify_id type, void *data)
{
	struct notify *notify = *arch_notify_get();
	sys_dnode_t *wlist;
	sys_dnode_t *tlist;
	struct callback_handle *handle;

	/* iterate through notifiers and send event to
	 * interested clients
	 */
	SYS_DLIST_FOR_EACH_NODE_SAFE(&notify->list[type], wlist, tlist) {
		handle = container_of(wlist, struct callback_handle, list);
		if (!caller || !handle->caller || handle->caller == caller)
			handle->cb(handle->receiver, type, data);
	}
}

void notifier_notify_remote(void)
{
	struct notify *notify = *arch_notify_get();
	struct notify_data *notify_data = notify_data_get() + cpu_get_id();

	if (!sys_dlist_is_empty(&notify->list[notify_data->type])) {
		sys_cache_data_invd_range((void *)notify_data->data,
					  notify_data->data_size);
		notifier_notify(notify_data->caller, notify_data->type,
				notify_data->data);
	}

}

void notifier_event(const void *caller, enum notify_id type, uint32_t core_mask,
		    void *data, uint32_t data_size)
{
	struct notify_data *notify_data;
	struct idc_msg notify_msg = { IDC_MSG_NOTIFY, IDC_MSG_NOTIFY_EXT };
	int i;

	/* notify selected targets */
	for (i = 0; i < CONFIG_CORE_COUNT; i++) {
		if (core_mask & NOTIFIER_TARGET_CORE_MASK(i)) {
			if (i == cpu_get_id()) {
				notifier_notify(caller, type, data);
			} else if (cpu_is_core_enabled(i)) {
				notify_msg.core = i;
				notify_data = notify_data_get() + i;
				notify_data->caller = caller;
				notify_data->type = type;

				/* NOTE: for transcore events, payload has to
				 * be allocated on heap, not on stack
				 */
				notify_data->data = data;
				notify_data->data_size = data_size;

				sys_cache_data_flush_range((void *)
							   notify_data->data, data_size);

				idc_send_msg_kernel(&notify_msg, IDC_NON_BLOCKING);
			}
		}
	}
}

__cold void init_system_notify(struct sof *sof)
{
	struct notify **notify = arch_notify_get();
	int i;

	assert_can_be_cold();

	*notify = rzalloc(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
			  sizeof(**notify));
	if (!*notify) {
		LOG_ERR("allocation failed");
		k_panic();
	}

	for (i = 0; i < NOTIFIER_ID_COUNT; i++)
		sys_dlist_init(&(*notify)->list[i]);

	if (cpu_get_id() == PLATFORM_PRIMARY_CORE_ID)
		sof->notify_data = notify_data_shared;
}

void free_system_notify(void)
{
}
