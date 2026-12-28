// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2025 Intel Corporation. All rights reserved.
//
// Author: Adrian Warecki <adrian.warecki@intel.com>
//

#include <stdint.h>
#include <sof/common.h>
#include <zephyr/sys/dlist.h>
#include <sof/ipc/notification_pool.h>

#include <zephyr/llext/symbol.h>

#define NOTIFICATION_POOL_MAX_PAYLOAD_SIZE	80	/* Covers IPC4 resource & module events */
#define NOTIFICATION_POOL_MAX_DEPTH		8	/* Maximum number of notifications
							 * in the pool
							 */

LOG_MODULE_REGISTER(notification_pool, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(notification_pool);

/* unused with Zephyr, generates no output */

struct ipc_notif_pool_item {
	struct ipc_msg msg;
	uint32_t payload[DIV_ROUND_UP(NOTIFICATION_POOL_MAX_PAYLOAD_SIZE, sizeof(uint32_t))];
};

static sys_dlist_t pool_free_list = SYS_DLIST_STATIC_INIT(&pool_free_list);
static struct k_spinlock pool_free_list_lock;
static int pool_depth;

static void ipc_notif_free(struct ipc_msg *msg)
{
	struct ipc_notif_pool_item *item = container_of(msg, struct ipc_notif_pool_item, msg);
	k_spinlock_key_t key;

	key = k_spin_lock(&pool_free_list_lock);
	sys_dlist_append(&pool_free_list, &item->msg.list);
	k_spin_unlock(&pool_free_list_lock, key);
}

static struct ipc_msg *ipc_notif_new(size_t size)
{
	struct ipc_notif_pool_item *item;

	item = rzalloc(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, sizeof(*item));
	if (!item) {
		LOG_ERR("Unable to allocate memory for notification message");
		return NULL;
	}

	sys_dnode_init(&item->msg.list);
	item->msg.tx_data = item->payload;
	item->msg.tx_size = size;
	item->msg.callback = ipc_notif_free;
	return &item->msg;
}

struct ipc_msg *ipc_notification_pool_get(size_t size)
{
	struct ipc_notif_pool_item *item;
	k_spinlock_key_t key;
	struct ipc_msg *new_msg;

	if (size > NOTIFICATION_POOL_MAX_PAYLOAD_SIZE) {
		LOG_ERR("Requested size %zu exceeds maximum payload size %u",
		       size, NOTIFICATION_POOL_MAX_PAYLOAD_SIZE);
		return NULL;
	}

	/* check if we have a free message */
	key = k_spin_lock(&pool_free_list_lock);
	if (sys_dlist_is_empty(&pool_free_list)) {
		/* allocate a new message */
		if (pool_depth >= NOTIFICATION_POOL_MAX_DEPTH) {
			k_spin_unlock(&pool_free_list_lock, key);
			LOG_ERR("Pool depth exceeded");
			return NULL;
		}
		++pool_depth;
		k_spin_unlock(&pool_free_list_lock, key);

		new_msg = ipc_notif_new(size);
		if (!new_msg) {
			key = k_spin_lock(&pool_free_list_lock);
			--pool_depth;
			k_spin_unlock(&pool_free_list_lock, key);
		}
		return new_msg;
	}

	/* take the first free message */
	item = CONTAINER_OF(sys_dlist_peek_head(&pool_free_list), struct ipc_notif_pool_item, msg.list);
	sys_dlist_remove(&item->msg.list);
	k_spin_unlock(&pool_free_list_lock, key);

	item->msg.tx_size = size;
	return &item->msg;
}

