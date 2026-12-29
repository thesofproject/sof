// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Tests for scheduler_dp_kick(): the DP thread objects are taken from the
 * kernel-only DP task records, never from the caller, and only the LL user
 * thread may call it.
 *
 * Also tests the fast_get() references that the DP task records keep, and
 * the fast_get_dp() and fast_put_dp() system calls that use them.
 */

#include <sof/boot_test.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/lib/cpu.h>
#include <sof/lib/fast-get.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/userspace/syscall_caller.h>
#include <sof/schedule/task.h>

#include <zephyr/app_memory/app_memdomain.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(sof_boot_test, LOG_LEVEL_DBG);

#define USER_STACKSIZE	2048
#define TEST_DEADLINE	1000

/* registry slot used for the test thread, not used by any LL thread here */
#define TEST_LL_ROLE_CORE	(CONFIG_CORE_COUNT - 1)

static struct k_thread user_thread;
static K_THREAD_STACK_DEFINE(user_stack, USER_STACKSIZE);

/* stand-in DP thread, never started, only its deadline is checked */
static struct k_thread dp_thread;
static K_THREAD_STACK_DEFINE(dp_stack, 512);
static struct k_event dp_event;

/* DP tasks, only their addresses are used as record keys */
static struct task task_here;
static struct task task_other_core;
static struct task task_unknown;

static struct scheduler_dp_kick kernel_only_kicks[1];

enum kick_test_case {
	/* kick the task of this core */
	KICK_THIS_CORE,
	/* kick the task of another core */
	KICK_OTHER_CORE,
	/* kick a task without a record */
	KICK_UNKNOWN_TASK,
	/* pass more entries than allowed */
	KICK_TOO_MANY,
	/* pass a kernel address as the array */
	KICK_KERNEL_ARRAY,
};

static void dp_thread_fn(void *p1, void *p2, void *p3)
{
}

static void user_function(void *p1, void *p2, void *p3)
{
	enum kick_test_case test_case = (enum kick_test_case)(uintptr_t)p1;
	struct scheduler_dp_kick kicks[SCHEDULER_DP_KICK_MAX + 1] = {
		[0] = {
			.flags = SCHEDULER_DP_KICK_PROCESS | SCHEDULER_DP_KICK_DEADLINE,
			.deadline = TEST_DEADLINE,
		},
	};

	zassert_true(k_is_user_context(), "isn't user");

	switch (test_case) {
	case KICK_THIS_CORE:
		kicks[0].task = &task_here;
		zassert_equal(scheduler_dp_kick(kicks, 1), 0);
		return;
	case KICK_OTHER_CORE:
		kicks[0].task = &task_other_core;
		zassert_equal(scheduler_dp_kick(kicks, 1), 1);
		return;
	case KICK_UNKNOWN_TASK:
		kicks[0].task = &task_unknown;
		zassert_equal(scheduler_dp_kick(kicks, 1), 1);
		return;
	case KICK_TOO_MANY:
		(void)scheduler_dp_kick(kicks, ARRAY_SIZE(kicks));
		break;
	case KICK_KERNEL_ARRAY:
		(void)scheduler_dp_kick(kernel_only_kicks, 1);
		break;
	default:
		zassert_unreachable("unknown test case");
	}

	zassert_unreachable("syscall security check did not fault");
}

static void run_case(enum kick_test_case test_case, bool register_ll, bool expect_fault)
{
	int ret;

	k_thread_create(&user_thread, user_stack, USER_STACKSIZE,
			user_function, (void *)(uintptr_t)test_case, NULL, NULL,
			-1, K_USER, K_FOREVER);
	k_mem_domain_add_thread(zephyr_ll_mem_domain(), &user_thread);
	/* records are checked against the core the kick runs on */
	zassert_equal(k_thread_cpu_pin(&user_thread, cpu_get_id()), 0);

	if (register_ll)
		sof_sysuser_thread_set(SOF_SYSUSER_LL, TEST_LL_ROLE_CORE, &user_thread);
	if (expect_fault)
		sof_boot_test_set_fault_valid(&user_thread);

	k_thread_start(&user_thread);
	ret = k_thread_join(&user_thread, K_FOREVER);

	sof_sysuser_thread_set(SOF_SYSUSER_LL, TEST_LL_ROLE_CORE, NULL);
	sof_boot_test_set_fault_valid(NULL);

	zassert_equal(ret, 0, "user thread join failed: %d", ret);
}

static void *dp_kick_setup(void)
{
	unsigned int other_core = (cpu_get_id() + 1) % CONFIG_CORE_COUNT;

	k_event_init(&dp_event);
	k_thread_create(&dp_thread, dp_stack, K_THREAD_STACK_SIZEOF(dp_stack),
			dp_thread_fn, NULL, NULL, NULL, 0, 0, K_FOREVER);

	zassert_equal(scheduler_dp_test_record_add(&task_here, &dp_event, &dp_thread,
						   cpu_get_id(), NULL), 0);
	zassert_equal(scheduler_dp_test_record_add(&task_other_core, &dp_event, &dp_thread,
						   other_core, NULL), 0);

	return NULL;
}

static void dp_kick_teardown(void *fixture)
{
	scheduler_dp_test_record_del(&task_here);
	scheduler_dp_test_record_del(&task_other_core);
	k_thread_abort(&dp_thread);
}

static void dp_kick_before(void *fixture)
{
	k_event_clear(&dp_event, UINT32_MAX);
}

ZTEST(userspace_dp_kick, ll_thread_kicks_own_core_task)
{
	uint32_t before = k_cycle_get_32();
	uint32_t after;
	uint32_t start;

	run_case(KICK_THIS_CORE, true, false);
	after = k_cycle_get_32();

	zassert_equal(k_event_test(&dp_event, UINT32_MAX), DP_TASK_EVENT_PROCESS);

	/* the deadline is relative to the time of the call */
	start = (uint32_t)dp_thread.base.prio_deadline - TEST_DEADLINE;
	zassert_true(start - before <= after - before, "unexpected deadline");
}

ZTEST(userspace_dp_kick, other_core_task_skipped)
{
	if (CONFIG_CORE_COUNT < 2)
		ztest_test_skip();

	run_case(KICK_OTHER_CORE, true, false);
	zassert_equal(k_event_test(&dp_event, UINT32_MAX), 0);
}

ZTEST(userspace_dp_kick, unknown_task_skipped)
{
	run_case(KICK_UNKNOWN_TASK, true, false);
	zassert_equal(k_event_test(&dp_event, UINT32_MAX), 0);
}

ZTEST(userspace_dp_kick, unregistered_thread_rejected)
{
	run_case(KICK_THIS_CORE, false, true);
	zassert_equal(k_event_test(&dp_event, UINT32_MAX), 0);
}

ZTEST(userspace_dp_kick, too_many_entries_rejected)
{
	run_case(KICK_TOO_MANY, true, true);
}

ZTEST(userspace_dp_kick, kernel_array_rejected)
{
	run_case(KICK_KERNEL_ARRAY, true, true);
}

ZTEST(userspace_dp_kick, fast_get_record)
{
	/* only the addresses are used, as record keys and copy pointers */
	static struct task task_fg;
	static struct processing_module fg_mod, other_mod;
	static uint8_t copy[2];
	struct k_heap *heap_key = (struct k_heap *)&copy[1];
	struct k_mem_domain *mdom;
	struct vregion *vreg;
	struct k_heap *heap;

	zassert_ok(scheduler_dp_test_record_add(&task_fg, &dp_event, &dp_thread, cpu_get_id(),
						&fg_mod));

	zassert_ok(scheduler_dp_fast_get_add(&fg_mod, copy, heap_key));
	/* the same copy twice, two references */
	zassert_ok(scheduler_dp_fast_get_add(&fg_mod, copy, heap_key));
	zassert_equal(scheduler_dp_fast_get_add(&other_mod, copy, heap_key), -ENOENT);

	/* only references the task holds, with the objects from the record */
	zassert_equal(scheduler_dp_fast_get_del(&fg_mod, &copy[1], &mdom, &vreg, &heap), -EINVAL);
	zassert_equal(scheduler_dp_fast_get_del(&other_mod, copy, &mdom, &vreg, &heap), -ENOENT);
	zassert_ok(scheduler_dp_fast_get_del(&fg_mod, copy, &mdom, &vreg, &heap));
	zassert_equal(heap, heap_key);
	zassert_is_null(vreg);
	zassert_is_null(mdom);
	zassert_ok(scheduler_dp_fast_get_del(&fg_mod, copy, &mdom, &vreg, &heap));
	zassert_equal(scheduler_dp_fast_get_del(&fg_mod, copy, &mdom, &vreg, &heap), -EINVAL);

	/* references left are released with the record */
	zassert_ok(scheduler_dp_fast_get_add(&fg_mod, copy, heap_key));
	scheduler_dp_test_record_del(&task_fg);
	zassert_equal(scheduler_dp_fast_get_del(&fg_mod, copy, &mdom, &vreg, &heap), -ENOENT);
}

ZTEST_SUITE(userspace_dp_kick, sof_boot_test_standalone_predicate, dp_kick_setup,
	    dp_kick_before, NULL, dp_kick_teardown);

#if CONFIG_FAST_GET && CONFIG_SOF_VREGION_OWNER_HEAP && FAST_GET_STAGED
/* more than FAST_GET_MAX_COPY_SIZE: a shared copy that the kernel makes */
#define DPFG_SIZE	(FAST_GET_MAX_COPY_SIZE + 1000)

K_APPMEM_PARTITION_DEFINE(dp_fg_part);

/* source data and results, the DP thread reads and writes them */
K_APP_BMEM(dp_fg_part) static uint8_t dpfg_data[DPFG_SIZE];
K_APP_BMEM(dp_fg_part) static const void *dpfg_ptr;
K_APP_BMEM(dp_fg_part) static const void *dpfg_bad_ptr;
K_APP_BMEM(dp_fg_part) static bool dpfg_copy_ok;
K_APP_BMEM(dp_fg_part) static int dpfg_ret;
/*
 * 1 when the thread started, 2 when it completed its case. A zassert in the
 * thread would fault too, so the kernel side checks the results instead.
 */
K_APP_BMEM(dp_fg_part) static unsigned int dpfg_steps;

/* kernel-only, the DP thread must not get a copy of it */
static uint8_t dpfg_kernel_data[DPFG_SIZE];

/*
 * Only the addresses are used, as record keys. The record of dpfg_mod has
 * user_thread as its DP thread, the record of dpfg_other_mod another thread,
 * dpfg_unknown_mod has no record.
 */
static struct task dpfg_task, dpfg_other_task;
static struct processing_module dpfg_mod, dpfg_other_mod, dpfg_unknown_mod;

/* the memory domain of the DP thread, as a DP task has one */
static struct k_mem_domain dpfg_domain;

enum dp_fast_get_test_case {
	/* get a copy of dpfg_data, check it, keep it in dpfg_ptr */
	DPFG_GET,
	/* check the copy in dpfg_ptr */
	DPFG_READ,
	/* put dpfg_ptr */
	DPFG_PUT,
	/* put dpfg_ptr and then dpfg_data, neither has a reference */
	DPFG_PUT_UNREFERENCED,
	/* get with the module of another DP thread */
	DPFG_GET_OTHER_THREAD,
	/* put dpfg_ptr with the module of another DP thread */
	DPFG_PUT_OTHER_THREAD,
	/* get with a module that has no DP task */
	DPFG_GET_UNKNOWN_MOD,
	/* get a copy of kernel memory */
	DPFG_GET_KERNEL_DATA,
};

static void dpfg_user_function(void *p1, void *p2, void *p3)
{
	enum dp_fast_get_test_case test_case = (enum dp_fast_get_test_case)(uintptr_t)p1;

	dpfg_steps = 1;

	switch (test_case) {
	case DPFG_GET:
		dpfg_ptr = fast_get_dp(&dpfg_mod, dpfg_data, DPFG_SIZE);
		dpfg_copy_ok = dpfg_ptr && dpfg_ptr != dpfg_data &&
			       !memcmp(dpfg_ptr, dpfg_data, DPFG_SIZE);
		break;
	case DPFG_READ:
		dpfg_copy_ok = !memcmp(dpfg_ptr, dpfg_data, DPFG_SIZE);
		break;
	case DPFG_PUT:
		dpfg_ret = fast_put_dp(&dpfg_mod, dpfg_ptr);
		break;
	case DPFG_PUT_UNREFERENCED:
		dpfg_ret = fast_put_dp(&dpfg_mod, dpfg_ptr);
		if (dpfg_ret == -EINVAL)
			dpfg_ret = fast_put_dp(&dpfg_mod, dpfg_data);
		break;
	case DPFG_GET_OTHER_THREAD:
		dpfg_bad_ptr = fast_get_dp(&dpfg_other_mod, dpfg_data, DPFG_SIZE);
		break;
	case DPFG_PUT_OTHER_THREAD:
		dpfg_ret = fast_put_dp(&dpfg_other_mod, dpfg_ptr);
		break;
	case DPFG_GET_UNKNOWN_MOD:
		dpfg_bad_ptr = fast_get_dp(&dpfg_unknown_mod, dpfg_data, DPFG_SIZE);
		break;
	case DPFG_GET_KERNEL_DATA:
		dpfg_bad_ptr = fast_get_dp(&dpfg_mod, dpfg_kernel_data, DPFG_SIZE);
		break;
	}

	dpfg_steps = 2;
}

static void run_dpfg_case(enum dp_fast_get_test_case test_case, bool expect_fault)
{
	int ret;

	dpfg_steps = 0;
	k_thread_create(&user_thread, user_stack, USER_STACKSIZE,
			dpfg_user_function, (void *)(uintptr_t)test_case, NULL, NULL,
			-1, K_USER, K_FOREVER);
	zassert_ok(k_mem_domain_add_thread(&dpfg_domain, &user_thread));

	if (expect_fault)
		sof_boot_test_set_fault_valid(&user_thread);

	k_thread_start(&user_thread);
	ret = k_thread_join(&user_thread, K_FOREVER);

	sof_boot_test_set_fault_valid(NULL);

	zassert_equal(ret, 0, "user thread join failed: %d", ret);
	/* a fault only in the system call */
	zassert_equal(dpfg_steps, expect_fault ? 1 : 2, "case %d steps %u", test_case,
		      dpfg_steps);
}

static void *dp_fast_get_setup(void)
{
	struct k_mem_partition *parts[] = { &dp_fg_part };
	int i;

	for (i = 0; i < DPFG_SIZE; i++)
		dpfg_data[i] = i;

	zassert_ok(k_mem_domain_init(&dpfg_domain, ARRAY_SIZE(parts), parts));

	/* user_thread is the DP thread of dpfg_mod, each case recreates it */
	zassert_ok(scheduler_dp_test_record_add(&dpfg_task, &dp_event, &user_thread,
						cpu_get_id(), &dpfg_mod));
	scheduler_dp_test_record_mdom(&dpfg_task, &dpfg_domain);
	zassert_ok(scheduler_dp_test_record_add(&dpfg_other_task, &dp_event, &dp_thread,
						cpu_get_id(), &dpfg_other_mod));

	return NULL;
}

static void dp_fast_get_teardown(void *fixture)
{
	scheduler_dp_test_record_del(&dpfg_task);
	scheduler_dp_test_record_del(&dpfg_other_task);

	/* give back the page tables of the domain */
	k_mem_domain_remove_partition(&dpfg_domain, &dp_fg_part);
	zassert_ok(k_mem_domain_deinit(&dpfg_domain));
}

ZTEST(userspace_dp_fast_get, get_put)
{
	struct k_mem_domain *mdom;
	struct vregion *vreg;
	struct k_heap *heap;
	const void *first;

	run_dpfg_case(DPFG_GET, false);
	zassert_true(dpfg_copy_ok, "bad copy %p", dpfg_ptr);
	first = dpfg_ptr;

	/* the same copy, a second reference */
	run_dpfg_case(DPFG_GET, false);
	zassert_equal(dpfg_ptr, first, "copy not shared");

	run_dpfg_case(DPFG_PUT, false);
	zassert_ok(dpfg_ret);
	/* still mapped for the other reference */
	dpfg_copy_ok = false;
	run_dpfg_case(DPFG_READ, false);
	zassert_true(dpfg_copy_ok);
	/* the last put frees the copy */
	run_dpfg_case(DPFG_PUT, false);
	zassert_ok(dpfg_ret);

	/* no reference left in the kernel record */
	zassert_equal(scheduler_dp_fast_get_del(&dpfg_mod, first, &mdom, &vreg, &heap),
		      -EINVAL);

	/* a pointer without a reference is not released */
	run_dpfg_case(DPFG_PUT_UNREFERENCED, false);
	zassert_equal(dpfg_ret, -EINVAL);
}

ZTEST(userspace_dp_fast_get, caller_checks)
{
	run_dpfg_case(DPFG_GET, false);
	zassert_true(dpfg_copy_ok, "bad copy %p", dpfg_ptr);

	/* the module of another DP thread, a module without a DP task */
	run_dpfg_case(DPFG_GET_OTHER_THREAD, true);
	run_dpfg_case(DPFG_PUT_OTHER_THREAD, true);
	run_dpfg_case(DPFG_GET_UNKNOWN_MOD, true);
	/* memory that the DP thread cannot read */
	run_dpfg_case(DPFG_GET_KERNEL_DATA, true);

	/* the refused put left the reference, the DP thread still releases it */
	run_dpfg_case(DPFG_PUT, false);
	zassert_ok(dpfg_ret);
}

ZTEST_SUITE(userspace_dp_fast_get, sof_boot_test_standalone_predicate, dp_fast_get_setup,
	    NULL, NULL, dp_fast_get_teardown);
#endif

/**
 * SOF main has booted up and IPC handling is stopped.
 * Run test suites with ztest_run_all.
 */
static int run_tests(void)
{
	ztest_run_test_suite(userspace_dp_kick, false, 1, 1, NULL);
#if CONFIG_FAST_GET && CONFIG_SOF_VREGION_OWNER_HEAP && FAST_GET_STAGED
	ztest_run_test_suite(userspace_dp_fast_get, false, 1, 1, NULL);
#endif
	return 0;
}

SYS_INIT(run_tests, APPLICATION, 99);
