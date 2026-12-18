// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Intel Corporation. All rights reserved.
//
// Author: Guennadi Liakhovetski <guennadi.liakhovetski@linux.intel.com>

#include <sof/list.h>
#include <rtos/spinlock.h>
#include <rtos/symbol.h>
#include <sof/audio/component.h>
#include <rtos/interrupt.h>
#include <sof/lib/memory.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/schedule/zephyr_ll.h>
#include <sof/schedule/schedule.h>
#include <rtos/task.h>
#include <sof/lib/perf_cnt.h>
#include <zephyr/kernel.h>
#include <ipc/header.h>
#include <ipc4/base_fw.h>
#include <sof/debug/telemetry/telemetry.h>

LOG_MODULE_DECLARE(ll_schedule, CONFIG_SOF_LOG_LEVEL);

/* Kernel part of the Zephyr LL scheduler: the scheduler initialization, the task
 * semaphore syscalls and the access grants to the scheduler objects. The rest is in
 * src/schedule/zephyr_ll.c
 */

#if CONFIG_SOF_USERSPACE_LL
/*
 * Kernel-only copy of zephyr_ll_locks[]. That array is writable by user
 * threads, so kernel code granting access to the locks must use this copy,
 * otherwise a user thread could make it grant access to any kernel object.
 */
static struct k_mutex *zephyr_ll_klocks[CONFIG_CORE_COUNT];

/*
 * Kernel-only copy of the per-core scheduler pointers. The scheduler data
 * is in the kernel RW area of the LL region, which LL user threads can
 * write, so kernel code may only read plain values from it, never pointers.
 */
static struct zephyr_ll *zephyr_ll_ksch[CONFIG_CORE_COUNT];
#endif

#if CONFIG_DYNAMIC_OBJECTS
static struct list_item zephyr_ll_task_sem_list = LIST_INIT(zephyr_ll_task_sem_list);

struct zephyr_ll_task_sem {
	struct task *task;
	struct k_sem *sem;
	struct list_item list;
};

/*
 * The syscall validators pass in pdata that they read once from user memory
 * and validated, so these helpers must not read task->priv_data again.
 */
static int zephyr_ll_task_sem_alloc_pdata(struct task *task, struct zephyr_ll_pdata *pdata)
{
	struct zephyr_ll_task_sem *ts = rmalloc(SOF_MEM_FLAG_COHERENT, sizeof(*ts));

	if (!ts)
		return -ENOMEM;

	ts->sem = k_object_alloc(K_OBJ_SEM);
	if (!ts->sem) {
		rfree(ts);
		return -ENOMEM;
	}

	k_sem_init(ts->sem, 0, 1);

#if CONFIG_SOF_USERSPACE_LL
	/*
	 * The per-task semaphore is signalled from zephyr_ll_task_done(),
	 * which runs in the (unprivileged) LL scheduler thread when a task is
	 * freed while it is still running. k_object_alloc() only grants access
	 * to the calling thread (the IPC handler that creates the task), so the
	 * LL thread must be granted access explicitly, otherwise its
	 * k_sem_give() traps with a userspace permission fault.
	 *
	 * Resolve the LL thread from kernel-only per-core state keyed by the
	 * task's target core; never traverse the user-accessible scheduler or
	 * domain objects from privileged context.
	 */
	struct k_thread *ll_tid = zephyr_domain_thread_tid_for_core(task->core);

	if (ll_tid)
		k_thread_access_grant(ll_tid, ts->sem);
#endif /* CONFIG_SOF_USERSPACE_LL */

	ts->task = task;
	pdata->sem_p = ts->sem;
	/* List is protected by IPC serialization */
	list_item_append(&ts->list, &zephyr_ll_task_sem_list);

	return 0;
}

int z_impl_zephyr_ll_task_sem_alloc(struct task *task)
{
	return zephyr_ll_task_sem_alloc_pdata(task, task->priv_data);
}

static int zephyr_ll_task_sem_free_pdata(struct task *task, struct zephyr_ll_pdata *pdata)
{
	struct list_item *list;
	struct zephyr_ll_task_sem *ts;
	bool found = false;

	/* List is protected by IPC serialization */
	list_for_item(list, &zephyr_ll_task_sem_list) {
		ts = container_of(list, struct zephyr_ll_task_sem, list);
		if (ts->task == task) {
			found = true;
			break;
		}
	}

	if (!found)
		return -ENOENT;

	if (pdata->sem_p != ts->sem)
		return -EINVAL;

	list_item_del(list);
	k_object_free(ts->sem);
	rfree(ts);

	return 0;
}

int z_impl_zephyr_ll_task_sem_free(struct task *task)
{
	return zephyr_ll_task_sem_free_pdata(task, task->priv_data);
}

#ifdef CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>
/*
 * Read task->priv_data exactly once. The task lives in user memory and a
 * thread on another core can change the pointer after it has been checked.
 *
 * @return validated pdata pointer, or NULL if the task has none
 */
static struct zephyr_ll_pdata *zephyr_ll_task_pdata_vrfy(struct task *task)
{
	struct zephyr_ll_pdata *pdata;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(task, sizeof(*task)));
	K_OOPS(k_usermode_from_copy(&pdata, &task->priv_data, sizeof(pdata)));
	if (pdata)
		K_OOPS(K_SYSCALL_MEMORY_WRITE(pdata, sizeof(*pdata)));

	return pdata;
}

static inline int z_vrfy_zephyr_ll_task_sem_alloc(struct task *task)
{
	struct zephyr_ll_pdata *pdata;

	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	if (!task)
		return -EINVAL;
	pdata = zephyr_ll_task_pdata_vrfy(task);
	if (!pdata)
		return -EINVAL;

	return zephyr_ll_task_sem_alloc_pdata(task, pdata);
}
#include <zephyr/syscalls/zephyr_ll_task_sem_alloc_mrsh.c>

static inline int z_vrfy_zephyr_ll_task_sem_free(struct task *task)
{
	struct zephyr_ll_pdata *pdata;

	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	if (!task)
		return -EINVAL;
	pdata = zephyr_ll_task_pdata_vrfy(task);
	if (!pdata)
		return -EINVAL;

	return zephyr_ll_task_sem_free_pdata(task, pdata);
}
#include <zephyr/syscalls/zephyr_ll_task_sem_free_mrsh.c>
#endif /* CONFIG_USERSPACE */
#endif /* CONFIG_DYNAMIC_OBJECTS */

#if CONFIG_SOF_USERSPACE_LL
struct k_thread *zephyr_ll_thread_init(unsigned int core)
{
	struct k_thread *thread;

	__ASSERT_NO_MSG(!k_is_user_context());

	if (core >= CONFIG_CORE_COUNT || !zephyr_ll_klocks[core])
		return NULL;

	/*
	 * Privileged setup (thread creation, timer, access grants) from
	 * kernel-only per-core state. The scheduler, its domain and the
	 * domain threads are in memory that LL user threads can write, so
	 * they are not read here.
	 */
	thread = zephyr_domain_thread_create(core);
	if (!thread) {
		tr_err(&ll_tr, "cannot create the LL thread of core %u", core);
		return NULL;
	}

	k_thread_access_grant(thread, zephyr_ll_klocks[core]);

	tr_dbg(&ll_tr, "granted access to lock %p for thread %p", zephyr_ll_klocks[core],
	       thread);

	return thread;
}

/*
 * The base firmware handler runs in kernel mode. The LL task list and the
 * scheduler lock are in memory that LL user threads can write, so instead
 * of walking the list under the lock, take the task count once and bound
 * the reply by it. The reply has no other task data than the count.
 */
void scheduler_get_task_info_ll(struct scheduler_props *scheduler_props,
				uint32_t *data_off_size)
{
	struct task_props *task_props = (struct task_props *)(scheduler_props + 1);
	unsigned int core = cpu_get_id();
	struct zephyr_ll *sch = zephyr_ll_ksch[core];
	uint32_t used = *data_off_size + sizeof(*scheduler_props);
	uint32_t max_tasks = 0;
	uint32_t count = 0;
	uint32_t i;

	scheduler_props->processing_domain = COMP_PROCESSING_DOMAIN_LL;
	scheduler_props->core_id = core;

	/* keep half of the rest of the reply for the schedulers after this one */
	if (used < SOF_IPC_MSG_MAX_SIZE)
		max_tasks = (SOF_IPC_MSG_MAX_SIZE - used) / 2 / sizeof(*task_props);

	if (sch) {
		/* a single read, the bound must hold for the value used */
		count = *(volatile unsigned int *)&sch->n_tasks;
		count = MIN(count, max_tasks);
	}

	scheduler_props->task_count = count;
	*data_off_size = used;

	for (i = 0; i < count; i++) {
		task_props[i].task_id = 0;
		task_props[i].module_instance_count = 0;
		*data_off_size += sizeof(*task_props);
	}
}

void user_ll_grant_access(struct k_thread *thread, int core)
{
	__ASSERT_NO_MSG(core < CONFIG_CORE_COUNT && zephyr_ll_klocks[core] != NULL);

	k_thread_access_grant(thread, zephyr_ll_klocks[core]);
}
#endif /* CONFIG_SOF_USERSPACE_LL */

#if CONFIG_SOF_BOOT_TEST_STANDALONE || CONFIG_LIBRARY
static void zephyr_ll_scheduler_free(void *data)
{
	struct zephyr_ll *sch = data;
	unsigned int n_tasks = sch->n_tasks;

	zephyr_ll_assert_core(sch);

	if (n_tasks)
		tr_err(&ll_tr, "%u tasks are still active!", n_tasks);

#if CONFIG_SOF_USERSPACE_LL
	/* sch is user-writable, use the kernel-only state of the calling core */
	unsigned int core = cpu_get_id();
	struct k_mutex *lock = zephyr_ll_klocks[core];

	zephyr_ll_locks[core] = NULL;
	zephyr_ll_klocks[core] = NULL;
	zephyr_ll_ksch[core] = NULL;
	k_object_free(lock);

	zephyr_domain_thread_destroy(core, n_tasks);
#endif
	zephyr_ll_free(sch);
}
#endif /* CONFIG_SOF_BOOT_TEST_STANDALONE || CONFIG_LIBRARY */

static const struct scheduler_ops zephyr_ll_ops = {
	.schedule_task		= zephyr_ll_task_schedule,
	.schedule_task_before	= zephyr_ll_task_schedule_before,
	.schedule_task_after	= zephyr_ll_task_schedule_after,
	.schedule_task_free	= zephyr_ll_task_free,
	.schedule_task_cancel	= zephyr_ll_task_cancel,
#if CONFIG_SOF_BOOT_TEST_STANDALONE || CONFIG_LIBRARY
	.scheduler_free		= zephyr_ll_scheduler_free,
#endif
};

/* TODO: low-power mode clock support */
/* Runs on each core during initialisation with the same domain argument */
__cold int zephyr_ll_scheduler_init(struct ll_schedule_domain *domain)
{
	struct zephyr_ll *sch;
	int core = cpu_get_id();

	assert_can_be_cold();

	tr_dbg(&ll_tr, "init on core %d", core);

	/* initialize per-core scheduler private data */
#if CONFIG_SOF_USERSPACE_LL
	sch = zephyr_ll_karea_alloc(ZEPHYR_LL_KAREA_RW, SOF_MEM_FLAG_COHERENT, sizeof(*sch), 0);
#else
	sch = sof_heap_alloc(sof_sys_heap_get(), SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
			     sizeof(*sch), 0);
#endif
	if (!sch) {
		tr_err(&ll_tr, "allocation failed");
		return -ENOMEM;
	}

	memset(sch, 0, sizeof(*sch));

	list_init(&sch->tasks);
	sch->ll_domain = domain;
	sch->core = core;
	sch->n_tasks = 0;

#if CONFIG_SOF_USERSPACE_LL
	/* Allocate mutex dynamically for userspace access */
	sch->lock = k_object_alloc(K_OBJ_MUTEX);
	if (!sch->lock) {
		tr_err(&ll_tr, "mutex allocation failed");
		zephyr_ll_free(sch);
		return -ENOMEM;
	}
	__ASSERT_NO_MSG(core < CONFIG_CORE_COUNT && zephyr_ll_locks[core] == NULL);
	zephyr_ll_locks[core] = sch->lock;
	zephyr_ll_klocks[core] = sch->lock;
	zephyr_ll_ksch[core] = sch;
	k_mutex_init(sch->lock);

	tr_dbg(&ll_tr, "ll-scheduler init done, sch %p sch->lock %p", sch, sch->lock);
#endif

	scheduler_init(domain->type, &zephyr_ll_ops, sch);

	return 0;
}
