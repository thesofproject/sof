// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Tests for the DP task cancel handling of the application DP scheduler: a
 * DP task that scheduler_dp_task_stop() cancels after DP_TASK_EVENT_PROCESS
 * has been delivered to its thread, but before the thread takes dp_lock
 * again, must still terminate.
 *
 * dp_thread_fn() runs in a stand-in DP thread, a kernel thread with a
 * stand-in task and module. scheduler_dp_task_stop() runs in a helper thread,
 * which waits for the DP thread without a timeout. The test only waits for
 * the helper for JOIN_TIMEOUT, so a DP thread that doesn't terminate fails
 * the test instead of hanging it.
 *
 * The test thread is cooperative, so the other threads only run when it
 * blocks, and the helper has a higher priority than the DP thread: the test
 * can let the cancel happen before the DP thread runs. The tests use only
 * their own task, event and threads, apart from dp_lock and dp_sync of the
 * core, so they run with the other boot tests in a normal firmware.
 */

#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/boot_test.h>
#include <sof/lib/cpu.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/zephyr_dp_schedule.h>
#include <sof/schedule/task.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>

#include <stdbool.h>
#include <string.h>

LOG_MODULE_DECLARE(sof_boot_test, LOG_LEVEL_DBG);

#define DP_STACKSIZE		4096
#define HELPER_STACKSIZE	2048
/* the stand-in DP thread has the priority of the real ones, the helper preempts it */
#define DP_PRIO			CONFIG_DP_THREAD_PRIORITY
#define HELPER_PRIO		(CONFIG_DP_THREAD_PRIORITY - 1)
/*
 * A canceled DP thread terminates within a few ms. Keep the timeouts short:
 * boot tests run in the IPC that enables logging, which the host times out.
 */
#define JOIN_TIMEOUT		K_MSEC(100)
#define PROCESS_STALL_MS	200
/* time for the DP thread to handle its events and wait again */
#define SETTLE_MS		10

static struct k_thread dp_thread;
static K_THREAD_STACK_DEFINE(dp_stack, DP_STACKSIZE);
static bool dp_thread_created;

static struct k_thread helper_thread;
static K_THREAD_STACK_DEFINE(helper_stack, HELPER_STACKSIZE);
static bool helper_thread_created;

/* the stand-in DP task, its module and scheduler */
static struct task task;
static struct task_dp_pdata pdata;
static struct k_event event;
static struct processing_module mod;
static struct comp_dev dev;
static struct comp_driver drv;
static struct module_interface ops;
static struct scheduler_dp_data dp_sch;
/* stays on the task list, so that the stop doesn't cancel the DP tick source */
static sys_dnode_t other_task;

enum process_mode {
	PROCESS_RETURN,		/* process() returns at once */
	PROCESS_STALL,		/* process() returns once the task is canceled */
};

/* set before the PROCESS event is posted, so the DP thread sees them */
static bool module_ready;
static enum process_mode process_mode;
static atomic_t process_calls;
static K_SEM_DEFINE(in_process, 0, 1);

static bool dp_cancel_is_ready(struct processing_module *m, struct sof_source **sources,
			       int num_of_sources, struct sof_sink **sinks, int num_of_sinks)
{
	return module_ready;
}

/* The stand-in for process(), task_run() calls it */
static enum task_state dp_cancel_run(void *data)
{
	struct task *t = data;
	unsigned int ms;

	atomic_inc(&process_calls);
	k_sem_give(&in_process);

	if (process_mode == PROCESS_STALL) {
		/* the helper thread sets it in scheduler_dp_task_stop(): read it anew */
		for (ms = 0; ms < PROCESS_STALL_MS; ms++) {
			if (*(volatile enum task_state *)&t->state == SOF_TASK_STATE_CANCEL)
				break;
			k_msleep(1);
		}
	}

	return SOF_TASK_STATE_RESCHEDULE;
}

static void pin_to_this_core(struct k_thread *thread)
{
#ifdef CONFIG_SCHED_CPU_MASK
	zassert_ok(k_thread_cpu_pin(thread, cpu_get_id()));
#endif
}

static bool dp_thread_waiting(void)
{
	char state[32];

	return strstr(k_thread_state_str(&dp_thread, state, sizeof(state)), "pending");
}

static void helper_fn(void *p1, void *p2, void *p3)
{
	scheduler_dp_task_stop(&dp_sch, &task);
}

/* Cancel the task in the helper thread, and wait for it to finish the stop */
static int stop_task(void)
{
	k_thread_create(&helper_thread, helper_stack, K_THREAD_STACK_SIZEOF(helper_stack),
			helper_fn, NULL, NULL, NULL, HELPER_PRIO, 0, K_FOREVER);
	helper_thread_created = true;
	pin_to_this_core(&helper_thread);
	k_thread_start(&helper_thread);

	return k_thread_join(&helper_thread, JOIN_TIMEOUT);
}

/* A DP thread that didn't terminate, and a helper that still waits for it */
static void abort_threads(void)
{
	if (dp_thread_created)
		k_thread_abort(&dp_thread);
	if (helper_thread_created)
		k_thread_abort(&helper_thread);
	dp_thread_created = false;
	helper_thread_created = false;
}

static void dp_cancel_before(void *fixture)
{
	abort_threads();

	memset(&task, 0, sizeof(task));
	memset(&pdata, 0, sizeof(pdata));
	memset(&mod, 0, sizeof(mod));
	memset(&dev, 0, sizeof(dev));
	memset(&drv, 0, sizeof(drv));
	memset(&ops, 0, sizeof(ops));
	memset(&dp_sch, 0, sizeof(dp_sch));

	k_event_init(&event);
	k_sem_reset(&in_process);
	atomic_clear(&process_calls);
	module_ready = true;
	process_mode = PROCESS_RETURN;

	ops.is_ready_to_process = dp_cancel_is_ready;
	drv.adapter_ops = &ops;
	dev.drv = &drv;
	dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_DP;
	mod.dev = &dev;
	/* no delayed start, it needs the period of the module */
	mod.dp_startup_delay = false;

	pdata.event = &event;
	pdata.mod = &mod;
	pdata.thread = &dp_thread;
	pdata.thread_id = &dp_thread;

	task.core = cpu_get_id();
	task.state = SOF_TASK_STATE_QUEUED;
	task.data = &task;
	task.priv_data = &pdata;
	task.ops.run = dp_cancel_run;

	sys_dlist_init(&dp_sch.tasks);
	sys_dlist_append(&dp_sch.tasks, &other_task);
	sys_dlist_append(&dp_sch.tasks, &task.list);

	k_thread_create(&dp_thread, dp_stack, K_THREAD_STACK_SIZEOF(dp_stack),
			dp_thread_fn, &task, NULL, NULL, DP_PRIO, 0, K_FOREVER);
	dp_thread_created = true;
	pin_to_this_core(&dp_thread);
	k_thread_start(&dp_thread);

	/* dp_thread_fn() signals its start, as for the INIT IPC: take it back */
	zassert_ok(k_sem_take(&dp_sync[task.core], K_MSEC(100)), "DP thread didn't start");
	/* let it wait for its events, as a DP thread does between its runs */
	k_msleep(SETTLE_MS);
	zassert_true(dp_thread_waiting(), "DP thread isn't waiting for events");
}

static void dp_cancel_after(void *fixture)
{
	abort_threads();
}

/* A cancel while the DP thread runs process() */
ZTEST(dp_cancel, cancel_in_process)
{
	process_mode = PROCESS_STALL;
	task.state = SOF_TASK_STATE_RUNNING;
	k_event_post(&event, DP_TASK_EVENT_PROCESS);
	zassert_ok(k_sem_take(&in_process, K_MSEC(100)), "process() wasn't called");

	zassert_ok(stop_task(), "DP thread didn't terminate after a cancel in process()");
	zassert_equal(task.state, SOF_TASK_STATE_CANCEL);
	zassert_equal(atomic_get(&process_calls), 1);
}

/*
 * A cancel after DP_TASK_EVENT_PROCESS has been delivered to the waiting DP
 * thread, before the thread ran: the event is delivered when it is posted,
 * so the k_event_set() of the cancel doesn't replace it.
 */
ZTEST(dp_cancel, cancel_before_thread_runs)
{
	task.state = SOF_TASK_STATE_RUNNING;
	k_event_post(&event, DP_TASK_EVENT_PROCESS);

	zassert_ok(stop_task(), "DP thread didn't terminate after a cancel before it ran");
	zassert_equal(task.state, SOF_TASK_STATE_CANCEL);
	zassert_equal(atomic_get(&process_calls), 0, "process() ran for a canceled task");
}

/* A task that isn't ready goes back to QUEUED, and a later cancel still ends it */
ZTEST(dp_cancel, not_ready_requeued)
{
	module_ready = false;
	task.state = SOF_TASK_STATE_RUNNING;
	k_event_post(&event, DP_TASK_EVENT_PROCESS);
	k_msleep(SETTLE_MS);

	zassert_true(dp_thread_waiting(), "DP thread isn't waiting after the run");
	zassert_equal(task.state, SOF_TASK_STATE_QUEUED);
	zassert_equal(atomic_get(&process_calls), 0);

	zassert_ok(stop_task(), "DP thread didn't terminate after a cancel");
	zassert_equal(task.state, SOF_TASK_STATE_CANCEL);
}

ZTEST_SUITE(dp_cancel, NULL, NULL, dp_cancel_before, dp_cancel_after, NULL);
