/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2016 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

/**
 * @file sof/schedule/ll_schedule.h
 * @brief Low-Latency (LL) timer and DMA-driven deterministic task scheduler interface.
 * @ingroup scheduling_api
 *
 * Delayed or scheduled work. Work runs in the same context as its timer
 * or DMA interrupt source. It executes deterministically and must not sleep or wait.
 */

#ifndef __SOF_SCHEDULE_LL_SCHEDULE_H__
#define __SOF_SCHEDULE_LL_SCHEDULE_H__

#include <rtos/task.h>
#include <sof/trace/trace.h>
#include <user/trace.h>
#include <stdint.h>
#include <ipc4/base_fw.h>

/** \addtogroup scheduling_api
 *  @{
 */

struct ll_schedule_domain;

#if defined(CONFIG_AMD)
/** @brief Low-Latency timer scheduling period in microseconds (500us for AMD ACP platforms). */
#define LL_TIMER_PERIOD_US	500ULL
#else
/** @brief Default Low-Latency timer scheduling period in microseconds (1000us / 1ms). */
#define LL_TIMER_PERIOD_US	1000ULL
#endif

/**
 * @brief Default Low-Latency watchdog timeout in microseconds.
 *
 * Configured as two periods to provide a safe margin between watchdog start
 * and initial task feeding.
 */
#define LL_WATCHDOG_TIMEOUT_US	(2 * LL_TIMER_PERIOD_US)

#ifdef CONFIG_SOF_USERSPACE_LL
/**
 * @brief Acquire per-core user Low-Latency scheduling lock.
 * @param[in] core Target core ID.
 */
void user_ll_lock_sched(int core);

/**
 * @brief Release per-core user Low-Latency scheduling lock.
 * @param[in] core Target core ID.
 */
void user_ll_unlock_sched(int core);

/**
 * @brief Release all holds of the calling thread on a per-core user
 * Low-Latency scheduling lock.
 *
 * Must be paired with user_ll_relock_sched().
 * @param[in] core Target core ID.
 * @return Number of holds released, 0 if the calling thread doesn't hold
 *	   the lock.
 */
unsigned int user_ll_unlock_sched_all(int core);

/**
 * @brief Re-take holds released by user_ll_unlock_sched_all().
 * @param[in] core Target core ID.
 * @param[in] depth Value returned by user_ll_unlock_sched_all().
 */
void user_ll_relock_sched(int core, unsigned int depth);

#ifdef CONFIG_ASSERT
/**
 * @brief Assert that the calling context holds the user Low-Latency lock for a core.
 * @param[in] core Target core ID.
 */
void user_ll_assert_locked(int core);
#else
static inline void user_ll_assert_locked(int core) { ARG_UNUSED(core); }
#endif

struct k_heap;

/**
 * @brief Get the user-space heap for Low-Latency scheduling structures.
 * @return Pointer to the k_heap instance.
 */
struct k_heap *zephyr_ll_user_heap(void);

/** @brief Usage counters of the LL user heap */
struct zephyr_ll_user_heap_stats {
	size_t allocated_bytes;		/**< bytes allocated now */
	size_t max_allocated_bytes;	/**< most bytes allocated at a time */
	uint32_t fail_count;		/**< failed allocations */
};

/**
 * @brief Initialise the LL user heap allocator on its memory.
 *
 * Kernel context only, called once at boot.
 * @param[in] mem Start of the heap memory, uncached alias.
 * @param[in] bytes Size of the heap memory.
 */
void zephyr_ll_user_heap_init(void *mem, size_t bytes);

/**
 * @brief Allocate from the LL user heap.
 *
 * Runs the heap allocator in the calling context. User threads of the LL
 * memory domain call it directly, kernel code must not use it, since the
 * heap metadata is user-writable.
 * @param[in] flags SOF_MEM_FLAG_COHERENT for an uncached pointer.
 * @param[in] bytes Size in bytes.
 * @param[in] alignment Required alignment in bytes, 0 for the cache line size.
 * @return Pointer to the memory, or NULL on failure.
 */
void *zephyr_ll_user_heap_alloc(uint32_t flags, size_t bytes, size_t alignment);

/**
 * @brief Free memory allocated with zephyr_ll_user_heap_alloc().
 *
 * Same context rules as zephyr_ll_user_heap_alloc(). Faults the calling
 * thread if @p ptr is not in the heap.
 * @param[in] ptr Memory to free, cached or uncached alias, or NULL.
 */
void zephyr_ll_user_heap_free(void *ptr);

/**
 * @brief Copy the usage counters of the LL user heap.
 *
 * The counters are in user-writable memory, so treat them as untrusted
 * numbers. Callable from any context.
 * @param[out] stats The counters.
 */
void zephyr_ll_user_heap_stats_get(struct zephyr_ll_user_heap_stats *stats);

#if CONFIG_SOF_BOOT_TEST_STANDALONE
struct sys_heap;
struct sys_mutex;

/**
 * @brief Get the allocator state of the LL user heap, for tests.
 * @param[out] heap The heap, in LL memory.
 * @param[out] lock The heap lock, in LL memory.
 */
void zephyr_ll_user_heap_test_get(struct sys_heap **heap, struct sys_mutex **lock);
#endif
#endif /* CONFIG_SOF_USERSPACE_LL */

/**
 * @brief Keep the LL tasks of a core from running.
 *
 * For code that changes what the LL tasks of a core use: pipeline
 * connections, buffer lists, processing functions. With user-space LL it
 * takes the LL scheduler lock of the core, which is re-entrant. Otherwise
 * it disables the interrupts of the calling core, which must be that core,
 * as irq_local_disable() does.
 *
 * @param[in] core Core of the LL tasks.
 * @return Key for ll_sch_unlock().
 */
#if CONFIG_SOF_USERSPACE_LL
static inline uint32_t ll_sch_lock(int core)
{
	user_ll_lock_sched(core);
	return 0;
}
#elif CONFIG_LIBRARY
/* the unit tests that build SOF code with CONFIG_LIBRARY have no LL tasks */
static inline uint32_t ll_sch_lock(int core)
{
	ARG_UNUSED(core);
	return 0;
}
#else
uint32_t ll_sch_lock(int core);
#endif

/**
 * @brief Let the LL tasks of a core run again.
 * @param[in] core Core of the LL tasks, as given to ll_sch_lock().
 * @param[in] key Value returned by ll_sch_lock().
 */
#if CONFIG_SOF_USERSPACE_LL
static inline void ll_sch_unlock(int core, uint32_t key)
{
	ARG_UNUSED(key);
	user_ll_unlock_sched(core);
}
#elif CONFIG_LIBRARY
static inline void ll_sch_unlock(int core, uint32_t key)
{
	ARG_UNUSED(core);
	ARG_UNUSED(key);
}
#else
void ll_sch_unlock(int core, uint32_t key);
#endif

/* ll tracing */
extern struct tr_ctx ll_tr;

/**
 * @brief Set the private data pointer of a Low-Latency task.
 * @param[in,out] task Pointer to the target @ref task structure.
 * @param[in] data Pointer to private context data (e.g. @ref ll_task_pdata).
 */
#define ll_sch_set_pdata(task, data) \
	do { (task)->priv_data = (data); } while (0)

/**
 * @brief Retrieve the private data pointer of a Low-Latency task.
 * @param[in] task Pointer to the target @ref task structure.
 * @return Pointer to private context data.
 */
#define ll_sch_get_pdata(task) ((task)->priv_data)

/**
 * @brief Low-Latency task private scheduling parameters.
 */
struct ll_task_pdata {
	uint64_t period;	/**< Execution period in microseconds. */
	uint16_t ratio;		/**< Ratio of periods compared to the base registrable task. */
	uint16_t skip_cnt;	/**< Counter tracking how many periods the task was skipped for rate alignment. */
};

#if !defined(__ZEPHYR__)
/**
 * @brief Initialize a Low-Latency scheduler for the specified domain.
 * @param[in,out] domain Pointer to the Low-Latency schedule domain (timer or DMA).
 * @return 0 on success, negative error code on failure.
 */
int scheduler_init_ll(struct ll_schedule_domain *domain);

/**
 * @brief Initialize a Low-Latency real-time task.
 * @param[out] task Pointer to task structure to initialize.
 * @param[in] uid UUID identifying the task/component.
 * @param[in] type Task type identifier (SOF_SCHEDULE_LL_TIMER or SOF_SCHEDULE_LL_DMA).
 * @param[in] priority Task scheduling priority (lower values indicate higher priority).
 * @param[in] run Callback function executing the task work.
 * @param[in] data Private context pointer passed to run callback.
 * @param[in] core Core affinity for the task.
 * @param[in] flags Scheduling flags (e.g. dynamic/static).
 * @return 0 on success, negative error code on failure.
 */
int schedule_task_init_ll(struct task *task,
			  const struct sof_uuid_entry *uid, uint16_t type,
			  int16_t priority, enum task_state (*run)(void *data),
			  void *data, uint16_t core, uint32_t flags);
#else
/**
 * @brief Initialize the Zephyr Low-Latency scheduler domain.
 * @param[in,out] domain Pointer to the Low-Latency schedule domain.
 * @return 0 on success, negative error code on failure.
 */
int zephyr_ll_scheduler_init(struct ll_schedule_domain *domain);

/**
 * @brief Initialize a Zephyr Low-Latency task.
 * @param[out] task Pointer to task structure.
 * @param[in] uid UUID identifying the task.
 * @param[in] type Task type identifier (SOF_SCHEDULE_LL_TIMER or SOF_SCHEDULE_LL_DMA).
 * @param[in] priority Task priority (lower values indicate higher priority).
 * @param[in] run Work callback function.
 * @param[in] data Context pointer.
 * @param[in] core Target DSP core ID.
 * @param[in] flags Scheduling flags.
 * @return 0 on success, negative error code on failure.
 */
int zephyr_ll_task_init(struct task *task,
			const struct sof_uuid_entry *uid, uint16_t type,
			int16_t priority, enum task_state (*run)(void *data),
			void *data, uint16_t core, uint32_t flags);

#define scheduler_init_ll zephyr_ll_scheduler_init
#define schedule_task_init_ll zephyr_ll_task_init

#endif

/**
 * @brief Extract telemetry information about Low-Latency scheduler tasks.
 *
 * Populates @ref scheduler_props with `COMP_PROCESSING_DOMAIN_LL` and active LL tasks.
 *
 * @param[out] scheduler_props Structure to be filled with LL scheduler properties.
 * @param[in,out] data_off_size Pointer to the current size of scheduler_props buffer.
 */
void scheduler_get_task_info_ll(struct scheduler_props *scheduler_props,
				uint32_t *data_off_size);

/** @}*/

#endif /* __SOF_SCHEDULE_LL_SCHEDULE_H__ */
