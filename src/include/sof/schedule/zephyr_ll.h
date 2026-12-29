/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2019-2026 Intel Corporation.
 */

/*
 * Private data of the Zephyr LL scheduler and its timer domain, shared by
 * the parts in src/schedule, which also run in the LL scheduler threads, and
 * the kernel parts in src/kernel/schedule. Not for use outside the scheduler.
 */

#ifndef __SOF_SCHEDULE_ZEPHYR_LL_H__
#define __SOF_SCHEDULE_ZEPHYR_LL_H__

#include <sof/lib/alloc.h>
#include <sof/lib/cpu.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/schedule/task.h>
#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/__assert.h>

/* per-scheduler data */
struct zephyr_ll {
	sys_dlist_t tasks;			/* list of ll tasks */
	unsigned int n_tasks;			/* task counter */
	struct ll_schedule_domain *ll_domain;	/* scheduling domain */
	unsigned int core;			/* core ID of this instance */
#if CONFIG_SOF_USERSPACE_LL
	struct k_mutex *lock;			/* mutex for userspace */
#endif
};

/* per-task scheduler data */
struct zephyr_ll_pdata {
	bool run;
	bool freeing;
	struct k_sem *sem_p;
#if !CONFIG_DYNAMIC_OBJECTS
	struct k_sem sem;
#endif
};

#if CONFIG_SOF_USERSPACE_LL
/*
 * The scheduler state and the tasks that kernel threads create at boot are
 * in the kernel RW area of the LL memory region, see
 * zephyr_ll_karea_alloc(). They are never freed. Other tasks and their
 * data are on the LL user heap.
 */
static inline bool zephyr_ll_in_karea(const void *ptr, size_t size)
{
	/*
	 * The area bounds are kernel-only. Boot tasks are only created and
	 * freed by kernel code, user threads only handle heap tasks.
	 */
	if (k_is_user_context())
		return false;

	return zephyr_ll_karea_contains(ZEPHYR_LL_KAREA_RW, ptr, size);
}

static inline void zephyr_ll_free(void *ptr)
{
	if (!zephyr_ll_in_karea(ptr, 1))
		sof_heap_free(zephyr_ll_user_heap(), ptr);
}
#else
static inline void zephyr_ll_free(void *ptr)
{
	sof_heap_free(sof_sys_heap_get(), ptr);
}
#endif

static inline void zephyr_ll_assert_core(const struct zephyr_ll *sch)
{
	__ASSERT_NO_MSG(CONFIG_CORE_COUNT == 1 || IS_ENABLED(CONFIG_SOF_USERSPACE_LL) ||
	       sch->core == cpu_get_id());
}

/* LL scheduler ops, see zephyr_ll.c */
int zephyr_ll_task_schedule(void *data, struct task *task, uint64_t start,
			    uint64_t period);
int zephyr_ll_task_schedule_before(void *data, struct task *task, uint64_t start,
				   uint64_t period, struct task *before);
int zephyr_ll_task_schedule_after(void *data, struct task *task, uint64_t start,
				  uint64_t period, struct task *after);
int zephyr_ll_task_free(void *data, struct task *task);
int zephyr_ll_task_cancel(void *data, struct task *task);

#if CONFIG_SOF_USERSPACE_LL
/* per-core LL scheduler locks, see zephyr_ll.c */
extern struct k_mutex *zephyr_ll_locks[CONFIG_CORE_COUNT];

/**
 * @brief Create the LL scheduler user thread of a core.
 *
 * Creates and starts the thread and grants it the scheduler lock of the
 * core. Kernel context only, after zephyr_ll_scheduler_init() ran for the
 * core. Only uses kernel-only state.
 *
 * @param[in] core Core of the thread.
 * @return The thread, or NULL on failure.
 */
struct k_thread *zephyr_ll_thread_init(unsigned int core);

/**
 * @brief Initialize an LL timer task that kernel code creates.
 *
 * For tasks in the kernel RW area of the LL region, which kernel code
 * creates at boot or when a core powers up and which are never freed.
 * Unlike schedule_task_init_ll(), the task and its data are only written,
 * never read back, as LL user threads can write them. Kernel context only.
 *
 * @param[out] task Task in the kernel RW area.
 * @param[in] uid UUID of the task.
 * @param[in] run Run callback, called in the LL user thread.
 * @param[in] data Callback data.
 * @param[in] core Core of the task.
 * @return 0 on success, negative error code on failure.
 */
int zephyr_ll_task_init_kernel(struct task *task, const struct sof_uuid_entry *uid,
			       enum task_state (*run)(void *data), void *data, uint16_t core);
#endif

struct zephyr_domain_thread {
	struct k_thread *ll_thread;
	struct k_sem *sem;
#ifndef CONFIG_SOF_USERSPACE_LL
	struct k_thread ll_thread_obj;
	struct k_sem sem_obj;
#endif
	void (*handler)(void *arg);
	void *arg;
};

struct zephyr_domain {
	struct k_timer *timer;
#ifndef CONFIG_SOF_USERSPACE_LL
	struct k_timer timer_obj;
#endif
	struct zephyr_domain_thread domain_thread[CONFIG_CORE_COUNT];
	struct ll_schedule_domain *ll_domain;
#if CONFIG_CROSS_CORE_STREAM && !CONFIG_SOF_USERSPACE_LL
	atomic_t block;
	struct k_mutex block_mutex;
	struct k_condvar block_condvar;
#endif
};

/* LL scheduler thread function, p1 is the domain and p2 the core */
void zephyr_domain_thread_fn(void *p1, void *p2, void *p3);

#ifdef CONFIG_SOF_USERSPACE_LL
int zephyr_domain_register_user(struct ll_schedule_domain *domain,
				struct task *task,
				void (*handler)(void *arg), void *arg);
int zephyr_domain_unregister_user(struct ll_schedule_domain *domain,
				  struct task *task, uint32_t num_tasks);
#endif

#if CONFIG_CROSS_CORE_STREAM && !CONFIG_SOF_USERSPACE_LL
void zephyr_domain_block(struct ll_schedule_domain *domain);
void zephyr_domain_unblock(struct ll_schedule_domain *domain);
#endif

#endif /* __SOF_SCHEDULE_ZEPHYR_LL_H__ */
