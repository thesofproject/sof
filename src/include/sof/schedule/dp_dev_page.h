/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * With SCHEDULER_DP_DEV_PAGE the component of a DP module is in a page of the
 * DP area of the LL region, see zephyr_ll_dp_page_alloc(), which the module's
 * DP memory domain maps read-only. The page also holds the objects of the
 * module's DP task that the LL and IPC user threads use to reach the DP
 * thread, and a copy of the driver of the component, which the DP thread can
 * read when the driver itself is in memory it doesn't map. The kernel sets
 * them when it creates the task, and the module cannot change them, unlike
 * the task memory, which is in the module's region.
 *
 * The kernel also links the page into the DP scheduler data of the core, so
 * the DP scheduler in the LL and IPC user threads finds the DP tasks from
 * there and not through the task memory. It still reads and writes the task
 * state in task memory, through the pointers here: that memory is shared with
 * the DP thread, its values are only data.
 */

#ifndef __SOF_SCHEDULE_DP_DEV_PAGE_H__
#define __SOF_SCHEDULE_DP_DEV_PAGE_H__

#include <sof/audio/component.h>
#include <sof/common.h>
#include <sof/list.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if CONFIG_SOF_USERSPACE_APPLICATION && CONFIG_SOF_ZEPHYR_LL_DP_AREA_SIZE && \
	CONFIG_SOF_VREGIONS && !CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP
#define SCHEDULER_DP_DEV_PAGE 1
#else
#define SCHEDULER_DP_DEV_PAGE 0
#endif

struct k_event;
struct k_thread;
struct ipc4_flat;
struct task;
struct task_dp_pdata;

struct scheduler_dp_dev_page {
	struct comp_dev dev;		/**< the component, first */
	struct comp_driver drv;		/**< copy of its driver, for the DP thread */
	struct k_event *event;		/**< event of the DP thread */
	struct k_thread *thread;	/**< the DP thread */
	struct ipc4_flat *flat;		/**< IPC parameters, in task memory */
	struct task *task;		/**< the DP task, in task memory */
	struct task_dp_pdata *pdata;	/**< its private data, in task memory */
	struct list_item list;		/**< in struct scheduler_dp_data pages */
	uint16_t core;			/**< core of the DP thread */
	bool scheduled;			/**< see scheduler_dp_task_shedule() */
};

/**
 * @brief Get the DP area page of a component.
 * @param[in] dev The component, which the caller holds.
 * @return The page for the component of a DP module, NULL if it has none.
 */
static inline const struct scheduler_dp_dev_page *
scheduler_dp_dev_page(const struct comp_dev *dev)
{
#if SCHEDULER_DP_DEV_PAGE
	if (dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP)
		return container_of(dev, struct scheduler_dp_dev_page, dev);
#endif
	return NULL;
}

#endif /* __SOF_SCHEDULE_DP_DEV_PAGE_H__ */
