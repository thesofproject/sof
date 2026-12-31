// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2025 Intel Corporation. All rights reserved.
 *
 * Author: Marcin Szkudlinski
 */

#include <rtos/task.h>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/component.h>
#include <sof/common.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/ipc/common.h>
#include <zephyr/sys/dlist.h>
#include <sof/objpool.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/schedule.h>
#include <sof/schedule/ll_schedule_domain.h>

#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/slist.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <sof/schedule/zephyr_dp_schedule.h>

LOG_MODULE_DECLARE(dp_schedule, CONFIG_SOF_LOG_LEVEL);

/* The DP thread creation and the scheduler_dp_internal_free() system call, which run
 * in kernel mode, are in src/kernel/schedule/zephyr_dp_schedule_application-kernel.c
 */

/* Pack IPC input data */
static int ipc_thread_flatten(unsigned int cmd, const union scheduler_dp_thread_ipc_param *param,
			      struct ipc4_flat *flat)
{
	flat->cmd = cmd;

	/*
	 * FIXME: SOF_IPC4_MOD_* and SOF_IPC4_GLB_* aren't fully orthogonal, but
	 * so far none of the used ones overlap
	 */
	switch (cmd) {
	case SOF_IPC4_MOD_BIND:
	case SOF_IPC4_MOD_UNBIND:
		flat->bind.bu = *param->bind_data->ipc4_data;
		flat->bind.type = param->bind_data->bind_type;
		break;
	case SOF_IPC4_MOD_INIT_INSTANCE:
		if (param->ext_data)
			flat->init_instance = *param->ext_data;
		else
			flat->init_instance = (struct module_ext_init_data){ 0 };
		break;
	case SOF_IPC4_GLB_SET_PIPELINE_STATE:
		flat->pipeline_state.trigger_cmd = param->pipeline_state.trigger_cmd;
		switch (param->pipeline_state.trigger_cmd) {
		case COMP_TRIGGER_STOP:
			break;
		case COMP_TRIGGER_PREPARE:
			if (param->pipeline_state.n_sources > CONFIG_MODULE_MAX_CONNECTIONS ||
			    param->pipeline_state.n_sinks > CONFIG_MODULE_MAX_CONNECTIONS)
				return -ENOMEM;

			flat->pipeline_state.state = param->pipeline_state.state;
			flat->pipeline_state.n_sources = param->pipeline_state.n_sources;
			flat->pipeline_state.n_sinks = param->pipeline_state.n_sinks;
			/* Up to 2 * CONFIG_MODULE_MAX_CONNECTIONS */
			memcpy(flat->pipeline_state.source, param->pipeline_state.sources,
			       flat->pipeline_state.n_sources *
			       sizeof(flat->pipeline_state.source[0]));
			memcpy(flat->pipeline_state.sink, param->pipeline_state.sinks,
			       flat->pipeline_state.n_sinks *
			       sizeof(flat->pipeline_state.sink[0]));
		}
		break;
	case SOF_IPC4_MOD_LARGE_CONFIG_SET:
		flat->set_config.param_id = param->set_config.param_id;
		flat->set_config.position = param->set_config.position;
		flat->set_config.data_offset_size = param->set_config.data_offset_size;
		flat->set_config.fragment_size = param->set_config.fragment_size;
		flat->set_config.data = param->set_config.data;
		break;
	case SOF_IPC4_MOD_LARGE_CONFIG_GET:
		flat->get_config.param_id = param->get_config.param_id;
		flat->get_config.data_offset_size = param->get_config.data_offset_size;
		flat->get_config.fragment_size = param->get_config.fragment_size;
		flat->get_config.data = NULL/*param->get_config.data*/;
		break;
	case SOF_IPC4_MOD_CONFIG_SET:
		flat->config_param = param->config_param;
		break;
	case SOF_IPC4_MOD_CONFIG_GET:
		break;
	case SCHEDULER_DP_THREAD_TRIGGER:
		flat->pipeline_state.trigger_cmd = param->pipeline_state.trigger_cmd;
		break;
	}

	return 0;
}

/* Unpack IPC data and execute a callback */
static void ipc_thread_unflatten_run(struct processing_module *pmod, struct ipc4_flat *flat)
{
	const struct module_interface *const ops = pmod->dev->drv->adapter_ops;
	struct scheduler_dp_task_memory *task_mem = container_of(flat,
								 struct scheduler_dp_task_memory,
								 flat);

	switch (flat->cmd) {
	case SOF_IPC4_MOD_BIND:
		if (ops->bind) {
			struct bind_info bind_data = {
				.ipc4_data = &flat->bind.bu,
				.bind_type = flat->bind.type,
			};

			flat->ret = ops->bind(pmod, &bind_data);
		} else {
			flat->ret = 0;
		}
		break;
	case SOF_IPC4_MOD_UNBIND:
		if (ops->unbind) {
			struct bind_info bind_data = {
				.ipc4_data = &flat->bind.bu,
				.bind_type = flat->bind.type,
			};

			flat->ret = ops->unbind(pmod, &bind_data);
		} else {
			flat->ret = 0;
		}
		break;
	case SOF_IPC4_MOD_DELETE_INSTANCE:
		flat->ret = ops->free ? ops->free(pmod) : 0;
		/* release all module resources here, not in the IPC thread */
		mod_free_all(pmod);
		break;
	case SOF_IPC4_MOD_INIT_INSTANCE:
		/*
		 * Repoint ext_data at the copy ipc_thread_flatten() made in DP-thread-
		 * accessible memory; the original caller-stack copy is out of reach here.
		 */
		pmod->priv.cfg.ext_data = &flat->init_instance;
		flat->ret = ops->init(pmod);
		pmod->priv.cfg.ext_data = NULL;
		/* release what the failed init allocated, here and not in the kernel */
		if (flat->ret)
			mod_free_all(pmod);
		break;
	case SOF_IPC4_GLB_SET_PIPELINE_STATE:
		switch (flat->pipeline_state.trigger_cmd) {
		case COMP_TRIGGER_STOP:
			flat->ret = ops->reset(pmod);
			break;
		case COMP_TRIGGER_PREPARE:
			flat->ret = ops->prepare(pmod,
						 flat->pipeline_state.source,
						 flat->pipeline_state.n_sources,
						 flat->pipeline_state.sink,
						 flat->pipeline_state.n_sinks);
		}
		break;
	case SOF_IPC4_MOD_LARGE_CONFIG_SET:
		flat->ret = ops->set_configuration(pmod, flat->set_config.param_id,
						   flat->set_config.position,
						   flat->set_config.data_offset_size,
						   (const uint8_t *)flat->set_config.data,
						   flat->set_config.fragment_size, NULL, 0);
		break;
	case SOF_IPC4_MOD_LARGE_CONFIG_GET:
		flat->ret = ops->get_configuration(pmod, flat->get_config.param_id,
						   &flat->get_config.data_offset_size,
						   task_mem->pdata.ipc_config_data,
						   flat->get_config.fragment_size);
		if (!flat->ret)
			flat->get_config.data = task_mem->pdata.ipc_config_data;
		break;
	case SOF_IPC4_MOD_CONFIG_SET:
		flat->ret = ops->set_config_param ?
			ops->set_config_param(pmod, flat->config_param) : -ENOEXEC;
		break;
	case SOF_IPC4_MOD_CONFIG_GET:
		flat->ret = ops->get_config_param ?
			ops->get_config_param(pmod, &flat->config_param) : -ENOEXEC;
		break;
	case SCHEDULER_DP_THREAD_TRIGGER:
		flat->ret = ops->trigger ? ops->trigger(pmod, flat->pipeline_state.trigger_cmd) : 0;
		break;
	}
}

/* How long an IPC waits for the DP thread */
#define DP_THREAD_IPC_TIMEOUT_MS	100

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/* How often an IPC checks for a fault of the DP thread while it waits */
#define DP_THREAD_IPC_POLL_MS		5

/*
 * Result of an IPC to a module whose DP thread has faulted. Its DP task is
 * freed by the DP fault recovery, see scheduler_dp_thread_faulted(), so the
 * IPC can't reach a DP thread. Teardown succeeds, so the host can stop,
 * unbind and delete the module and then create it again, anything else fails.
 */
static int scheduler_dp_faulted_ipc_ret(struct processing_module *pmod, unsigned int cmd,
					const union scheduler_dp_thread_ipc_param *param)
{
	int ret = -ENODEV;

	/* check cmd first, param is NULL for SOF_IPC4_MOD_DELETE_INSTANCE */
	switch (cmd) {
	case SOF_IPC4_MOD_UNBIND:
	case SOF_IPC4_MOD_DELETE_INSTANCE:
		ret = 0;
		break;
	case SOF_IPC4_GLB_SET_PIPELINE_STATE:
	case SCHEDULER_DP_THREAD_TRIGGER:
		switch (param->pipeline_state.trigger_cmd) {
		case COMP_TRIGGER_STOP:
		case COMP_TRIGGER_PAUSE:
		case COMP_TRIGGER_RESET:
		case COMP_TRIGGER_XRUN:
			ret = 0;
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}

	LOG_WRN_COMP(pmod->dev, "DP thread faulted, IPC %#x returns %d", cmd, ret);

	return ret;
}

/*
 * Whether the DP thread of @pmod has faulted. The DP task is created before the
 * first DP thread IPC and only freed by the module delete path, after the last
 * one, or by the DP fault recovery, which clears pmod->dev->task before freeing
 * it. The recovery work runs on the core of the module, below the IPC thread
 * priority, so it can only free the task while this thread is blocked: check
 * again after each blocking call.
 *
 * Before the recovery has run, the kernel already sets the pdata->faulted hint
 * when the thread faults, see scheduler_dp_thread_faulted(). Only user threads
 * read it: the kernel doesn't follow pointers in user-writable memory,
 * scheduler_dp_task_ipc_params() checks its own record instead.
 */
static bool scheduler_dp_task_faulted(struct processing_module *pmod)
{
	struct task *task = pmod->dev->task;

	if (!task)
		return true;

	if (!k_is_user_context())
		return false;

	return ((struct task_dp_pdata *)task->priv_data)->faulted;
}

/*
 * Wait for the DP thread to give dp_sync, for up to DP_THREAD_IPC_TIMEOUT_MS. A
 * faulted DP thread never does, so wait in DP_THREAD_IPC_POLL_MS slices and stop
 * as soon as the fault is seen. Waiting for the full timeout instead would make
 * the forwarding of the IPC to the IPC user thread, which has the same timeout,
 * time out first, see ipc_user_forward_cmd(): the late completion of this IPC
 * would then be taken for the completion of the next one.
 */
static int scheduler_dp_thread_ipc_wait(struct processing_module *pmod, unsigned int core)
{
	unsigned int waited;
	int ret = -EAGAIN;

	for (waited = 0; waited < DP_THREAD_IPC_TIMEOUT_MS; waited += DP_THREAD_IPC_POLL_MS) {
		ret = k_sem_take(&dp_sync[core], K_MSEC(DP_THREAD_IPC_POLL_MS));
		if (ret != -EAGAIN || scheduler_dp_task_faulted(pmod))
			break;
	}

	return ret;
}
#else
/**
 * @brief Whether the DP thread of a module has faulted.
 *
 * Without CONFIG_ZEPHYR_DP_FAULT_RECOVERY a fault of a DP thread halts the DSP,
 * so an IPC never finds a faulted DP thread.
 *
 * @param[in] pmod The module.
 * @return Always false.
 */
static inline bool scheduler_dp_task_faulted(struct processing_module *pmod)
{
	ARG_UNUSED(pmod);

	return false;
}

/**
 * @brief Result of an IPC to a module whose DP thread has faulted.
 *
 * Not reached without CONFIG_ZEPHYR_DP_FAULT_RECOVERY: there is no faulted DP
 * thread, and scheduler_dp_task_ipc_params() doesn't return -ENODEV.
 *
 * @param[in] pmod The module.
 * @param[in] cmd The IPC command.
 * @param[in] param The IPC parameters.
 * @return -ENODEV.
 */
static inline int scheduler_dp_faulted_ipc_ret(struct processing_module *pmod, unsigned int cmd,
					       const union scheduler_dp_thread_ipc_param *param)
{
	ARG_UNUSED(pmod);
	ARG_UNUSED(cmd);
	ARG_UNUSED(param);

	return -ENODEV;
}

/**
 * @brief Wait for the DP thread to give dp_sync, for up to DP_THREAD_IPC_TIMEOUT_MS.
 *
 * @param[in] pmod The module.
 * @param[in] core The core of its DP thread.
 * @return 0 when the DP thread gave dp_sync, -EAGAIN on timeout.
 */
static inline int scheduler_dp_thread_ipc_wait(struct processing_module *pmod, unsigned int core)
{
	ARG_UNUSED(pmod);

	return k_sem_take(&dp_sync[core], K_MSEC(DP_THREAD_IPC_TIMEOUT_MS));
}
#endif /* CONFIG_ZEPHYR_DP_FAULT_RECOVERY */

/* Signal an IPC and wait for processing completion */
int scheduler_dp_thread_ipc(struct processing_module *pmod, unsigned int cmd,
			    union scheduler_dp_thread_ipc_param *param)
{
	const void *config_data;
	struct k_event *event;
	struct ipc4_flat *flat;
	unsigned int core;
	int ret;

	if (!pmod) {
		LOG_ERR("no thread module");
		return -EINVAL;
	}

	if (scheduler_dp_task_faulted(pmod))
		return scheduler_dp_faulted_ipc_ret(pmod, cmd, param);

	if (k_is_user_context()) {
		struct task_dp_pdata *pdata = pmod->dev->task->priv_data;

		event = pdata->event;
		flat = pdata->flat;
		config_data = NULL;
		core = pmod->dev->task->core;
	} else {
		/*
		 * The module and its task memory are writable by user threads,
		 * so the kernel takes the DP task objects from its own record.
		 */
		ret = scheduler_dp_task_ipc_params(pmod, &event, &flat, &config_data, &core);
		if (ret == -ENODEV)
			/* faulted, the DP task isn't freed yet */
			return scheduler_dp_faulted_ipc_ret(pmod, cmd, param);
		if (ret) {
			LOG_ERR("no DP task for module");
			return -EINVAL;
		}
	}

	if (cmd == SOF_IPC4_MOD_INIT_INSTANCE) {
		/* Wait for the DP thread to start */
		ret = scheduler_dp_thread_ipc_wait(pmod, core);
		if (scheduler_dp_task_faulted(pmod))
			return scheduler_dp_faulted_ipc_ret(pmod, cmd, param);
		if (ret < 0) {
			LOG_ERR("Failed waiting for DP thread to start: %d", ret);
			return ret;
		}
	}

	unsigned int lock_key = scheduler_dp_lock(core);

	/* the fault recovery may have freed the task while waiting for the lock */
	if (scheduler_dp_task_faulted(pmod)) {
		scheduler_dp_unlock(lock_key);
		return scheduler_dp_faulted_ipc_ret(pmod, cmd, param);
	}

	/* IPCs are serialised */
	flat->ret = -ENOSYS;

	ret = ipc_thread_flatten(cmd, param, flat);
	if (!ret)
		k_event_post(event, DP_TASK_EVENT_IPC);

	scheduler_dp_unlock(lock_key);

	if (ret < 0)
		return ret;

	/* Wait for completion */
	ret = scheduler_dp_thread_ipc_wait(pmod, core);
	/* a DP thread that faulted meanwhile never completes it */
	if (scheduler_dp_task_faulted(pmod))
		return scheduler_dp_faulted_ipc_ret(pmod, cmd, param);
	if (ret < 0) {
		LOG_ERR("Failed waiting for DP thread: %d", ret);
		return ret;
	}

	ret = flat->ret;
	/* the value is in memory that the DP thread can write, it is only data */
	if (!ret && cmd == SOF_IPC4_MOD_CONFIG_GET)
		param->config_param = flat->config_param;

	if (!ret && cmd == SOF_IPC4_MOD_LARGE_CONFIG_GET) {
		/*
		 * A single case of returning data. The kernel only copies from
		 * the buffer in its record, which is NULL if the module had no
		 * get_configuration at init. User threads use the pointer set by
		 * the DP thread, they cannot read more through it than they can
		 * read anyway.
		 */
		if (k_is_user_context())
			config_data = flat->get_config.data;
		if (!config_data)
			return -EINVAL;

		param->get_config.data_offset_size = flat->get_config.data_offset_size;
		return memcpy_s(param->get_config.data, SOF_IPC_MSG_MAX_SIZE,
				config_data, param->get_config.fragment_size);
	}

	return ret;
}

/* Go through all DP tasks and recalculate their readiness and deadlines
 * NOT REENTRANT, called with scheduler_dp_lock() held
 */
void scheduler_dp_recalculate(struct scheduler_dp_data *dp_sch)
{
	struct scheduler_dp_kick kicks[SCHEDULER_DP_KICK_MAX];
	sys_dnode_t *tlist;
	struct task *curr_task;
	struct task_dp_pdata *pdata;
	unsigned int n = 0;

	/*
	 * The task list and task memory are writable by DP threads. This may
	 * run in the LL user thread, see scheduler_dp_ll_post_tick(), so the
	 * DP thread objects are only acted on by scheduler_dp_kick(), which
	 * takes them from the kernel-only task records.
	 */
	SYS_DLIST_FOR_EACH_NODE(&dp_sch->tasks, tlist) {
		curr_task = container_of(tlist, struct task, list);
		pdata = curr_task->priv_data;
		struct processing_module *mod = pdata->mod;
		bool trigger_task = false;
		uint32_t flags = 0;
		uint32_t deadline_cycles = 0;

		/* decrease number of LL ticks/cycles left till the module reaches its deadline */
		if (mod->dp_startup_delay && pdata->ll_cycles_to_start) {
			pdata->ll_cycles_to_start--;
			if (!pdata->ll_cycles_to_start)
				/* delayed start complete, clear startup delay flag.
				 * see dp_startup_delay comment for details
				 */
				mod->dp_startup_delay = false;
		}

		if (curr_task->state == SOF_TASK_STATE_QUEUED &&
		    mod->dev->state >= COMP_STATE_ACTIVE) {
			/* trigger the task */
			curr_task->state = SOF_TASK_STATE_RUNNING;
			trigger_task = true;
			flags |= SCHEDULER_DP_KICK_PROCESS;
		}

		if (curr_task->state == SOF_TASK_STATE_RUNNING) {
			/* (re) calculate deadline for all running tasks */
			/* get module deadline in us */
			uint32_t deadline = module_get_deadline(mod);

			if (!trigger_task && !mod->dp_startup_delay &&
			    pdata->deadline_clock_ticks &&
			    (deadline == 0 ||
			     (int32_t)(dp_sch->last_ll_tick_timestamp -
				       pdata->deadline_clock_ticks) > 0)) {
				telemetry_notify_dp_deadline_miss(curr_task->core);
				pdata->deadline_clock_ticks = 0;
			}

			/* if a deadline cannot be calculated, use a fixed value relative to its
			 * first start
			 */
			if (deadline >= UINT32_MAX / 2 && trigger_task)
				deadline = module_get_lpt(mod);

			if (deadline < UINT32_MAX) {
				/* round down to 1ms */
				deadline = deadline / 1000;

				/* calculate number of ticks */
				deadline = deadline * (CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / 1000);

				if (trigger_task) {
					/* add to "NOW", overflows are OK */
					uint32_t abs_deadline = dp_sch->last_ll_tick_timestamp +
								deadline;

					pdata->deadline_clock_ticks = abs_deadline ? abs_deadline : 1U;
				}

				/* scheduler_dp_kick() adds "NOW" and sets the deadline in Zephyr */
				deadline_cycles = deadline;
				flags |= SCHEDULER_DP_KICK_DEADLINE;
			}
		}

		if (!flags)
			continue;

		kicks[n].task = curr_task;
		kicks[n].flags = flags;
		kicks[n].deadline = deadline_cycles;
		if (++n == ARRAY_SIZE(kicks)) {
			scheduler_dp_kick(kicks, n);
			n = 0;
		}
	}

	if (n)
		scheduler_dp_kick(kicks, n);
}

/* Thread function called in component context, on target core */
void dp_thread_fn(void *p1, void *p2, void *p3)
{
	struct task *task = p1;
	struct task_dp_pdata *task_pdata = task->priv_data;
	struct processing_module *pmod = task_pdata->mod;
	unsigned int lock_key;
	enum task_state state;
	unsigned int runs = 0;
	bool task_stop;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* The IPC thread is waiting for the thread to be started, it can proceed now. */
	k_sem_give(&dp_sync[task->core]);
	LOG_INF_COMP(pmod->dev, "userspace thread started");

	do {
		uint32_t deadline_clock_ticks = 0;
		bool illegal_state = false;
		uint32_t mask = k_event_wait_safe(task_pdata->event,
						  DP_TASK_EVENT_PROCESS | DP_TASK_EVENT_CANCEL |
						  DP_TASK_EVENT_IPC, false, K_FOREVER);

		if (mask & DP_TASK_EVENT_IPC) {
			/* handle IPC */
			LOG_DBG("got IPC wake up for %p state %d", pmod, task->state);
			ipc_thread_unflatten_run(pmod, task_pdata->flat);
			/* the IPCs allocate and free most of the module memory */
			if (SCHEDULER_DP_TEL_SAMPLE)
				scheduler_dp_tel_sample();
			k_sem_give(&dp_sync[task->core]);
		}

		if (mask & DP_TASK_EVENT_PROCESS) {
			bool ready;

			if (task->state == SOF_TASK_STATE_RUNNING) {
				ready = module_is_ready_to_process(pmod, pmod->sources,
								   pmod->num_of_sources,
								   pmod->sinks, pmod->num_of_sinks);
			} else {
				state = task->state;	/* to avoid undefined variable warning */
				ready = false;
			}

			if (ready) {
				if (pmod->dp_startup_delay && !task_pdata->ll_cycles_to_start) {
					/* first time run - use delayed start */
					task_pdata->ll_cycles_to_start =
						module_get_lpt(pmod) / LL_TIMER_PERIOD_US;

					/* in case LPT < LL cycle - delay at least cycle */
					if (!task_pdata->ll_cycles_to_start)
						task_pdata->ll_cycles_to_start = 1;
				}

				state = task_run(task);

				/* like the LL user heap counters, every 1024 runs */
				if (SCHEDULER_DP_TEL_SAMPLE && !(++runs & 0x3ff))
					scheduler_dp_tel_sample();
			}

			lock_key = scheduler_dp_lock(task->core);
			/*
			 * check if task is still running, may have been canceled by external call
			 * if not, set the state returned by run procedure
			 */
			if (ready && task->state == SOF_TASK_STATE_RUNNING) {
				/* checked once dp_lock is released, see below */
				if (!pmod->dp_startup_delay)
					deadline_clock_ticks = task_pdata->deadline_clock_ticks;
				task_pdata->deadline_clock_ticks = 0;
				task->state = state;
				switch (state) {
				case SOF_TASK_STATE_RESCHEDULE:
					/* mark to reschedule, schedule time is already calculated */
					task->state = SOF_TASK_STATE_QUEUED;
					break;

				case SOF_TASK_STATE_CANCEL:
				case SOF_TASK_STATE_COMPLETED:
					/* task already removed from scheduling */
					break;

				default:
					/* illegal state, serious defect, won't happen */
					illegal_state = true;
				}
			} else if (task->state == SOF_TASK_STATE_RUNNING) {
				/*
				* Not ready, back to QUEUED for the next kick. Only for a
				* running task: if scheduler_dp_task_stop() has canceled
				* the task and set its state to SOF_TASK_STATE_CANCEL, do
				* not override this state, so that the thread terminates
				* below. Otherwise it would consume DP_TASK_EVENT_CANCEL
				* on its next wait with the state not matching, and as the
				* task isn't on the scheduler list any more, nothing would
				* wake it again.
				*/
				task_pdata->deadline_clock_ticks = 0;
				task->state = SOF_TASK_STATE_QUEUED;
			}
		} else {
			lock_key = scheduler_dp_lock(task->core);
		}

		/* if true exit the while loop, terminate the thread */
		task_stop = task->state == SOF_TASK_STATE_COMPLETED ||
			task->state == SOF_TASK_STATE_CANCEL;

		scheduler_dp_unlock(lock_key);

		/*
		 * Both can fault this thread: the system call checks the core,
		 * which is in user-writable task memory. dp_lock isn't released
		 * when the thread holding it is aborted, so if this thread faulted
		 * while holding it, DP scheduling, the DP thread IPCs and the DP
		 * fault recovery on this core would block for good.
		 */
		if (deadline_clock_ticks)
			scheduler_dp_check_deadline(task->core, deadline_clock_ticks);
		if (illegal_state)
			k_oops();
	} while (!task_stop);

	/* call task_complete  */
	if (task->state == SOF_TASK_STATE_COMPLETED)
		task_complete(task);
}
