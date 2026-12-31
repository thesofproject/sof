// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2019 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@linux.intel.com>

/* Generic scheduler */

#include <rtos/alloc.h>
#include <sof/lib/cpu.h>
#include <sof/lib/cold.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/schedule.h>
#if CONFIG_SOF_USERSPACE_LL
#include <sof/schedule/ll_schedule_domain.h>
#endif
#include <rtos/task.h>
#include <ipc/topology.h>
#include <errno.h>
#include <stdint.h>
#include <ipc4/base_fw.h>

LOG_MODULE_REGISTER(schedule, CONFIG_SOF_LOG_LEVEL);


/* Kernel part of the generic scheduler: scheduler registration and task
 * initialisation. The rest is in src/schedule/schedule.c
 */

/*
 * The scheduler descriptors of user schedulers, including their ops, are
 * read by LL user threads but must not be written by them: put them in the
 * kernel RO area of the LL memory region. They are created by kernel threads
 * at boot and at secondary core bring-up and never freed.
 */
__cold static void *scheduler_alloc(struct k_heap *heap, size_t size)
{
#if CONFIG_SOF_USERSPACE_LL
	if (heap)
		return zephyr_ll_karea_alloc(ZEPHYR_LL_KAREA_RO, 0, size, 0);
#endif
	return sof_heap_alloc(heap, SOF_MEM_FLAG_KERNEL, size, 0);
}

__cold static void scheduler_register(struct schedule_data *scheduler)
{
	struct schedulers **sch = arch_schedulers_get();
	struct k_heap *heap = NULL;

	assert_can_be_cold();

	if (IS_ENABLED(CONFIG_SOF_USERSPACE_LL) && scheduler_is_user(scheduler->type)) {
		sch = arch_user_schedulers_get();
		heap = sof_sys_user_heap_get();
	}

	if (!*sch) {
		/* init schedulers list */
		*sch = scheduler_alloc(heap, sizeof(**sch));
		if (!*sch) {
			LOG_ERR("allocation failed");
			return;
		}
		memset(*sch, 0, sizeof(**sch));
		sys_dlist_init(&(*sch)->list);
	}

	sys_dlist_append(&(*sch)->list, &scheduler->list);

	if (heap)
		arch_user_schedulers_publish();
}

__cold void scheduler_init(int type, const struct scheduler_ops *ops, void *data)
{
	struct schedule_data *sch;
	struct k_heap *heap = NULL;

	assert_can_be_cold();

	if (IS_ENABLED(CONFIG_SOF_USERSPACE_LL) && scheduler_is_user(type))
		heap = sof_sys_user_heap_get();

	if (!ops || !ops->schedule_task || !ops->schedule_task_cancel ||
	    !ops->schedule_task_free)
		return;

	sch = scheduler_alloc(heap, sizeof(*sch));
	if (!sch) {
		LOG_ERR("allocation failed");
		k_panic();
	}
	memset(sch, 0, sizeof(*sch));
	sys_dnode_init(&sch->list);
	sch->type = type;
	sch->ops = ops;
	sch->data = data;

	scheduler_register(sch);
}

/*
 * Kernel code initialises its tasks here too, the DP and EDF tasks for
 * example, so this is kernel code. LL user threads call it as well, in
 * user mode: it only reads the scheduler lists, which they cannot write.
 */
int schedule_task_init(struct task *task,
		       const struct sof_uuid_entry *uid, uint16_t type,
		       int16_t priority, enum task_state (*run)(void *data),
		       void *data, uint16_t core, uint32_t flags)
{
	struct schedulers *schedulers;
	struct schedule_data *sch = NULL;
	sys_dnode_t *slist;

	if (type >= SOF_SCHEDULE_COUNT) {
		LOG_ERR("invalid task type");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_SOF_USERSPACE_LL) && scheduler_is_user(type))
		schedulers = *arch_user_schedulers_get_for_core(core);
	else
		schedulers = *arch_schedulers_get();

	if (!schedulers)
		return -ENODEV;

	task->sch = NULL;
	SYS_DLIST_FOR_EACH_NODE(&schedulers->list, slist) {
		sch = container_of(slist, struct schedule_data, list);
		if (type == sch->type) {
			task->sch = sch;
			break;
		}
	}

	if (!task->sch) {
		LOG_ERR("unable to bind scheduler to task %p (type %d)", task, type);
		return -ENODEV;
	}

	task->uid = uid;
	task->type = type;
	task->priority = priority;
	task->core = core;
	task->flags = flags;
	task->state = SOF_TASK_STATE_INIT;
	task->ops.run = run;
	task->data = data;

	return 0;
}
