// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include "ref_kernel.h"

#undef CONFIG_COPIER_ARM_SIMD
#undef CONFIG_COPIER_RISCV_SIMD
#undef CONFIG_COPIER_HIFI_NONE
#define CONFIG_COPIER_HIFI_NONE 1

#define apply_attenuation ref_apply_attenuation
#define copier_gain_set_basic_params ref_copier_gain_set_basic_params
#define copier_gain_set_fade_params ref_copier_gain_set_fade_params
#define copier_gain_input16 ref_copier_gain_input16
#define copier_gain_input32 ref_copier_gain_input32
#define copier_is_unity_gain ref_copier_is_unity_gain
#include "../../../../../src/audio/copier/copier_generic.c"
#undef apply_attenuation
#undef copier_gain_set_basic_params
#undef copier_gain_set_fade_params
#undef copier_gain_input16
#undef copier_gain_input32
#undef copier_is_unity_gain
