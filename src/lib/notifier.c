// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>

#include <sof/common.h>
#include <rtos/panic.h>
#include <rtos/idc_msg.h>
#include <rtos/alloc.h>
#include <rtos/cache.h>
#include <rtos/string.h>
#include <sof/lib/cpu.h>
#include <sof/lib/memory.h>
#include <sof/lib/notifier.h>
#include <sof/lib/uuid.h>
#include <sof/list.h>
#include <rtos/sof.h>
#include <rtos/symbol.h>
#include <ipc/topology.h>
#include <stdint.h>
#ifdef __ZEPHYR__
#include <zephyr/kernel.h>
#endif

LOG_MODULE_REGISTER(notifier, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(notifier);

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(nt_tr, SOF_UUID(notifier_uuid), LOG_LEVEL_INFO);

static struct notify_data notify_data_shared[CONFIG_CORE_COUNT];

struct callback_handle {
	void *receiver;
	void *caller;
	void (*cb)(void *arg, enum notify_id, void *data);
	struct list_item list;
	uint32_t num_registrations;
};

int notifier_register(void *receiver, void *caller, enum notify_id type,
		      void (*cb)(void *arg, enum notify_id type, void *data))
{
	struct notify *notify = *arch_notify_get();
	struct callback_handle *handle;
	k_spinlock_key_t key;
	int ret = 0;

	assert((unsigned int)type < NOTIFIER_ID_COUNT);

	key = k_spin_lock(&notify->lock);

	handle = rzalloc(SOF_MEM_FLAG_USER, sizeof(*handle));

	if (!handle) {
		tr_err(&nt_tr, "callback handle allocation failed.");
		ret = -ENOMEM;
		goto out;
	}

	handle->receiver = receiver;
	handle->caller = caller;
	handle->cb = cb;
	handle->num_registrations = 1;

	list_item_prepend(&handle->list, &notify->list[type]);

out:
	k_spin_unlock(&notify->lock, key);
	return ret;
}
EXPORT_SYMBOL(notifier_register);

void notifier_unregister(void *receiver, void *caller, enum notify_id type)
{
	struct notify *notify = *arch_notify_get();
	struct list_item *wlist;
	struct list_item *tlist;
	struct callback_handle *handle;
	k_spinlock_key_t key;

	assert((unsigned int)type < NOTIFIER_ID_COUNT);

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
	list_for_item_safe(wlist, tlist, &notify->list[type]) {
		handle = container_of(wlist, struct callback_handle, list);
		if ((!receiver || handle->receiver == receiver) &&
		    (!caller || handle->caller == caller)) {
			if (!--handle->num_registrations) {
				list_item_del(&handle->list);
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
	struct list_item *wlist;
	struct list_item *tlist;
	struct callback_handle *handle;

	/* iterate through notifiers and send event to
	 * interested clients
	 */
	list_for_item_safe(wlist, tlist, &notify->list[type]) {
		handle = container_of(wlist, struct callback_handle, list);
		if (!caller || !handle->caller || handle->caller == caller)
			handle->cb(handle->receiver, type, data);
	}
}

void notifier_notify_remote(void)
{
	struct notify *notify = *arch_notify_get();
	struct notify_data *notify_data = notify_data_get() + cpu_get_id();

	if (!list_is_empty(&notify->list[notify_data->type])) {
		sys_cache_data_invd_range((void *)notify_data->data,
					  notify_data->data_size);
		notifier_notify(notify_data->caller, notify_data->type,
				notify_data->data);
	}

}

/* Send an event to the listeners on the cores in core_mask, except skip_core */
static void notifier_send(const void *caller, enum notify_id type, uint32_t core_mask,
			  int skip_core, void *data, uint32_t data_size)
{
	struct notify_data *notify_data;
	struct idc_msg notify_msg = { IDC_MSG_NOTIFY, IDC_MSG_NOTIFY_EXT };
	int i;

	for (i = 0; i < CONFIG_CORE_COUNT; i++) {
		if (i == skip_core || !(core_mask & NOTIFIER_TARGET_CORE_MASK(i)))
			continue;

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

			sys_cache_data_flush_range((void *)notify_data->data, data_size);

			/*
			 * Wait until the target has handled the event:
			 * notify_data of a core is shared by all its
			 * events, so the next event would overwrite it.
			 */
			idc_send_msg(&notify_msg, IDC_BLOCKING);
		}
	}
}

#if defined(__ZEPHYR__) && CONFIG_MULTICORE && !CONFIG_SOF_USERSPACE_LL
/*
 * An LL thread, or any other cooperative thread, must not wait for another
 * core: while it waits, lower priority threads run, for example the IPC
 * thread, which can then change the pipelines that the LL thread is
 * processing. The events it sends to other cores are queued with a copy of
 * their data and sent by a work queue thread, with a lower priority, once the
 * cooperative thread has finished.
 */
#define NOTIFY_DEFER_DATA_MAX	32
#define NOTIFY_DEFER_DEPTH	8
#define NOTIFY_DEFER_STACK_SIZE	2048

struct notify_deferred {
	const void *caller;
	enum notify_id type;
	uint32_t core_mask;
	int src_core;
	uint32_t data_size;
	uint8_t data[NOTIFY_DEFER_DATA_MAX] __aligned(8);
};

K_MSGQ_DEFINE(notify_defer_q, sizeof(struct notify_deferred), NOTIFY_DEFER_DEPTH, 8);
/* the event being sent, static so that the target cores can read its data */
static struct notify_deferred notify_defer_cur;
static K_THREAD_STACK_DEFINE(notify_defer_stack, NOTIFY_DEFER_STACK_SIZE);
static struct k_work_q notify_defer_wq;
static struct k_work notify_defer_work;

static void notify_defer_fn(struct k_work *work)
{
	while (!k_msgq_get(&notify_defer_q, &notify_defer_cur, K_NO_WAIT))
		notifier_send(notify_defer_cur.caller, notify_defer_cur.type,
			      notify_defer_cur.core_mask, notify_defer_cur.src_core,
			      notify_defer_cur.data, notify_defer_cur.data_size);
}

static bool notifier_defer(const void *caller, enum notify_id type, uint32_t core_mask,
			   void *data, uint32_t data_size)
{
	struct notify_deferred e = {
		.caller = caller,
		.type = type,
		.core_mask = core_mask,
		.src_core = cpu_get_id(),
		.data_size = data_size,
	};

	if (k_is_in_isr() || k_thread_priority_get(k_current_get()) >= 0)
		return false;

	if (data_size > sizeof(e.data)) {
		tr_err(&nt_tr, "event %d data %u too big to defer, sending now", type, data_size);
		return false;
	}

	if (data_size)
		memcpy_s(e.data, sizeof(e.data), data, data_size);

	if (k_msgq_put(&notify_defer_q, &e, K_NO_WAIT)) {
		tr_err(&nt_tr, "deferred event queue full, sending event %d now", type);
		return false;
	}

	k_work_submit_to_queue(&notify_defer_wq, &notify_defer_work);
	return true;
}

static void notifier_defer_init(void)
{
	k_work_init(&notify_defer_work, notify_defer_fn);
	k_work_queue_start(&notify_defer_wq, notify_defer_stack,
			   K_THREAD_STACK_SIZEOF(notify_defer_stack),
			   CONFIG_EDF_THREAD_PRIORITY, NULL);
	k_thread_name_set(k_work_queue_thread_get(&notify_defer_wq), "notify_defer");
}
#else
static bool notifier_defer(const void *caller, enum notify_id type, uint32_t core_mask,
			   void *data, uint32_t data_size)
{
	return false;
}

static void notifier_defer_init(void)
{
}
#endif

void notifier_event(const void *caller, enum notify_id type, uint32_t core_mask,
		    void *data, uint32_t data_size)
{
	uint32_t remote_mask = core_mask & ~NOTIFIER_TARGET_CORE_MASK(cpu_get_id());

	/* the listeners on this core are notified at once */
	if (core_mask & NOTIFIER_TARGET_CORE_MASK(cpu_get_id()))
		notifier_notify(caller, type, data);

	if (remote_mask && !notifier_defer(caller, type, remote_mask, data, data_size))
		notifier_send(caller, type, remote_mask, cpu_get_id(), data, data_size);
}

__cold void init_system_notify(struct sof *sof)
{
	struct notify **notify = arch_notify_get();
	int i;

	assert_can_be_cold();

	*notify = rzalloc(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
			  sizeof(**notify));
	if (!*notify) {
		tr_err(&nt_tr, "allocation failed");
		sof_panic(SOF_IPC_PANIC_IPC);
	}

	for (i = 0; i < NOTIFIER_ID_COUNT; i++)
		list_init(&(*notify)->list[i]);

	if (cpu_get_id() == PLATFORM_PRIMARY_CORE_ID) {
		sof->notify_data = notify_data_shared;
		notifier_defer_init();
	}
}

void free_system_notify(void)
{
}
