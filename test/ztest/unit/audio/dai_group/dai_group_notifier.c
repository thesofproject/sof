// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// These contents may have been developed with support from one or more
// Intel-operated generative artificial intelligence solutions.
//
// Notifier setup for src/lib/notifier.c, which the DAI group trigger uses, as
// zephyr/wrapper.c and src/init/init.c do in the firmware.

#include <zephyr/init.h>

#include <rtos/sof.h>
#include <sof/lib/cpu.h>
#include <sof/lib/notifier.h>

static struct notify *test_notify[CONFIG_CORE_COUNT];

struct notify **arch_notify_get(void)
{
	return test_notify + cpu_get_id();
}

static int test_notify_init(void)
{
	init_system_notify(sof_get());

	return 0;
}

SYS_INIT(test_notify_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
