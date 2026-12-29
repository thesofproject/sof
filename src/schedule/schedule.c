// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2019 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@linux.intel.com>

/* Generic scheduler */

#include <sof/lib/alloc.h>
#include <sof/lib/cpu.h>
#include <sof/lib/cold.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/schedule.h>
#include <sof/schedule/task.h>
#include <ipc/topology.h>
#include <errno.h>
#include <stdint.h>
#include <ipc4/base_fw.h>

LOG_MODULE_REGISTER(schedule, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(schedule);

/* unused with Zephyr, generates no output */

/* Scheduler registration, which runs in kernel mode, is in
 * src/kernel/schedule/schedule-kernel.c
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

/* Locks for the list here should be held by the caller,
 * as different schedulers use different locks
 */
void scheduler_get_task_info(struct scheduler_props *scheduler_props,
			     uint32_t *data_off_size,
			     sys_dlist_t *tasks)
{
	/* TODO
	 * - container_of(tlist, struct task, list)->uid->id could possibly be used as task id,
	 *   but currently accessing it crashes, so setting the value to 0 for now
	 */
	struct task_props *task_props;
	sys_dnode_t *tlist;

	scheduler_props->core_id = cpu_get_id();
	scheduler_props->task_count = 0;
	*data_off_size += sizeof(*scheduler_props);

	task_props = (struct task_props *)((uint8_t *)scheduler_props + sizeof(*scheduler_props));
	SYS_DLIST_FOR_EACH_NODE(tasks, tlist) {
		/* Fill SchedulerProps */
		scheduler_props->task_count++;

		/* Fill TaskProps */
		task_props->task_id = 0;

		/* Left unimplemented */
		task_props->module_instance_count = 0;

		/* TODO: after module instances are implemented, remember to increase
		 * data_off_size and the offset to next task_props by the amount of
		 * module instances included
		 */
		*data_off_size += sizeof(*task_props);
		task_props++;
	}
}
