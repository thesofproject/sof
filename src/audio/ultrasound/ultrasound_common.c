// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware (SOF) Project
//
// Shared in-DSP presence feedback and event dispatch for standalone/MCU
// and host-attached SOF ultrasonic gesture & presence sensing.

#include <rtos/atomic.h>
#include <stddef.h>
#include "ultrasound_common.h"

static atomic_t s_ultrasound_presence;
static sof_ultrasound_event_cb_t s_event_cb;

void ultrasound_set_presence(bool present)
{
	atomic_set(&s_ultrasound_presence, present ? 1 : 0);
}

bool ultrasound_get_presence(void)
{
	return atomic_read(&s_ultrasound_presence) != 0;
}

void ultrasound_register_event_cb(sof_ultrasound_event_cb_t cb)
{
	s_event_cb = cb;
}

void ultrasound_notify_event(const struct sof_ultrasound_event *ev)
{
	sof_ultrasound_event_cb_t cb = s_event_cb;

	if (cb && ev)
		cb(ev);
}

const char *ultrasound_event_type_str(enum sof_ultrasound_event_type type)
{
	switch (type) {
	case SOF_US_EVT_PUSH:
		return "PUSH";
	case SOF_US_EVT_PULL:
		return "PULL";
	case SOF_US_EVT_TAP:
		return "TAP";
	case SOF_US_EVT_SWIPE_LEFT:
		return "SWIPE_LEFT";
	case SOF_US_EVT_SWIPE_RIGHT:
		return "SWIPE_RIGHT";
	case SOF_US_EVT_PRESENCE_DETECTED:
		return "PRESENCE_DETECTED";
	case SOF_US_EVT_PRESENCE_LOST:
		return "PRESENCE_LOST";
	default:
		return "NONE";
	}
}
