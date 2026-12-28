/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2023 Intel Corporation. All rights reserved.
 *
 * Author: Marcin Szkudlinski
 */

/**
 * @file include/sof/schedule/zephyr_dp_schedule.h
 * @brief Internal Data Processing (DP) scheduler structures, memory partitions, and thread helpers.
 * @ingroup scheduling_api
 *
 * Shared by the DP scheduler sources in src/schedule and their kernel parts in
 * src/kernel/schedule. Not for use outside the scheduler.
 */

#ifndef __SOF_SCHEDULE_ZEPHYR_DP_SCHEDULE_H__
#define __SOF_SCHEDULE_ZEPHYR_DP_SCHEDULE_H__

#include <rtos/task.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <zephyr/sys/dlist.h>
#include <sof/compiler_attributes.h>

#include <ipc4/module.h>
#include <ipc4/pipeline.h>

#include <zephyr/app_memory/mem_domain.h>

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Per-core Data Processing (DP) scheduler private state.
 */
struct scheduler_dp_data {
	sys_dlist_t tasks;		/**< Head of the linked list of active DP tasks. */
	struct task ll_tick_src;	/**< Low-Latency driver task generating periodic DP tick notifications. */
	uint32_t last_ll_tick_timestamp; /**< Timestamp (via k_cycle_get_32()) of last LL tick, defining "NOW" for DP deadline calculation. */
};

/**
 * @brief User-space memory partition types for isolated DP module execution.
 */
enum sof_dp_part_type {
	SOF_DP_PART_HEAP,		/**< Heap memory partition for dynamic allocations. */
	SOF_DP_PART_HEAP_CACHE,		/**< Cached heap memory partition. */
	SOF_DP_PART_CFG,		/**< Module configuration and parameters memory partition. */
	SOF_DP_PART_CFG_CACHE,		/**< Cached module configuration partition. */
#ifdef CONFIG_COLD_STORE_EXECUTE_DRAM
	SOF_DP_PART_COLDRODATA,		/**< Read-only data of the base firmware in DRAM. */
#endif
	SOF_DP_PART_DEV,		/**< Component page of the module, read-only. */
	SOF_DP_PART_TYPE_COUNT,		/**< Total number of DP partition types. */
};

struct ipc4_flat;

/**
 * @brief Private data container associated with a Data Processing (DP) task.
 */
struct task_dp_pdata {
	k_tid_t thread_id;		/**< Zephyr thread identifier for the worker thread. */
	struct k_thread *thread;	/**< Pointer to the Zephyr kernel thread object. */
	struct k_thread thread_struct;	/**< Embedded thread control block for kernel-mode worker threads. */
	uint32_t deadline_clock_ticks;	/**< Processing module deadline in Zephyr system clock ticks. */
	k_thread_stack_t *p_stack;	/**< Pointer to dedicated stack memory allocated for the thread. */
	struct processing_module *mod;	/**< Processing module descriptor bound to this scheduling task. */
	uint32_t ll_cycles_to_start;    /**< Current count of LL cycles remaining until delayed start. */
#if CONFIG_SOF_USERSPACE_APPLICATION
	uint8_t *ipc_config_data;	/**< Staged IPC configuration buffer for user-space module. */
	struct ipc4_flat *flat;		/**< Flat IPC4 container for user-space parameter passing. */
	struct k_mem_partition mpart[SOF_DP_PART_TYPE_COUNT]; /**< Memory partitions assigned to the user thread. */
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	bool faulted;			/**< Set by the kernel when the thread faults, see scheduler_dp_thread_faulted(). */
#endif
#endif
	struct k_event *event;		/**< Pointer to Zephyr event object signaling work availability. */
	struct k_event event_struct;	/**< Embedded event object for kernel-mode worker threads. */
#if IS_ENABLED(CONFIG_SOF_USERSPACE_MOD_IPC_BY_DP_THREAD)
	struct k_work_user *ipc_work_item; /**< User work item for dispatching asynchronous module IPC commands. */
#endif
};

#if CONFIG_SOF_USERSPACE_APPLICATION
/** @brief Per-core DP thread start and IPC completion semaphores. */
extern struct k_sem dp_sync[CONFIG_CORE_COUNT];

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/** @brief Per-core DP task freeing locks, see scheduler_dp_free_lock(). */
extern struct k_mutex dp_free_lock[CONFIG_CORE_COUNT];

/**
 * @brief Grant a thread access to the DP task freeing lock of a core.
 *
 * Only for threads that free DP tasks, i.e. the IPC user thread. DP threads
 * must not get it, they could otherwise block DP task freeing on their core.
 *
 * @param[in] thread_id Thread to grant access to.
 * @param[in] core Core of the lock.
 */
void scheduler_dp_free_lock_grant(k_tid_t thread_id, uint16_t core);

/**
 * @brief Start the DP fault recovery work queue of the calling core.
 *
 * Called from scheduler_dp_init() on each core.
 *
 * @return 0 on success, negative error code on failure.
 */
int scheduler_dp_fault_wq_init(void);
#endif /* CONFIG_ZEPHYR_DP_FAULT_RECOVERY */

struct ipc4_flat {
	unsigned int cmd;
	int ret;
	union {
		struct {
			struct ipc4_module_bind_unbind bu;
			enum bind_type type;
		} bind;
		struct {
			unsigned int trigger_cmd;
			enum ipc4_pipeline_state state;
			int n_sources;
			int n_sinks;
			struct sof_source *source[CONFIG_MODULE_MAX_CONNECTIONS];
			struct sof_sink *sink[CONFIG_MODULE_MAX_CONNECTIONS];
		} pipeline_state;
		/*
		 * SOF_IPC4_MOD_INIT_INSTANCE: a by-value copy of the caller's
		 * ext_data. The original lives on the calling thread's stack,
		 * which the DP thread's memory domain doesn't have access to.
		 * The pointers it contains reference the IPC mailbox, which stays
		 * valid and is covered by the DP thread's SOF_DP_PART_CFG partition.
		 */
		struct module_ext_init_data init_instance;
		struct {
			uint32_t param_id;
			enum module_cfg_fragment_position position;
			uint32_t data_offset_size;
			size_t fragment_size;
			const char *data;
		} set_config;
		struct {
			uint32_t param_id;
			uint32_t data_offset_size;
			size_t fragment_size;
			char *data;
		} get_config;
		uint32_t config_param;
	};
};

/* memory allocation helper structure */
struct scheduler_dp_task_memory {
	struct task task;
	struct task_dp_pdata pdata;
	struct comp_driver drv;
	struct ipc4_flat flat;
};

#endif /* CONFIG_SOF_USERSPACE_APPLICATION */
/** @brief Per-core DP scheduler locks, see scheduler_dp_lock(). */
extern struct k_mutex dp_lock[CONFIG_MP_MAX_NUM_CPUS];

/**
 * @brief DP scheduler ops, see struct scheduler_ops.
 */
int scheduler_dp_task_shedule(void *data, struct task *task, uint64_t start,
			      uint64_t period);
int scheduler_dp_task_stop(void *data, struct task *task);
int scheduler_dp_task_free(void *data, struct task *task);
#if CONFIG_SOF_USERSPACE_APPLICATION
int scheduler_dp_task_cancel(void *data, struct task *task);
#endif

/**
 * @brief Recalculate deadlines and evaluate readiness for all active DP tasks on an LL tick.
 * @param[in,out] dp_sch Pointer to per-core DP scheduler state container.
 */
void scheduler_dp_recalculate(struct scheduler_dp_data *dp_sch);

#if CONFIG_SOF_USERSPACE_APPLICATION
/**
 * @brief Get the objects for an IPC to the DP thread of a module from the kernel-only record.
 * @param[in] mod Module of the DP task.
 * @param[out] event Event to post the IPC to.
 * @param[out] flat IPC parameter area in the task memory.
 * @param[out] config_data LARGE_CONFIG_GET reply buffer, or NULL.
 * @param[out] core Core of the DP task.
 * @return 0 on success, -EINVAL if @p mod has no DP task, -ENODEV if its DP
 *	   thread has faulted. Kernel context only.
 */
int scheduler_dp_task_ipc_params(const struct processing_module *mod, struct k_event **event,
				 struct ipc4_flat **flat, const void **config_data,
				 unsigned int *core);

/**
 * @brief Count the DP tasks of a core from the kernel-only DP task records.
 * @param[in] core DSP core.
 * @return Number of scheduled DP tasks on @p core. Kernel context only.
 */
unsigned int scheduler_dp_task_count(unsigned int core);
#endif

/**
 * @brief Worker thread entry point function for Data Processing tasks.
 *
 * Runs an infinite event loop waiting on `pdata->event` for process, IPC, or cancel signals.
 *
 * @param[in] p1 Pointer to the bound @ref task structure.
 * @param[in] p2 Unused parameter (NULL).
 * @param[in] p3 Unused parameter (NULL).
 */
void dp_thread_fn(void *p1, void *p2, void *p3);

/**
 * @brief Acquire the per-core Data Processing scheduler synchronization lock.
 * @param[in] core DSP core ID whose lock should be acquired.
 * @return Lock key (core ID) to be passed to @ref scheduler_dp_unlock.
 */
unsigned int scheduler_dp_lock(uint16_t core);

/**
 * @brief Release the per-core Data Processing scheduler synchronization lock.
 * @param[in] key Lock key returned by @ref scheduler_dp_lock.
 */
void scheduler_dp_unlock(unsigned int key);

/**
 * @brief Grant user-space DP worker thread access to core synchronization primitives and events.
 * @param[in] thread_id Target Zephyr thread ID.
 * @param[in] core Target DSP core ID.
 */
void scheduler_dp_grant(k_tid_t thread_id, uint16_t core);

#endif /* __SOF_SCHEDULE_ZEPHYR_DP_SCHEDULE_H__ */
