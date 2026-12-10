// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include "ref_kernel.h"

#undef CONFIG_ASRC_ARM_SIMD
#undef CONFIG_ASRC_RISCV_SIMD
#undef CONFIG_ASRC_HIFI_NONE
#define CONFIG_ASRC_HIFI_NONE 1

#define asrc_fir_filter16 ref_asrc_fir_filter16
#define asrc_fir_filter32 ref_asrc_fir_filter32
#define asrc_calc_impulse_response_n4 ref_asrc_calc_impulse_response_n4
#define asrc_calc_impulse_response_n5 ref_asrc_calc_impulse_response_n5
#define asrc_calc_impulse_response_n6 ref_asrc_calc_impulse_response_n6
#define asrc_calc_impulse_response_n7 ref_asrc_calc_impulse_response_n7
#include "../../../../../src/audio/asrc/asrc_farrow_generic.c"
#undef asrc_fir_filter16
#undef asrc_fir_filter32
#undef asrc_calc_impulse_response_n4
#undef asrc_calc_impulse_response_n5
#undef asrc_calc_impulse_response_n6
#undef asrc_calc_impulse_response_n7
