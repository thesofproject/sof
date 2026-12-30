/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2023 Intel Corporation. All rights reserved.
 *
 * Author: Marcin Szkudlinski
 */

/**
 * @file sof/schedule/dp_schedule.h
 * @brief Data Processing (DP) preemptible worker thread scheduler.
 * @ingroup scheduling_api
 *
 * The Data Processing (DP) scheduler manages compute-intensive audio processing
 * tasks by assigning a dedicated preemptible Zephyr thread to each SOF task.
 *
 * ### Key Architectural Properties
 * - **Preemptible Execution**: Each DP task executes in its own Zephyr thread at a priority
 *   lower than the hard real-time Low-Latency (LL) scheduler thread.
 * - **LL-Synchronized Evaluation**: At the end of each Low-Latency tick, `scheduler_dp_ll_tick()`
 *   evaluates all queued DP tasks. If a task's sources contain enough audio data and its sinks
 *   have sufficient buffer space, its deadline is calculated and applied to the Zephyr thread
 *   via `k_thread_absolute_deadline_set()`.
 * - **Task States & Return Values**:
 *   - @ref SOF_TASK_STATE_RESCHEDULE : Task completed a data chunk and requests rescheduling next period.
 *   - @ref SOF_TASK_STATE_COMPLETED : Task completed processing and self-terminates until triggered again.
 *   - @ref SOF_TASK_STATE_CANCEL : Task was cancelled and will be removed from the active queue.
 */

#ifndef __SOF_SCHEDULE_DP_SCHEDULE_H__
#define __SOF_SCHEDULE_DP_SCHEDULE_H__

#include <rtos/task.h>
#include <zephyr/logging/log.h>
#include <user/trace.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <ipc4/base_fw.h>
#include <ipc4/module.h>
#include <ipc4/pipeline.h>
#include <module/module/interface.h>

/** \addtogroup scheduling_api
 *  @{
 */

struct comp_dev;
struct processing_module;
struct module_ext_init_data;
struct vregion;
struct k_heap;
struct k_mem_domain;

/**
 * @brief Initialize the Data Processing (DP) scheduler on the calling core.
 *
 * Allocates per-core DP scheduler state and initializes its driving LL tick source task.
 *
 * @return 0 on success, negative error code (-ENOMEM) on failure.
 */
int scheduler_dp_init(void);

struct comp_driver;
struct comp_dev;

/**
 * @brief The objects of a DP module that its creator holds.
 *
 * The module memory is writable by user threads while the module is
 * created, so the DP task setup takes these from its caller instead of
 * reading them back from the module.
 */
struct scheduler_dp_module {
	struct processing_module *mod;	/**< the module */
	struct comp_dev *dev;		/**< its component */
	const struct comp_driver *drv;	/**< its driver */
	struct vregion *vreg;		/**< its region, NULL if it has none */
	uint32_t comp_id;		/**< component ID from the request */
	uint16_t core;			/**< core from the request */
};

/**
 * @brief Initialize a Data Processing task and attach a dedicated Zephyr worker thread.
 *
 * Must be invoked on the same core that the task is configured to execute on.
 *
 * @param[out] task Pointer to store the allocated @ref task structure.
 * @param[in] uid UUID identifying the task/module.
 * @param[in] ops Task operations callbacks (@ref task_ops).
 * @param[in] dpm The module and the objects that the caller created for it.
 * @param[in] stack_size Stack byte size for the Zephyr worker thread.
 * @param[in] options Task configuration flags.
 * @return 0 on success, negative error code on failure.
 */
int scheduler_dp_task_init(struct task **task,
			   const struct sof_uuid_entry *uid,
			   const struct task_ops *ops,
			   const struct scheduler_dp_module *dpm,
			   size_t stack_size,
			   uint32_t options);

#if CONFIG_SOF_USERSPACE_APPLICATION && CONFIG_ZEPHYR_DP_SCHEDULER
/**
 * @brief Check whether a module has a DP task, from its kernel task record.
 *
 * Kernel context only. The record goes with the task.
 *
 * @param[in] mod Module.
 * @return true if @p mod has a DP task.
 */
bool scheduler_dp_task_of(const struct processing_module *mod);
#else
static inline bool scheduler_dp_task_of(const struct processing_module *mod)
{
	return false;
}
#endif

#if CONFIG_SOF_USERSPACE_APPLICATION && CONFIG_ZEPHYR_DP_SCHEDULER
/**
 * @brief Record a fast_get() reference of a DP module in its kernel task record.
 *
 * Kernel context only. The task free releases the references left.
 *
 * @param[in] mod Module of the DP task.
 * @param[in] ptr Copy returned by fast_get().
 * @param[in] heap Heap of the allocation context passed to fast_get().
 * @return 0 on success, -ENOENT if @p mod has no DP task, -ENOMEM.
 */
int scheduler_dp_fast_get_add(const struct processing_module *mod, const void *ptr,
			      struct k_heap *heap);

/**
 * @brief Remove a fast_get() reference of a DP module from its kernel task record.
 *
 * Kernel context only. The caller then releases the reference with
 * fast_put(), using the objects from the record.
 *
 * @param[in] mod Module of the DP task.
 * @param[in] ptr Copy returned by fast_get().
 * @param[out] mdom Memory domain of the DP task, or NULL while the task holds
 *		    another reference to @p ptr: the domain keeps its mapping.
 * @param[out] vreg Region of the module, or NULL.
 * @param[out] heap Heap recorded with the reference.
 * @return 0 on success, -ENOENT if @p mod has no DP task, -EINVAL if the
 *	   task holds no reference to @p ptr.
 */
int scheduler_dp_fast_get_del(const struct processing_module *mod, const void *ptr,
			      struct k_mem_domain **mdom, struct vregion **vreg,
			      struct k_heap **heap);

/**
 * @brief Free the DP task of a component that failed to be created.
 *
 * Kernel context only. Once the DP thread has run module code, the task
 * memory, the module and the component are in memory that it can write, so
 * only the kernel task record is used. The task must not have been scheduled.
 *
 * @param[in] dev Component of the DP module, as returned by its creation.
 * @param[in] free_module Let the DP thread run the module's .free() and
 *			  release the module resources first, after a
 *			  successful .init().
 * @param[out] vreg Region of the module, or NULL. The module still holds a
 *		    reference to it.
 * @return 0 on success, also if the DP fault recovery has freed the DP task
 *	   already and kept its record, which is freed then with the component
 *	   page, -ENOENT if @p dev has no DP task.
 */
int scheduler_dp_task_abort(const struct comp_dev *dev, bool free_module,
			    struct vregion **vreg);
#else
/* no DP tasks */
static inline int scheduler_dp_fast_get_add(const struct processing_module *mod, const void *ptr,
					    struct k_heap *heap)
{
	return -ENOENT;
}

static inline int scheduler_dp_fast_get_del(const struct processing_module *mod, const void *ptr,
					    struct k_mem_domain **mdom, struct vregion **vreg,
					    struct k_heap **heap)
{
	return -ENOENT;
}

static inline int scheduler_dp_task_abort(const struct comp_dev *dev, bool free_module,
					  struct vregion **vreg)
{
	return -ENOENT;
}
#endif

#if defined(__ZEPHYR__) && CONFIG_SOF_FULL_ZEPHYR_APPLICATION
/**
 * @brief Free kernel-side internal resources associated with a DP task.
 * @param[in,out] task Task being freed.
 */
__syscall void scheduler_dp_internal_free(struct task *task);

/**
 * @brief Tick notification from the Low-Latency (LL) timer domain to the DP scheduler.
 *
 * Evaluates readiness for all queued DP tasks, updates their absolute
 * deadlines, and signals worker threads. Not available with
 * CONFIG_SOF_USERSPACE_APPLICATION and CONFIG_SOF_USERSPACE_LL, see
 * scheduler_dp_ll_post_tick().
 */
__syscall void scheduler_dp_ll_tick(void);

/**
 * @brief Check whether a DP task finished after its deadline and report a telemetry miss.
 *
 * @param[in] core DSP core ID of the DP task.
 * @param[in] deadline_clock_ticks Absolute hardware cycle deadline of the run.
 */
__syscall void scheduler_dp_check_deadline(uint16_t core, uint32_t deadline_clock_ticks);

/** @brief scheduler_dp_kick flag: signal the DP thread to process data */
#define SCHEDULER_DP_KICK_PROCESS	BIT(0)
/** @brief scheduler_dp_kick flag: set the DP thread deadline */
#define SCHEDULER_DP_KICK_DEADLINE	BIT(1)

/** @brief Maximum number of entries passed to one scheduler_dp_kick() call */
#define SCHEDULER_DP_KICK_MAX		8

/** @brief Result of the DP readiness and deadline calculation for one task */
struct scheduler_dp_kick {
	const struct task *task;	/**< DP task, only used to look up its record */
	uint32_t flags;			/**< SCHEDULER_DP_KICK_* */
	uint32_t deadline;		/**< deadline in cycles from now */
};

/**
 * @brief Apply DP readiness and deadline results to the DP threads.
 *
 * The DP thread kernel objects are looked up from the kernel-only DP task
 * records, never from DP task memory. Entries for unknown tasks and for
 * tasks of other cores are skipped. Only the LL user thread may call this,
 * or the LL scheduler in kernel mode without CONFIG_SOF_USERSPACE_LL.
 *
 * @param[in] kicks Array of results.
 * @param[in] count Number of entries, at most SCHEDULER_DP_KICK_MAX.
 * @return Number of skipped entries.
 */
__syscall int scheduler_dp_kick(const struct scheduler_dp_kick *kicks, uint32_t count);

/** @brief Whether DP threads sample the telemetry of their owner heap */
#define SCHEDULER_DP_TEL_SAMPLE (IS_ENABLED(CONFIG_SOF_TELEMETRY_VREGION) && \
				 IS_ENABLED(CONFIG_SOF_VREGION_OWNER_HEAP) && \
				 !IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP))

/**
 * @brief Copy the telemetry counters of the owner heap of the calling DP thread.
 *
 * The owner heap runs without system calls, and kernel threads must not
 * access the region memory, so the DP thread calls this from time to time,
 * with SCHEDULER_DP_TEL_SAMPLE. Its region is found from its kernel DP task
 * record. With user-space LL the LL and IPC user threads sample all regions
 * instead.
 */
__syscall void scheduler_dp_tel_sample(void);

/**
 * @brief Map a shared virtual region into a DP module's memory domain.
 *
 * Takes a reference to @p vreg and adds both its uncached and cached memory
 * partitions to the DP task's memory domain so the DP thread can access a
 * shared DP-to-DP ring buffer. The mapping and reference are released by
 * scheduler_dp_vregion_unmap() or automatically when the DP task is freed.
 *
 * @param[in] mod Processing module owning the target DP task.
 * @param[in] vreg Virtual region to map into the DP module's memory domain.
 * @return 0 on success, -ENOENT if @p mod has no DP task, -EALREADY if already
 *         mapped, -ENOMEM or negative error code on failure.
 */
__syscall int scheduler_dp_vregion_map(struct processing_module *mod, struct vregion *vreg);

/**
 * @brief Unmap a shared virtual region from a DP module's memory domain.
 *
 * Removes the uncached and cached partitions of @p vreg previously mapped by
 * scheduler_dp_vregion_map() and drops the DP task's reference to @p vreg.
 * Safe to call if the DP task has already been freed or @p vreg is not mapped.
 *
 * @param[in] mod Processing module owning the target DP task.
 * @param[in] vreg Virtual region to unmap from the DP module's memory domain.
 */
__syscall void scheduler_dp_vregion_unmap(struct processing_module *mod, struct vregion *vreg);

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/**
 * @brief Get the core of the DP task of a component from its kernel DP task record.
 *
 * The core in the IPC configuration of the component is in module memory,
 * which the DP thread can write, so pipeline_comp_dp_task_free() takes the
 * DP task freeing lock of the core returned by this. In user mode only the
 * IPC user thread may call this.
 *
 * @param[in] dev Component of the DP module, only compared with the records.
 * @return Core of the DP task, also from the record that the DP fault recovery
 *	   keeps for the component page once it has freed the DP task, see
 *	   scheduler_dp_recovered_free(), or -ENOENT if @p dev has no record.
 */
__syscall int scheduler_dp_task_core(const struct comp_dev *dev);

/**
 * @brief Free what the DP fault recovery kept of the DP task of a component.
 *
 * The recovery frees the DP task of a faulted DP thread, but if the component
 * is in a page of the DP area, the module uses it until the host deletes the
 * module, so the recovery keeps the kernel DP task record and the page.
 * pipeline_comp_dp_task_free() calls this when it finds the DP task freed, to
 * free both, with the DP task freeing lock of the core held. Does nothing if
 * @p dev has no such record. In user mode only the IPC user thread may call
 * this.
 *
 * @param[in] dev Component of the DP module, only compared with the records.
 *		  It is freed if it is in a page of the DP area.
 */
__syscall void scheduler_dp_recovered_free(const struct comp_dev *dev);
#endif

#include <zephyr/syscalls/dp_schedule.h>
#else
static inline void scheduler_dp_check_deadline(uint16_t core, uint32_t deadline_clock_ticks)
{
	(void)core;
	(void)deadline_clock_ticks;
}

static inline void scheduler_dp_tel_sample(void) {}

static inline int scheduler_dp_vregion_map(struct processing_module *mod, struct vregion *vreg)
{
	(void)mod;
	(void)vreg;
	return 0;
}

static inline void scheduler_dp_vregion_unmap(struct processing_module *mod, struct vregion *vreg)
{
	(void)mod;
	(void)vreg;
}
#endif

/**
 * @brief Run the DP scheduler after an LL tick.
 *
 * Called by the LL scheduler on each core after all LL tasks complete. With
 * CONFIG_SOF_USERSPACE_APPLICATION and CONFIG_SOF_USERSPACE_LL, the DP task
 * memory is writable by the DP threads, so the calculation runs in the calling
 * LL user thread, and only its results are passed to the kernel with
 * scheduler_dp_kick(). Otherwise this calls scheduler_dp_ll_tick().
 *
 * @param[in] core Core ID of the calling LL scheduler.
 */
void scheduler_dp_ll_post_tick(unsigned int core);

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/**
 * @brief Report that a user thread faulted, if it is a DP thread.
 *
 * Called from k_sys_fatal_error_handler() for a user-mode fault, while
 * @p thread is still the current thread and before z_fatal_error() aborts it.
 * If @p thread is a DP thread, its DP task is marked as faulted and its
 * resources are released later by the recovery work queue of its core. Nothing
 * is freed here, so this is safe to call in exception context.
 *
 * @param[in] thread The faulting thread.
 * @return true if @p thread is a DP thread, false otherwise.
 */
bool scheduler_dp_thread_faulted(k_tid_t thread);

/**
 * @brief Take the per-core lock serializing DP task freeing.
 *
 * Held by the DP fault recovery work, by pipeline_comp_dp_task_free() and by
 * scheduler_dp_task_abort(), so that a DP task is freed exactly once when the
 * host deletes a module whose DP thread has faulted, or when the creation of
 * such a module fails. The record that the recovery keeps for the component
 * page is freed with it held too, see scheduler_dp_recovered_free().
 *
 * @param[in] core Core of the DP task.
 */
void scheduler_dp_free_lock(uint16_t core);

/**
 * @brief Release the lock taken by scheduler_dp_free_lock().
 * @param[in] core Core of the DP task.
 */
void scheduler_dp_free_unlock(uint16_t core);

/**
 * @brief Cancel the DP tick source of a core if no DP task is scheduled on it.
 *
 * The DP fault recovery doesn't cancel it when it removes the last DP task of
 * a core, so pipeline_comp_dp_task_free() calls this when it finds the DP task
 * already freed. Takes the LL scheduler lock and dp_lock, call without them.
 *
 * @param[in] core Core of the DP task.
 */
void scheduler_dp_tick_cancel_idle(uint16_t core);
#else
/*
 * Without the DP fault recovery only the module delete path frees DP tasks, so
 * there is nothing to serialize, and scheduler_dp_task_stop() cancels the DP
 * tick source when the last DP task of a core goes.
 */
static inline void scheduler_dp_free_lock(uint16_t core)
{
	(void)core;
}

static inline void scheduler_dp_free_unlock(uint16_t core)
{
	(void)core;
}

static inline void scheduler_dp_tick_cancel_idle(uint16_t core)
{
	(void)core;
}
#endif

#if CONFIG_SOF_BOOT_TEST_STANDALONE && CONFIG_SOF_USERSPACE_APPLICATION
/* Test hooks: add and remove kernel-only DP task records without a DP task */
int scheduler_dp_test_record_add(struct task *task, struct k_event *event,
				 struct k_thread *thread, uint16_t core,
				 struct processing_module *mod);
void scheduler_dp_test_record_mdom(struct task *task, struct k_mem_domain *mdom);
void scheduler_dp_test_record_del(struct task *task);
#endif

/**
 * @brief Extract telemetry information about Data Processing scheduler tasks.
 *
 * Populates @ref scheduler_props with `COMP_PROCESSING_DOMAIN_DP` and active DP tasks.
 *
 * @param[out] scheduler_props Structure to be filled with DP scheduler properties.
 * @param[in,out] data_off_size Pointer to the current size of scheduler_props buffer.
 */
void scheduler_get_task_info_dp(struct scheduler_props *scheduler_props,
				uint32_t *data_off_size);

/**
 * @brief Events signaled to Data Processing (DP) worker threads.
 */
enum {
	DP_TASK_EVENT_PROCESS	= BIT(0),	/* Need to process data */
	DP_TASK_EVENT_CANCEL	= BIT(1),	/* Thread cancellation */
	DP_TASK_EVENT_IPC	= BIT(2),	/* IPC message */
	DP_TASK_EVENT_IPC_DONE	= BIT(3),	/* IPC processing has completed. */
};

struct bind_info;
struct sof_source;
struct sof_sink;

/*
 * scheduler_dp_thread_ipc() command for the module trigger operation. It isn't
 * an IPC4 message type: SOF_IPC4_GLB_SET_PIPELINE_STATE with COMP_TRIGGER_STOP
 * and COMP_TRIGGER_PREPARE runs the module reset and prepare operations.
 */
#define SCHEDULER_DP_THREAD_TRIGGER	0x100

/*
 * Keeps the scheduler_dp_thread_ipc() flow simple - just one call that does all
 * the IPC-message specific parameter packing internally. This is slightly
 * suboptimal because IPC parameters first have to be collected in this
 * structure and then packed in DP-accessible memory inside
 * scheduler_dp_thread_ipc(). This could be split into two levels, by adding
 * IPC-specific functions like ipc_flatten_pipeline_state() and similar, but
 * that would add multiple functions to the API.
 */
union scheduler_dp_thread_ipc_param {
	const struct bind_info *bind_data;
	/* SOF_IPC4_MOD_INIT_INSTANCE: ext_data points to the caller's stack frame and is
	 * only valid until scheduler_dp_thread_ipc() returns; ipc_thread_flatten() copies
	 * it by value into DP-thread-accessible memory before the DP thread runs init().
	 */
	const struct module_ext_init_data *ext_data;
	struct {
		unsigned int trigger_cmd;
		enum ipc4_pipeline_state state;
		int n_sources;
		struct sof_source **sources;
		int n_sinks;
		struct sof_sink **sinks;
	} pipeline_state;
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
	/* SOF_IPC4_MOD_CONFIG_SET: the value to set; SOF_IPC4_MOD_CONFIG_GET: the value read */
	uint32_t config_param;
};

/**
 * @brief Dispatch an IPC command synchronously to a Data Processing (DP) worker thread.
 *
 * Posts DP_TASK_EVENT_IPC to the thread's event queue and blocks waiting on completion
 * (via dp_sync with a 100 ms timeout) before returning.
 *
 * @param[in,out] pmod Pointer to the processing module descriptor.
 * @param[in] cmd IPC command identifier to execute.
 * @param[in,out] param Parameters payload for the IPC command.
 * @return 0 on success, negative error code on failure.
 */
#if CONFIG_ZEPHYR_DP_SCHEDULER
int scheduler_dp_thread_ipc(struct processing_module *pmod, unsigned int cmd,
			    union scheduler_dp_thread_ipc_param *param);
#else
static inline int scheduler_dp_thread_ipc(struct processing_module *pmod,
					  unsigned int cmd,
					  union scheduler_dp_thread_ipc_param *param)
{
	return 0;
}
#endif
 
/** @}*/

#endif /* __SOF_SCHEDULE_DP_SCHEDULE_H__ */
