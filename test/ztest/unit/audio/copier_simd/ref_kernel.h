/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __COPIER_SIMD_REF_KERNEL_H__
#define __COPIER_SIMD_REF_KERNEL_H__

#include <stdbool.h>
#include <stdint.h>
#include <ipc4/base-config.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include "copier.h"
#include "copier_gain.h"

int ref_apply_attenuation(struct comp_dev *dev, struct copier_data *cd,
			  struct comp_buffer *sink, int frame);
void ref_copier_gain_set_basic_params(struct comp_dev *dev,
				      struct copier_gain_params *gain_params,
				      struct ipc4_base_module_cfg *ipc4_cfg);
int ref_copier_gain_set_fade_params(struct comp_dev *dev,
				    struct copier_gain_params *gain_params,
				    struct ipc4_base_module_cfg *ipc4_cfg,
				    uint32_t fade_period, uint32_t frames);
int ref_copier_gain_input16(struct comp_buffer *buff, enum copier_gain_state state,
			    enum copier_gain_envelope_dir dir,
			    struct copier_gain_params *gain_params, uint32_t frames);
int ref_copier_gain_input32(struct comp_buffer *buff, enum copier_gain_state state,
			    enum copier_gain_envelope_dir dir,
			    struct copier_gain_params *gain_params, uint32_t frames);
bool ref_copier_is_unity_gain(struct copier_gain_params *gain_params);

#endif /* __COPIER_SIMD_REF_KERNEL_H__ */
