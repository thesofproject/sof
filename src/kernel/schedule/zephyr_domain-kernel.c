// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2019-2021 Intel Corporation. All rights reserved.
//
// Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>

#include <rtos/timer.h>
#include <rtos/alloc.h>
#include <rtos/symbol.h>
#include <rtos/userspace_helper.h>
#include <sof/lib/cpu.h>
#include <sof/lib/memory.h>
#include <sof/lib/watchdog.h>
#include <sof/math/numbers.h>
#include <sof/kernel/platform.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/schedule/zephyr_ll.h>
#include <sof/schedule/schedule.h>
#include <sof/userspace/syscall_caller.h>
#include <rtos/task.h>
#include <ipc/topology.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/clock.h>

LOG_MODULE_DECLARE(ll_schedule, CONFIG_SOF_LOG_LEVEL);

/* Kernel part of the Zephyr LL scheduler timer domain: the scheduler threads, the
 * timer and its interrupt handler. The thread function and the parts that run in the
 * LL scheduler threads are in src/schedule/zephyr_domain.c
 */

/*
 * Currently the Zephyr clock rate is part it's Kconfig known at build time.
 * SOF on Intel CAVS platforms currently only aligns with Zephyr when both
 * use the CAVS 19.2 MHz SSP clock. TODO - needs runtime alignment.
 */
#if CONFIG_XTENSA && CONFIG_CAVS && !CONFIG_INTEL_ADSP_TIMER
#error "Zephyr uses 19.2MHz clock derived from SSP which must be enabled."
#endif

#define ZEPHYR_LL_STACK_SIZE	8192

#if CONFIG_SOF_USERSPACE_LL
K_THREAD_STACK_ARRAY_DEFINE(ll_sched_stack, CONFIG_CORE_COUNT, ZEPHYR_LL_STACK_SIZE);

/* Only compares with the address of the stacks: callable from user mode */
bool zephyr_ll_stack_contains(uintptr_t addr)
{
	return addr - (uintptr_t)ll_sched_stack < sizeof(ll_sched_stack);
}
#else
K_KERNEL_STACK_ARRAY_DEFINE(ll_sched_stack, CONFIG_CORE_COUNT, ZEPHYR_LL_STACK_SIZE);
#endif

#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * The Zephyr domain data is writable by LL user threads, which also have
 * access to the timer and can set its user data. The timer IRQ therefore
 * uses kernel-only copies of the domain pointer and of the per-core
 * semaphores, set up by kernel code.
 */
static struct zephyr_domain *zephyr_domain_kptr;
static struct k_sem *ll_thread_ksem[CONFIG_CORE_COUNT];

/*
 * Kernel-only copies of the domain, of its lock and of the timer. The
 * domain and struct zephyr_domain hold the same pointers, but in memory
 * that LL user threads can write, so kernel code must not take kernel
 * objects from there to lock, initialize or grant them.
 */
static struct ll_schedule_domain *zephyr_domain_kll;
static struct k_mutex *zephyr_domain_klock;
static struct k_timer *zephyr_domain_ktimer;
#endif

/* Timer callback: runs in timer IRQ context */
static void zephyr_domain_timer_fn(struct k_timer *timer)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	/* only used as an "is registered" flag, see zephyr_domain_kptr */
	struct zephyr_domain *zephyr_domain = k_timer_user_data_get(timer) ?
		zephyr_domain_kptr : NULL;
#else
	struct zephyr_domain *zephyr_domain = k_timer_user_data_get(timer);
#endif
	int core;

	/*
	 * A race is possible when the Zephyr LL scheduling domain is being
	 * unregistered while a timer IRQ is processed on a different core. Then
	 * the timer is removed by the former but then re-added by the latter,
	 * but this time with no user data and no handler set. This leads to the
	 * timer continuing to trigger and then leading to a lock up when it is
	 * registered again next time.
	 */
	if (!zephyr_domain) {
		k_timer_stop(timer);
		return;
	}

	for (core = 0; core < CONFIG_CORE_COUNT; core++) {
		struct zephyr_domain_thread *dt = zephyr_domain->domain_thread + core;

#ifdef CONFIG_SOF_USERSPACE_LL
		/* a forged handler only causes an extra or a missed tick */
		if (dt->handler && ll_thread_ksem[core])
			k_sem_give(ll_thread_ksem[core]);
#else
		if (dt->handler)
			k_sem_give(dt->sem);
#endif
	}
}

/* The normal kernel-space implementation for register/unregister */
#ifndef CONFIG_SOF_USERSPACE_LL

static int zephyr_domain_register(struct ll_schedule_domain *domain,
				  struct task *task,
				  void (*handler)(void *arg), void *arg)
{
	struct zephyr_domain *zephyr_domain = ll_sch_domain_get_pdata(domain);
	int core = cpu_get_id();
	struct zephyr_domain_thread *dt = zephyr_domain->domain_thread + core;
	char thread_name[] = "ll_thread0";
	k_tid_t thread;
	k_spinlock_key_t key;

	tr_dbg(&ll_tr, "entry");

	/* domain work only needs registered once on each core */
	if (dt->handler)
		return 0;

	dt->handler = handler;
	dt->arg = arg;

	/* 10 is rather random, we better not accumulate 10 missed timer interrupts */
	k_sem_init(dt->sem, 0, 10);

	thread_name[sizeof(thread_name) - 2] = '0' + core;

	/* not allocated dynamically when LL in kernel space */
	dt->ll_thread = &dt->ll_thread_obj;

	thread = k_thread_create(dt->ll_thread, ll_sched_stack[core], ZEPHYR_LL_STACK_SIZE,
				 zephyr_domain_thread_fn, zephyr_domain, INT_TO_POINTER(core),
				 NULL, CONFIG_LL_THREAD_PRIORITY, 0, K_FOREVER);

#ifdef CONFIG_SCHED_CPU_MASK
	k_thread_cpu_pin(thread, core);
#endif
	k_thread_name_set(thread, thread_name);

	k_thread_start(thread);

	key = k_spin_lock(&domain->lock);

	if (!k_timer_user_data_get(zephyr_domain->timer)) {
		k_timeout_t start = {0};

		k_timer_init(zephyr_domain->timer, zephyr_domain_timer_fn, NULL);
		k_timer_user_data_set(zephyr_domain->timer, zephyr_domain);

		k_timer_start(zephyr_domain->timer, start, K_USEC(LL_TIMER_PERIOD_US));

		/* Enable the watchdog */
		watchdog_enable(core);
	}

	k_spin_unlock(&domain->lock, key);

	tr_info(&ll_tr, "domain->type %d domain->clk %d domain->ticks_per_ms %d period %d",
		domain->type, domain->clk, domain->ticks_per_ms, (uint32_t)LL_TIMER_PERIOD_US);

	return 0;
}

static int zephyr_domain_unregister(struct ll_schedule_domain *domain,
				   struct task *task, uint32_t num_tasks)
{
	struct zephyr_domain *zephyr_domain = ll_sch_domain_get_pdata(domain);
	int core = cpu_get_id();
	k_spinlock_key_t key;

	tr_dbg(&ll_tr, "entry");

	/* tasks still registered on this core */
	if (num_tasks)
		return 0;

	key = k_spin_lock(&domain->lock);

	if (!atomic_get(&domain->total_num_tasks)) {
		/* Disable the watchdog */
		watchdog_disable(core);

		k_timer_stop(zephyr_domain->timer);
		k_timer_user_data_set(zephyr_domain->timer, NULL);
	}

	zephyr_domain->domain_thread[core].handler = NULL;

	k_spin_unlock(&domain->lock, key);

	tr_info(&ll_tr, "domain->type %d domain->clk %d",
		domain->type, domain->clk);

	/*
	 * If running in the context of the domain thread, k_thread_abort() will
	 * not return
	 */
	k_thread_abort(zephyr_domain->domain_thread[core].ll_thread);

	tr_dbg(&ll_tr, "exit");

	return 0;
}

#else /* CONFIG_SOF_USERSPACE_LL */

/*
 * Kernel-owned per-core LL thread table. Populated from the privileged
 * domain-thread init path and consulted by z_impl_zephyr_ll_task_sem_alloc()
 * so that privileged code never has to traverse the user-accessible
 * scheduler/domain objects to find the LL thread of a given core.
 */
static struct k_thread *ll_thread_tid[CONFIG_CORE_COUNT];

/**
 * @brief Create and start the LL scheduler user thread of a core.
 *
 * Creates the thread and its semaphore, grants the thread its kernel
 * objects and starts the timer when the first thread is created. Kernel
 * context only. Only uses kernel-only state: the domain and struct
 * zephyr_domain are writable by LL user threads, so the domain lock, the
 * timer and the existing threads are taken from the kernel-only copies,
 * and the domain is only written.
 *
 * @param core Core of the thread.
 * @return The thread, also if it already existed, or NULL on failure.
 */
struct k_thread *zephyr_domain_thread_create(unsigned int core)
{
	struct zephyr_domain *zephyr_domain = zephyr_domain_kptr;
	struct zephyr_domain_thread *dt;
	char thread_name[] = "ll_thread0";
	struct k_sem *sem;
	k_tid_t thread;

	tr_dbg(&ll_tr, "entry");

	if (core >= CONFIG_CORE_COUNT || !zephyr_domain)
		return NULL;

	/* thread only needs to be created once per core */
	if (ll_thread_tid[core])
		return ll_thread_tid[core];

	dt = zephyr_domain->domain_thread + core;
	dt->handler = NULL;
	dt->arg = NULL;

	/* keep the handle in a local, dt is user-writable */
	sem = k_object_alloc(K_OBJ_SEM);
	if (!sem) {
		tr_err(&ll_tr, "Failed to allocate semaphore for core %d", core);
		return NULL;
	}

	/* 10 is rather random, we better not accumulate 10 missed timer interrupts */
	k_sem_init(sem, 0, 10);
	dt->sem = sem;

	thread_name[sizeof(thread_name) - 2] = '0' + core;

	/*
	 * Allocate thread structure dynamically. Keep the handle in a local:
	 * the domain is user-writable, so dt->ll_thread must not be read back
	 * for the kernel-only tables below.
	 */
	thread = k_object_alloc(K_OBJ_THREAD);
	if (!thread) {
		tr_err(&ll_tr, "Failed to allocate thread object for core %d", core);
		k_object_free(sem);
		dt->sem = NULL;
		return NULL;
	}

	k_thread_create(thread, ll_sched_stack[core], ZEPHYR_LL_STACK_SIZE,
			zephyr_domain_thread_fn, zephyr_domain,
			INT_TO_POINTER(core), NULL, CONFIG_LL_THREAD_PRIORITY,
			K_USER, K_FOREVER);

	/* record in the kernel-only tables for syscall-context lookups */
	ll_thread_tid[core] = thread;
	ll_thread_ksem[core] = sem;
	sof_sysuser_thread_set(SOF_SYSUSER_LL, core, thread);
	dt->ll_thread = thread;

#ifdef CONFIG_SCHED_CPU_MASK
	k_thread_cpu_pin(thread, core);
#endif
	k_thread_name_set(thread, thread_name);

	k_mem_domain_add_thread(zephyr_ll_mem_domain(), thread);
	k_thread_access_grant(thread, sem, zephyr_domain_klock, zephyr_domain_ktimer);
	user_grant_dai_access_all(thread);
	user_grant_dma_access_all(thread);
	user_grant_uaol_access_all(thread);
	tr_dbg(&ll_tr, "granted LL access to thread %p (core %d)", thread, core);

	k_thread_start(thread);

	k_mutex_lock(zephyr_domain_klock, K_FOREVER);
	if (!k_timer_user_data_get(zephyr_domain_ktimer)) {
		k_timeout_t start = {0};

		k_timer_init(zephyr_domain_ktimer, zephyr_domain_timer_fn, NULL);
		k_timer_user_data_set(zephyr_domain_ktimer, zephyr_domain);

		k_timer_start(zephyr_domain_ktimer, start, K_USEC(LL_TIMER_PERIOD_US));

		/* Enable the watchdog */
		watchdog_enable(core);
	}

	k_mutex_unlock(zephyr_domain_klock);

	tr_info(&ll_tr, "LL thread of core %u created, period %u us", core,
		(uint32_t)LL_TIMER_PERIOD_US);

	return thread;
}

#if CONFIG_SOF_BOOT_TEST_STANDALONE || CONFIG_LIBRARY
/**
 * @brief Free the LL scheduler thread of a core.
 *
 * Frees what zephyr_domain_thread_create() acquired and stops the timer
 * when no LL tasks are left. Kernel context only, on the core of the
 * thread.
 *
 * @param core Core of the thread, the calling core.
 * @param num_tasks Number of LL tasks still active on the core.
 */
void zephyr_domain_thread_destroy(unsigned int core, uint32_t num_tasks)
{
	struct zephyr_domain *zephyr_domain = zephyr_domain_kptr;
	struct zephyr_domain_thread *dt;

	tr_dbg(&ll_tr, "thread_free entry, core %u, num_tasks %u", core, num_tasks);

	if (core >= CONFIG_CORE_COUNT || !zephyr_domain)
		return;

	dt = zephyr_domain->domain_thread + core;

	/* Still tasks on other cores, only clean up this core's thread */
	k_mutex_lock(zephyr_domain_klock, K_FOREVER);

	if (!num_tasks && !atomic_get(&zephyr_domain_kll->total_num_tasks)) {
		/* Last task globally: stop the timer and watchdog */
		watchdog_disable(core);

		k_timer_stop(zephyr_domain_ktimer);
		k_timer_user_data_set(zephyr_domain_ktimer, NULL);
	}

	dt->handler = NULL;
	dt->arg = NULL;

	k_mutex_unlock(zephyr_domain_klock);

	/* free the kernel-recorded objects, not the user-writable dt copies */
	if (ll_thread_tid[core]) {
		struct k_thread *thread = ll_thread_tid[core];

		sof_sysuser_thread_set(SOF_SYSUSER_LL, core, NULL);
		ll_thread_tid[core] = NULL;
		k_thread_abort(thread);
		k_object_free(thread);
		dt->ll_thread = NULL;
	}

	if (ll_thread_ksem[core]) {
		struct k_sem *sem = ll_thread_ksem[core];

		ll_thread_ksem[core] = NULL;
		k_object_free(sem);
		dt->sem = NULL;
	}

	tr_info(&ll_tr, "thread_free done, core %u", core);
}
#endif /* CONFIG_SOF_BOOT_TEST_STANDALONE || CONFIG_LIBRARY */

/*
 * Return the LL scheduling thread for an explicitly given core.
 *
 * Reads a kernel-only table keyed by core, so it is safe to call from a
 * privileged syscall context without dereferencing any user-accessible
 * scheduler or domain object, and without relying on cpu_get_id().
 */
struct k_thread *zephyr_domain_thread_tid_for_core(int core)
{
	if (core < 0 || core >= CONFIG_CORE_COUNT)
		return NULL;

	return ll_thread_tid[core];
}

struct k_thread *zephyr_ll_domain_thread(void)
{
	struct ll_schedule_domain *ll_domain = zephyr_ll_domain();

	if (!ll_domain)
		return NULL;

	struct zephyr_domain *zephyr_domain = ll_sch_domain_get_pdata(ll_domain);

	return zephyr_domain->domain_thread[cpu_get_id()].ll_thread;
}

#endif /* CONFIG_SOF_USERSPACE_LL */

APP_TASK_DATA static const struct ll_schedule_domain_ops zephyr_domain_ops = {
#ifdef CONFIG_SOF_USERSPACE_LL
	.domain_register	= zephyr_domain_register_user,
	.domain_unregister	= zephyr_domain_unregister_user,
#else
	.domain_register	= zephyr_domain_register,
	.domain_unregister	= zephyr_domain_unregister,
#endif
#if CONFIG_CROSS_CORE_STREAM && !CONFIG_SOF_USERSPACE_LL
	.domain_block		= zephyr_domain_block,
	.domain_unblock		= zephyr_domain_unblock,
#endif
};

/* Core 0 only */
struct ll_schedule_domain *zephyr_domain_init(int clk)
{
	struct ll_schedule_domain *domain;
	struct zephyr_domain *zephyr_domain;
	int core;

	domain = domain_init(SOF_SCHEDULE_LL_TIMER, clk, false,
			     &zephyr_domain_ops);
	if (!domain) {
		tr_err(&ll_tr, "domain init failed");
		return NULL;
	}

#if CONFIG_SOF_USERSPACE_LL
	zephyr_domain = zephyr_ll_karea_alloc(ZEPHYR_LL_KAREA_RW, SOF_MEM_FLAG_COHERENT,
					      sizeof(*zephyr_domain), 0);
	if (zephyr_domain)
		memset(zephyr_domain, 0, sizeof(*zephyr_domain));
#else
	zephyr_domain = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
				sizeof(*zephyr_domain));
#endif
	if (!zephyr_domain) {
		tr_err(&ll_tr, "domain allocation failed");
		k_panic();
		return NULL;
	}

	zephyr_domain->ll_domain = domain;

#if CONFIG_SOF_USERSPACE_LL
	/* Allocate timer dynamically for userspace access */
	zephyr_domain_ktimer = k_object_alloc(K_OBJ_TIMER);
	if (!zephyr_domain_ktimer) {
		tr_err(&ll_tr, "timer allocation failed");
		k_panic();
		return NULL;
	}
	zephyr_domain->timer = zephyr_domain_ktimer;

	/*
	 * Runs at boot before any user thread, so the lock that domain_init()
	 * stored in the domain can still be read back for the kernel copy.
	 */
	zephyr_domain_klock = domain->lock;
	zephyr_domain_kll = domain;
#else
	/* not allocated dynamically when LL in kernel space */
	zephyr_domain->timer = &zephyr_domain->timer_obj;
#endif

#if CONFIG_CROSS_CORE_STREAM && !CONFIG_SOF_USERSPACE_LL
	atomic_set(&zephyr_domain->block, 0);
	k_mutex_init(&zephyr_domain->block_mutex);
	k_condvar_init(&zephyr_domain->block_condvar);
#endif

	ll_sch_domain_set_pdata(domain, zephyr_domain);
#ifdef CONFIG_SOF_USERSPACE_LL
	zephyr_domain_kptr = zephyr_domain;
#endif

	for (core = 0; core < CONFIG_CORE_COUNT; core++) {
#ifndef CONFIG_SOF_USERSPACE_LL
		struct zephyr_domain_thread *dt = zephyr_domain->domain_thread + core;

		/* not allocated dynamically when LL in kernel space */
		dt->sem = &dt->sem_obj;
#endif
	}

	return domain;
}
