// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include "aria.h"
#include "ref_kernel.h"

#undef CONFIG_ARIA_ARM_SIMD
#undef CONFIG_ARIA_RISCV_SIMD
#undef CONFIG_ARIA_HIFI_NONE
#define CONFIG_ARIA_HIFI_NONE 1

#define aria_algo_calc_gain ref_aria_algo_calc_gain
#define aria_algo_get_data_func ref_aria_algo_get_data_func
#include "../../../../../src/audio/aria/aria_generic.c"
#undef aria_algo_calc_gain
#undef aria_algo_get_data_func
