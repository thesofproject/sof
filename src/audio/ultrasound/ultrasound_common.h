/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware (SOF) Project
 */

#ifndef __SOF_AUDIO_ULTRASOUND_COMMON_H__
#define __SOF_AUDIO_ULTRASOUND_COMMON_H__

#include <stdbool.h>
#include <stdint.h>
#include <user/ultrasound.h>

typedef void (*sof_ultrasound_event_cb_t)(const struct sof_ultrasound_event *ev);

void ultrasound_set_presence(bool present);
bool ultrasound_get_presence(void);

void ultrasound_register_event_cb(sof_ultrasound_event_cb_t cb);
void ultrasound_notify_event(const struct sof_ultrasound_event *ev);
const char *ultrasound_event_type_str(enum sof_ultrasound_event_type type);

#endif /* __SOF_AUDIO_ULTRASOUND_COMMON_H__ */
