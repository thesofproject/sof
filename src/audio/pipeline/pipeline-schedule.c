// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/pipeline.h>
#include <sof/debug/telemetry/telemetry.h>
#include <rtos/alloc.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/schedule.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <rtos/task.h>
#include <zephyr/spinlock.h>
#include <rtos/string.h>
#include <ipc/header.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <ipc4/module.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <zephyr/sys/__assert.h>

LOG_MODULE_DECLARE(pipe, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(pipe_task);

#ifdef CONFIG_IPC_MAJOR_4
SOF_DEFINE_REG_UUID(pipe_trigger_task);

/*
 * Track a delayed trigger so later trigger tasks cannot overtake
 * it and change the pipeline order requested by the host.
 */
static APP_SYSUSER_BSS struct pipeline *delayed_trigger_owner[CONFIG_CORE_COUNT];
#endif

#if CONFIG_ZEPHYR_DP_SCHEDULER

SOF_DEFINE_REG_UUID(dp_task);

/**
 * current static stack size for each DP component
 * TODO: to be taken from module manifest
 */
#define TASK_DP_STACK_SIZE CONFIG_SOF_STACK_SIZE

#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

static void pipeline_schedule_cancel(struct pipeline *p)
{
	schedule_task_cancel(p->pipe_task);
}

static enum task_state pipeline_task_cmd(struct pipeline *p,
					 struct sof_ipc_reply *reply)
{
	struct comp_dev *host = p->trigger.host;
	int err, cmd = p->trigger.cmd;

	if (!host) {
		int ret;

		p->trigger.cmd = COMP_TRIGGER_NO_ACTION;

		switch (cmd) {
		case COMP_TRIGGER_STOP:
		case COMP_TRIGGER_PAUSE:
			/* if the trigger was aborted, keep the task running */
			if (p->trigger.aborted) {
				ret = SOF_TASK_STATE_RUNNING;
				break;
			}

			/*
			 * if there's a trigger pending, keep the task running until it is executed
			 */
			if (p->trigger.pending)
				ret = SOF_TASK_STATE_RUNNING;
			else
				ret = SOF_TASK_STATE_COMPLETED;
			break;
		case COMP_TRIGGER_PRE_START:
		case COMP_TRIGGER_PRE_RELEASE:
			if (p->status == COMP_STATE_ACTIVE) {
				ret = SOF_TASK_STATE_RUNNING;
				break;
			}
			p->status = COMP_STATE_ACTIVE;
			__fallthrough;
		default:
			ret = SOF_TASK_STATE_RESCHEDULE;
			break;
		}

		p->trigger.aborted = false;
		telemetry_notify_pipeline_change();
		return ret;
	}

	err = pipeline_trigger_run(p, host, cmd);
	if (err < 0) {
		LOG_ERR_PIPE(p, "failed to trigger components: %d", err);
		reply->error = err;
		err = SOF_TASK_STATE_COMPLETED;
	} else {
		switch (cmd) {
		case COMP_TRIGGER_START:
		case COMP_TRIGGER_RELEASE:
			p->status = COMP_STATE_ACTIVE;
			break;
		case COMP_TRIGGER_PRE_START:
		case COMP_TRIGGER_PRE_RELEASE:
			p->status = COMP_STATE_PRE_ACTIVE;
			break;
		case COMP_TRIGGER_STOP:
		case COMP_TRIGGER_PAUSE:
			p->status = COMP_STATE_PAUSED;
		}

		if (err == PPL_STATUS_PATH_STOP) {
			/* comp_trigger() interrupted trigger propagation or an xrun occurred */
			if (p->trigger.aborted && p->status == COMP_STATE_PAUSED) {
				p->status = COMP_STATE_ACTIVE;
				/*
				 * the pipeline aborted a STOP or a PAUSE
				 * command, proceed with copying
				 */
				err = SOF_TASK_STATE_RUNNING;
			} else {
				err = SOF_TASK_STATE_COMPLETED;
			}
		} else if (p->trigger.cmd != cmd) {
			/* PRE stage completed */
			if (p->trigger.delay) {
				telemetry_notify_pipeline_change();
				return SOF_TASK_STATE_RESCHEDULE;
			}
			/* No delay: the final stage has already run too */
			err = SOF_TASK_STATE_RESCHEDULE;
		} else if (p->status == COMP_STATE_PAUSED) {
			/* reset the pipeline components for IPC4 after the STOP trigger */
			if (cmd == COMP_TRIGGER_STOP && IS_ENABLED(CONFIG_IPC_MAJOR_4)) {
				err = pipeline_reset(host->pipeline, host);
				if (err < 0)
					reply->error = err;
			}
			err = SOF_TASK_STATE_COMPLETED;
		} else {
			p->status = COMP_STATE_ACTIVE;
			err = SOF_TASK_STATE_RUNNING;
		}
	}

	p->trigger.cmd = COMP_TRIGGER_NO_ACTION;
	telemetry_notify_pipeline_change();

	ipc_msg_reply(reply);

	return err;
}

#ifndef CONFIG_IPC_MAJOR_4
/** Run IPC3 pipeline trigger and copy processing. */
static enum task_state ipc3_pipeline_task(void *arg)
{
	struct sof_ipc_reply reply = {
		.hdr.cmd = SOF_IPC_GLB_REPLY,
		.hdr.size = sizeof(reply),
	};
	struct pipeline *p = arg;
	int err;

	LOG_DBG_PIPE(p, "entry");

	/* are we in xrun ? */
	if (p->xrun_bytes) {
		/*
		 * This happens when one of the connected pipelines runs into an xrun even before
		 * this pipeline task gets a chance to run. But the host is still waiting for a
		 * trigger IPC response. So, send an error response to prevent it from getting
		 * timed out. No point triggering the pipeline in this case. It will be stopped
		 * anyway by the host.
		 */
		if (p->trigger.cmd != COMP_TRIGGER_NO_ACTION) {
			struct sof_ipc_reply reply = {
				.hdr.cmd = SOF_IPC_GLB_REPLY,
				.hdr.size = sizeof(reply),
				.error = -EPIPE,
			};

			p->trigger.cmd = COMP_TRIGGER_NO_ACTION;

			ipc_msg_reply(&reply);
		}

		/* try to recover */
		err = pipeline_xrun_recover(p);
		if (err < 0)
			/* skip copy if still in xrun */
			return SOF_TASK_STATE_COMPLETED;
	}

	if (p->trigger.delay) {
		p->trigger.delay--;
		return SOF_TASK_STATE_RESCHEDULE;
	}

	if (p->trigger.cmd != COMP_TRIGGER_NO_ACTION) {
		/* Process an offloaded command */
		err = pipeline_task_cmd(p, &reply);
		if (err != SOF_TASK_STATE_RUNNING)
			return err;
	}

	if (p->status == COMP_STATE_PAUSED)
		/*
		 * One of pipelines, being stopped, but not the one, that
		 * triggers all components
		 */
		return SOF_TASK_STATE_COMPLETED;

	/*
	 * The first execution of the pipeline task above has triggered all
	 * pipeline components. Subsequent iterations actually perform data
	 * copying below.
	 */
	err = pipeline_copy(p);
	if (err < 0) {
		/* try to recover */
		err = pipeline_xrun_recover(p);
		if (err < 0) {
			LOG_ERR_PIPE(p, "xrun recovery failed! pipeline is stopped.");
			telemetry_notify_pipeline_change();
			/* failed - host will stop this pipeline */
			return SOF_TASK_STATE_COMPLETED;
		}
	}

	LOG_DBG_PIPE(p, "sched");

	return SOF_TASK_STATE_RESCHEDULE;
}

#else /* CONFIG_IPC_MAJOR_4 */

/** Run an IPC4 pipeline trigger task. */
static enum task_state ipc4_pipeline_trigger_task(void *arg)
{
	struct sof_ipc_reply reply = {
		.hdr.cmd = SOF_IPC_GLB_REPLY,
		.hdr.size = sizeof(reply),
	};
	struct pipeline *p = arg;
	enum task_state state;
	struct pipeline *owner = delayed_trigger_owner[p->core];

	/* some other trigger task is still waiting for its delayed trigger */
	if (owner && owner != p)
		return SOF_TASK_STATE_RESCHEDULE;

	if (p->xrun_bytes) {
		delayed_trigger_owner[p->core] = NULL;

		if (p->trigger.cmd != COMP_TRIGGER_NO_ACTION) {
			p->trigger.cmd = COMP_TRIGGER_NO_ACTION;
			reply.error = -EPIPE;
			ipc_msg_reply(&reply);
		}

		return SOF_TASK_STATE_COMPLETED;
	}

	if (p->trigger.delay) {
		delayed_trigger_owner[p->core] = p;
		p->trigger.delay--;
		return SOF_TASK_STATE_RESCHEDULE;
	}

	if (p->trigger.cmd == COMP_TRIGGER_NO_ACTION) {
		delayed_trigger_owner[p->core] = NULL;
		return SOF_TASK_STATE_COMPLETED;
	}

	state = pipeline_task_cmd(p, &reply);
	if (state == SOF_TASK_STATE_RESCHEDULE && p->trigger.delay) {
		delayed_trigger_owner[p->core] = p;
		return state;
	}

	delayed_trigger_owner[p->core] = NULL;

	/* RUNNING means that the independent copy task should keep running. */
	return state == SOF_TASK_STATE_RUNNING ? SOF_TASK_STATE_COMPLETED : state;
}

/** Run IPC4 pipeline copy processing. */
static enum task_state ipc4_pipeline_copy_task(void *arg)
{
	struct pipeline *p = arg;
	int err;

	LOG_DBG_PIPE(p, "entry");

	/* are we in xrun ? */
	if (p->xrun_bytes) {
		/* try to recover */
		err = pipeline_xrun_recover(p);
		if (err < 0)
			/* skip copy if still in xrun */
			return SOF_TASK_STATE_COMPLETED;
	}

	/* Do not copy until the pipeline trigger sequence has completed. */
	if (task_is_active(p->trigger_task))
		return SOF_TASK_STATE_RESCHEDULE;

	if (p->status == COMP_STATE_PAUSED)
		return SOF_TASK_STATE_COMPLETED;

	err = pipeline_copy(p);
	if (err < 0) {
		/* try to recover */
		err = pipeline_xrun_recover(p);
		if (err < 0) {
			LOG_ERR_PIPE(p, "xrun recovery failed! pipeline is stopped.");
			telemetry_notify_pipeline_change();
			/* failed - host will stop this pipeline */
			return SOF_TASK_STATE_COMPLETED;
		}
	}

	LOG_DBG_PIPE(p, "sched");

	return SOF_TASK_STATE_RESCHEDULE;
}

/** Allocate and initialize an IPC4 pipeline trigger task. */
static struct task *ipc4_pipeline_trigger_task_init(struct pipeline *p, uint32_t type)
{
	struct task *task;

	task = sof_ctx_alloc(p->alloc, SOF_MEM_FLAG_USER, sizeof(*task), 0);
	if (!task)
		return NULL;

	memset(task, 0, sizeof(*task));

	/* All trigger tasks use the highest priority, regardless of pipeline priority. */
	if (schedule_task_init_ll(task, SOF_UUID(pipe_trigger_task_uuid), type, -1,
				  ipc4_pipeline_trigger_task, p, p->core, 0) < 0) {
		sof_ctx_free(p->alloc, task);
		return NULL;
	}

	return task;
}
#endif /* CONFIG_IPC_MAJOR_4 */

static struct task *pipeline_task_init(struct pipeline *p, uint32_t type)
{
	struct pipeline_task *task = NULL;

	task = sof_ctx_alloc(p->alloc, SOF_MEM_FLAG_USER,
			     sizeof(*task), 0);
	if (!task)
		return NULL;

	memset(task, 0, sizeof(*task));

	if (schedule_task_init_ll(&task->task, SOF_UUID(pipe_task_uuid), type,
				  p->priority,
#ifdef CONFIG_IPC_MAJOR_4
				  ipc4_pipeline_copy_task,
#else
				  ipc3_pipeline_task,
#endif
				  p, p->core, 0) < 0) {
		sof_ctx_free(p->alloc, task);
		return NULL;
	}

	task->sched_comp = p->sched_comp;
	task->registrable = p == p->sched_comp->pipeline;

	return &task->task;
}

void pipeline_schedule_config(struct pipeline *p, uint32_t sched_id,
			      uint32_t core, uint32_t period,
			      uint32_t period_mips, uint32_t frames_per_sched,
			      uint32_t time_domain)
{
	p->sched_id = sched_id;
	p->core = core;
	p->period = period;
	p->period_mips = period_mips;
	p->frames_per_sched = frames_per_sched;
	p->time_domain = time_domain;
}

/* trigger connected pipelines: either immediately or schedule them */
void pipeline_schedule_triggered(struct pipeline_walk_context *ctx,
				 int cmd)
{
	struct pipeline_data *ppl_data = ctx->comp_data;
	sys_dnode_t *tlist;
	struct pipeline *p;

#ifdef CONFIG_IPC_MAJOR_4
	/*
	 * With IPC4, each pipeline is triggered separately. Exactly 1 pipeline
	 * is expected in the pipelines list (it's unclear whether an empty list
	 * should be tolerated).
	 */
	__ASSERT_NO_MSG(!sys_dlist_has_multiple_nodes(&ctx->pipelines));
#endif

	/*
	 * Block scheduler execution when adding tasks or removing them
	 * from the scheduler list. Without that scheduling can begin
	 * immediately before all pipelines achieved a consistent state.
	 */
	int sched_core = ppl_data->start->ipc_config.core;
	uint32_t key = ll_sch_lock(sched_core);

	switch (cmd) {
	case COMP_TRIGGER_PAUSE:
	case COMP_TRIGGER_STOP:
		SYS_DLIST_FOR_EACH_NODE(&ctx->pipelines, tlist) {
			p = container_of(tlist, struct pipeline, list);
			if (pipeline_is_timer_driven(p) &&
			    p->status != COMP_STATE_PAUSED) {
				/*
				 * Paused pipelines have their tasks stopped
				 * already, use a running pipeline to trigger
				 * components.
				 */
				p->trigger.cmd = cmd;
				p->trigger.pending = true;
				p->trigger.host = ppl_data->start;
				ppl_data->start = NULL;
#ifdef CONFIG_IPC_MAJOR_4
				if (schedule_task(p->trigger_task, 0, 0) < 0)
					LOG_ERR_PIPE(p, "failed to schedule trigger task");
#endif
			} else {
				pipeline_schedule_cancel(p);
				p->status = COMP_STATE_PAUSED;
			}
		}
		break;
	case COMP_TRIGGER_PRE_RELEASE:
	case COMP_TRIGGER_PRE_START:
		SYS_DLIST_FOR_EACH_NODE(&ctx->pipelines, tlist) {
			p = container_of(tlist, struct pipeline, list);
			p->xrun_bytes = 0;
			if (pipeline_is_timer_driven(p)) {
				/*
				 * Use the first of connected pipelines to
				 * trigger, mark all other connected pipelines
				 * active immediately.
				 */
				p->trigger.cmd = cmd;
				p->trigger.pending = true;
				p->trigger.host = ppl_data->start;
				ppl_data->start = NULL;
#ifdef CONFIG_IPC_MAJOR_4
				if (schedule_task(p->trigger_task, 0, 0) < 0)
					LOG_ERR_PIPE(p, "failed to schedule trigger task");
#endif
			} else {
				p->status = COMP_STATE_ACTIVE;
			}
			pipeline_schedule_copy(p, 0);
		}
		break;
	case COMP_TRIGGER_XRUN:
		SYS_DLIST_FOR_EACH_NODE(&ctx->pipelines, tlist) {
			p = container_of(tlist, struct pipeline, list);
			if (!p->xrun_bytes)
				/*
				 * the exact number of xrun bytes is unused,
				 * just make it non-0
				 */
				p->xrun_bytes = 1;
		}
	}
	ll_sch_unlock(sched_core, key);
}

int pipeline_comp_ll_task_init(struct pipeline *p)
{
	uint32_t type;

	/* right now we always consider pipeline as a low latency
	 * component, but it may change in the future
	 */
	type = pipeline_is_timer_driven(p) ? SOF_SCHEDULE_LL_TIMER :
		SOF_SCHEDULE_LL_DMA;

#ifdef CONFIG_IPC_MAJOR_4
	if (!p->trigger_task) {
		p->trigger_task = ipc4_pipeline_trigger_task_init(p, type);
		if (!p->trigger_task) {
			LOG_ERR_PIPE(p, "trigger task init failed");
			return -ENOMEM;
		}
	}
#endif

	/* initialize task if necessary */
	if (!p->pipe_task) {
		p->pipe_task = pipeline_task_init(p, type);
		if (!p->pipe_task) {
			LOG_ERR_PIPE(p, "task init failed");
			return -ENOMEM;
		}
	}

	return 0;
}

/** Free pipeline LL tasks and release delayed-trigger ownership. */
void pipeline_comp_ll_task_free(struct pipeline *p)
{
#ifdef CONFIG_IPC_MAJOR_4
	if (p->trigger_task) {
#if !CONFIG_LIBRARY || UNIT_TEST
		schedule_task_free(p->trigger_task);
#endif
	}

	/*
	 * Since the task has now been removed from the scheduler, a possible race
	 * with LL between the check and store below cannot cause any harm: other
	 * tasks do nothing when they see another owner. Therefore, LL locking can
	 * be skipped here.
	 */
	if (delayed_trigger_owner[p->core] == p)
		delayed_trigger_owner[p->core] = NULL;

	if (p->trigger_task)
		sof_ctx_free(p->alloc, p->trigger_task);
#endif

	if (p->pipe_task) {
#if !CONFIG_LIBRARY || UNIT_TEST
		schedule_task_free(p->pipe_task);
#endif
		sof_ctx_free(p->alloc, p->pipe_task);
	}
}

#if CONFIG_ZEPHYR_DP_SCHEDULER
static enum task_state dp_task_run(void *data)
{
	struct processing_module *mod = data;

	int ret = module_process_sink_src(mod, mod->sources, mod->num_of_sources,
					  mod->sinks, mod->num_of_sinks);
	if (ret)
		pipeline_comp_copy_error_notify(mod->dev, ret);

	return SOF_TASK_STATE_RESCHEDULE;
}

int pipeline_comp_dp_task_init(const struct scheduler_dp_module *dpm,
			       const struct module_ext_init_data *ext_init)
{
	struct comp_dev *comp = dpm->dev;
	size_t stack_size = TASK_DP_STACK_SIZE;
	struct task_ops ops  = {
		.run		= dp_task_run,
		.get_deadline	= NULL,
		.complete	= NULL
	};

#if CONFIG_SOF_USERSPACE_PROXY
	unsigned int flags = dpm->mod->user_ctx ? K_USER : 0;
#else
	unsigned int flags = IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0;
#endif

	if (ext_init && ext_init->dp_data) {
		/* the request is in the host mailbox, read it once */
		uint32_t stack_bytes = ext_init->dp_data->stack_bytes;

		if (stack_bytes > 0) {
			stack_size = MAX(stack_bytes, CONFIG_ZEPHYR_DP_SCHEDULER_MIN_STACK_SIZE);
			LOG_INF_COMP(comp, "stack size set to %zu, %u requested, min allowed %zu",
				  stack_size, stack_bytes,
				  CONFIG_ZEPHYR_DP_SCHEDULER_MIN_STACK_SIZE);
		}
	}

	return scheduler_dp_task_init(&comp->task, SOF_UUID(dp_task_uuid), &ops, dpm,
				      stack_size, flags);
}

void pipeline_comp_dp_task_free(struct comp_dev *comp)
{
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	/*
	 * If the DP thread has faulted, the DP fault recovery frees the task
	 * with the free lock of its core held, clears comp->task and takes the
	 * kernel-only DP task record off the live records, see
	 * scheduler_dp_thread_faulted(). If the component is in a page of the
	 * DP area, the recovery keeps the record for the page, which is freed
	 * here. So take the core from that record, not from comp->ipc_config,
	 * which the DP thread can write, and look the record up again with the
	 * lock held: whichever frees the task first, the other one finds it
	 * freed.
	 */
	int core = scheduler_dp_task_core(comp);
	bool freed = false;

	if (core >= 0) {
		scheduler_dp_free_lock(core);
		/*
		 * The task, or what the recovery kept of it: both free the
		 * component if it is in a page of the DP area, don't use comp
		 * after this.
		 */
		if (scheduler_dp_task_core(comp) == core) {
			if (comp->task) {
				schedule_task_free(comp->task);
				freed = true;
			} else {
				scheduler_dp_recovered_free(comp);
			}
		}
		scheduler_dp_free_unlock(core);
	}

	/*
	 * The recovery leaves the DP tick source running when it frees the last
	 * DP task of a core, stop it if the core has no DP task left. That is
	 * this core: modules are freed on their core, see ipc_comp_free().
	 */
	if (!freed)
		scheduler_dp_tick_cancel_idle(cpu_get_id());
#else
	/* frees the component page of a DP module: comp is gone after this */
	if (comp->task)
		schedule_task_free(comp->task);
#endif
}
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

void pipeline_comp_trigger_sched_comp(struct pipeline *p,
				      struct comp_dev *comp,
				      struct pipeline_walk_context *ctx)
{
	/* only required by the scheduling component or sink component
	 * on pipeline without one
	 */
	if (dev_comp_id(p->sched_comp) != dev_comp_id(comp) &&
	    (pipeline_id(p) == pipeline_id(p->sched_comp->pipeline) ||
	     dev_comp_id(p->sink_comp) != dev_comp_id(comp)))
		return;

	/* add for later schedule */
	sys_dlist_append(&ctx->pipelines, &p->list);
}

/* notify pipeline that this component requires buffers emptied/filled */
void pipeline_schedule_copy(struct pipeline *p, uint64_t start)
{
	/*
	 * With connected pipelines some pipelines can be re-used for multiple
	 * streams. E.g. if playback pipelines A and B are connected on a mixer,
	 * belonging to pipeline C, leading to a DAI, if A is already streaming,
	 * when we attempt to start B, we don't need to schedule pipeline C -
	 * it's already running.
	 */
	if (task_is_active(p->pipe_task))
		return;

	if (p->sched_next && task_is_active(p->sched_next->pipe_task))
		schedule_task_before(p->pipe_task, start, p->period,
				     p->sched_next->pipe_task);
	else if (p->sched_prev && task_is_active(p->sched_prev->pipe_task))
		schedule_task_after(p->pipe_task, start, p->period,
				    p->sched_prev->pipe_task);
	else
		schedule_task(p->pipe_task, start, p->period);
}
