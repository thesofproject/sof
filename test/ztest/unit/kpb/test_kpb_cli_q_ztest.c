// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/* Tests of the KPB client queue, see kpb_notifier_schedule() */

#include <zephyr/ztest.h>
#include <sof/audio/component.h>
#include <sof/audio/kpb.h>
#include <errno.h>
#include <stdint.h>

/* KPBs, only their addresses are used */
static struct comp_dev devs[2];

/* take the next request, as kpb_copy() does, and check it */
static void check_get(uint32_t id, uint32_t drain_req)
{
	struct kpb_client cli;

	zassert_ok(kpb_cli_q_get(&cli));
	zassert_equal(cli.id, id);
	zassert_equal(cli.drain_req, drain_req);
}

static void check_empty(void)
{
	struct kpb_client cli;

	zassert_equal(kpb_cli_q_get(&cli), -ENOMSG);
}

static void after(void *fixture)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(devs); i++)
		kpb_cli_q_remove(&devs[i]);
}

ZTEST(kpb_cli_q, test_no_kpb)
{
	zassert_equal(kpb_notifier_schedule(0, 100), -ENODEV);

	zassert_ok(kpb_cli_q_add(&devs[0]));
	kpb_cli_q_remove(&devs[0]);

	/* the KPB is gone, so is the queue */
	zassert_equal(kpb_notifier_schedule(0, 100), -ENODEV);
	check_empty();
}

ZTEST(kpb_cli_q, test_request)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));
	check_empty();

	zassert_ok(kpb_notifier_schedule(2, 1500));
	check_get(2, 1500);
	check_empty();
}

ZTEST(kpb_cli_q, test_request_limits)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));

	zassert_ok(kpb_notifier_schedule(KPB_MAX_NO_OF_CLIENTS - 1, KPB_MAX_DRAINING_REQ));
	check_get(KPB_MAX_NO_OF_CLIENTS - 1, KPB_MAX_DRAINING_REQ);
}

ZTEST(kpb_cli_q, test_invalid_request)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));

	zassert_equal(kpb_notifier_schedule(KPB_MAX_NO_OF_CLIENTS, 100), -EINVAL);
	zassert_equal(kpb_notifier_schedule(0, KPB_MAX_DRAINING_REQ + 1), -EINVAL);

	/* a rejected request is not queued */
	check_empty();
}

ZTEST(kpb_cli_q, test_requests_in_one_period)
{
	int i;

	zassert_ok(kpb_cli_q_add(&devs[0]));

	/*
	 * Detectors that fire in the same LL period all get their request
	 * queued: a newer request does not overwrite an older one, and the
	 * queue has room for one request per client.
	 */
	for (i = 0; i < KPB_MAX_NO_OF_CLIENTS; i++)
		zassert_ok(kpb_notifier_schedule(i, 100 + i));
	zassert_equal(kpb_notifier_schedule(0, 100), -ENOMSG);

	/* the next copy takes them all, oldest first */
	for (i = 0; i < KPB_MAX_NO_OF_CLIENTS; i++)
		check_get(i, 100 + i);
	check_empty();
}

static void post_requests(void *p1, void *p2, void *p3)
{
	zassert_ok(kpb_notifier_schedule(1, 1000));
	zassert_ok(kpb_notifier_schedule(3, 500));
}

K_THREAD_STACK_DEFINE(client_stack, 2048);
static struct k_thread client_thread;

ZTEST(kpb_cli_q, test_requests_from_another_thread)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));

	k_thread_create(&client_thread, client_stack, K_THREAD_STACK_SIZEOF(client_stack),
			post_requests, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&client_thread, K_MSEC(100)));

	check_get(1, 1000);
	check_get(3, 500);
	check_empty();
}

ZTEST(kpb_cli_q, test_one_kpb)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));

	/* the requests do not say which KPB they are for */
	zassert_equal(kpb_cli_q_add(&devs[1]), -EBUSY);

	/* removing a KPB that was not added does not disconnect the other */
	kpb_cli_q_remove(&devs[1]);
	zassert_ok(kpb_notifier_schedule(1, 1000));
	check_get(1, 1000);
}

ZTEST(kpb_cli_q, test_old_requests_dropped)
{
	zassert_ok(kpb_cli_q_add(&devs[0]));

	/* requests still in the queue when the KPB goes are dropped */
	zassert_ok(kpb_notifier_schedule(0, 200));
	kpb_cli_q_remove(&devs[0]);

	zassert_ok(kpb_cli_q_add(&devs[1]));
	check_empty();

	/* and the new KPB gets its own requests */
	zassert_ok(kpb_notifier_schedule(1, 400));
	check_get(1, 400);
}

ZTEST_SUITE(kpb_cli_q, NULL, NULL, NULL, after, NULL);
