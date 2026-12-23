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
#include <sof/schedule/ll_schedule.h>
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
#if CONFIG_SOF_USERSPACE_LL
/*
 * The per-task semaphores come from a static pool, not from k_object_alloc().
 * LL and IPC user threads on any core take and give them and can call the
 * free system call at any time, so a freed semaphore object could still
 * have a user thread pending on it. Pool semaphores are never freed: a
 * returned one is reset, which wakes any thread still waiting on it. The
 * owner table and its lock are kernel-only, and the pool bounds the number
 * of kernel objects that user threads can claim.
 */
#define ZEPHYR_LL_TASK_SEM_INIT(i, _) \
	Z_SEM_INITIALIZER(zephyr_ll_task_sems[i], 0, 1)

STRUCT_SECTION_ITERABLE_ARRAY(k_sem, zephyr_ll_task_sems, CONFIG_SOF_ZEPHYR_LL_TASK_SEMS) = {
	LISTIFY(CONFIG_SOF_ZEPHYR_LL_TASK_SEMS, ZEPHYR_LL_TASK_SEM_INIT, (,))
};

static struct task *zephyr_ll_task_sem_owner[CONFIG_SOF_ZEPHYR_LL_TASK_SEMS];
static struct k_spinlock zephyr_ll_task_sem_lock;

void zephyr_ll_task_sems_grant(struct k_thread *thread)
{
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_ZEPHYR_LL_TASK_SEMS; i++)
		k_object_access_grant(&zephyr_ll_task_sems[i], thread);
}

/*
 * The syscall validators pass in pdata that they read once from user memory
 * and validated, so these helpers must not read task->priv_data again.
 */
static int zephyr_ll_task_sem_alloc_pdata(struct task *task, struct zephyr_ll_pdata *pdata)
{
	k_spinlock_key_t key = k_spin_lock(&zephyr_ll_task_sem_lock);
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_ZEPHYR_LL_TASK_SEMS; i++)
		if (!zephyr_ll_task_sem_owner[i]) {
			zephyr_ll_task_sem_owner[i] = task;
			break;
		}

	k_spin_unlock(&zephyr_ll_task_sem_lock, key);

	if (i == CONFIG_SOF_ZEPHYR_LL_TASK_SEMS) {
		tr_err(&ll_tr, "no LL task semaphore left");
		return -ENOMEM;
	}

	/* count 0, wakes a thread that still waits on the previous owner */
	k_sem_reset(&zephyr_ll_task_sems[i]);
	pdata->sem_p = &zephyr_ll_task_sems[i];

	return 0;
}

static int zephyr_ll_task_sem_free_pdata(struct task *task, struct zephyr_ll_pdata *pdata)
{
	k_spinlock_key_t key = k_spin_lock(&zephyr_ll_task_sem_lock);
	unsigned int i;
	int ret = -ENOENT;

	for (i = 0; i < CONFIG_SOF_ZEPHYR_LL_TASK_SEMS; i++)
		if (zephyr_ll_task_sem_owner[i] == task) {
			ret = pdata->sem_p == &zephyr_ll_task_sems[i] ? 0 : -EINVAL;
			break;
		}

	if (!ret)
		zephyr_ll_task_sem_owner[i] = NULL;

	k_spin_unlock(&zephyr_ll_task_sem_lock, key);

	/*
	 * No reset here: another core can take the slot as soon as it is
	 * released, and a late reset would disturb the new owner. The
	 * semaphore is reset when it is handed out again.
	 */
	return ret;
}

int zephyr_ll_task_init_kernel(struct task *task, const struct sof_uuid_entry *uid,
			       enum task_state (*run)(void *data), void *data, uint16_t core)
{
	struct schedulers **schedulers = arch_user_schedulers_get_for_core(core);
	struct zephyr_ll_pdata *pdata;
	struct schedule_data *sch = NULL;
	struct list_item *slist;
	int ret;

	__ASSERT_NO_MSG(!k_is_user_context());

	if (core >= CONFIG_CORE_COUNT || !schedulers || !*schedulers)
		return -ENODEV;

	/* the kernel copy of the scheduler list, its entries are read-only to users */
	list_for_item(slist, &(*schedulers)->list) {
		struct schedule_data *s = container_of(slist, struct schedule_data, list);

		if (s->type == SOF_SCHEDULE_LL_TIMER) {
			sch = s;
			break;
		}
	}

	if (!sch)
		return -ENODEV;

	/*
	 * The task and its data are in the kernel RW area, which LL user
	 * threads can write, so they are only written here, never read back.
	 */
	pdata = zephyr_ll_karea_alloc(ZEPHYR_LL_KAREA_RW, SOF_MEM_FLAG_COHERENT,
				      sizeof(*pdata), 0);
	if (!pdata)
		return -ENOMEM;

	memset(pdata, 0, sizeof(*pdata));
	ret = zephyr_ll_task_sem_alloc_pdata(task, pdata);
	if (ret < 0)
		return ret;

	memset(task, 0, sizeof(*task));
	task->sch = sch;
	task->uid = uid;
	task->type = SOF_SCHEDULE_LL_TIMER;
	task->core = core;
	task->state = SOF_TASK_STATE_INIT;
	task->ops.run = run;
	task->data = data;
	task->priv_data = pdata;

	return 0;
}
#else /* CONFIG_SOF_USERSPACE_LL */
static struct list_item zephyr_ll_task_sem_list = LIST_INIT(zephyr_ll_task_sem_list);

struct zephyr_ll_task_sem {
	struct task *task;
	struct k_sem *sem;
	struct list_item list;
};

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

	ts->task = task;
	pdata->sem_p = ts->sem;
	/* List is protected by IPC serialization */
	list_item_append(&ts->list, &zephyr_ll_task_sem_list);

	return 0;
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
#endif /* CONFIG_SOF_USERSPACE_LL */

int z_impl_zephyr_ll_task_sem_alloc(struct task *task)
{
	return zephyr_ll_task_sem_alloc_pdata(task, task->priv_data);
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

#if CONFIG_SOF_BOOT_TEST_STANDALONE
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
#endif /* CONFIG_SOF_BOOT_TEST_STANDALONE */

static const struct scheduler_ops zephyr_ll_ops = {
	.schedule_task		= zephyr_ll_task_schedule,
	.schedule_task_before	= zephyr_ll_task_schedule_before,
	.schedule_task_after	= zephyr_ll_task_schedule_after,
	.schedule_task_free	= zephyr_ll_task_free,
	.schedule_task_cancel	= zephyr_ll_task_cancel,
#if CONFIG_SOF_BOOT_TEST_STANDALONE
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

#if !CONFIG_SOF_USERSPACE_LL
/*
 * The LL lock of the user-space code with kernel-space LL: the local
 * interrupts, see ll_sch_lock() in sof/schedule/ll_schedule.h. The caller
 * runs on the core of the LL tasks.
 */
uint32_t ll_sch_lock(int core)
{
	uint32_t flags;

	ARG_UNUSED(core);
	irq_local_disable(flags);
	return flags;
}

void ll_sch_unlock(int core, uint32_t key)
{
	ARG_UNUSED(core);
	irq_local_enable(key);
}
#endif
