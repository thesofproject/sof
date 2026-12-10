// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile fir_generic.c under ref_fir_* symbol names so the active ARM or
 * RISC-V SIMD FIR kernel can be verified side-by-side in the same binary.
 */

#undef CONFIG_FILTER_ARM_SIMD
#undef CONFIG_FILTER_RISCV_SIMD
#undef CONFIG_FILTER_HIFI_MAX
#undef CONFIG_FILTER_HIFI_5
#undef CONFIG_FILTER_HIFI_4
#undef CONFIG_FILTER_HIFI_3
#undef CONFIG_FILTER_HIFI_2
#undef CONFIG_FILTER_HIFI_NONE
#define CONFIG_FILTER_HIFI_NONE 1

#define fir_reset ref_fir_reset
#define fir_delay_size ref_fir_delay_size
#define fir_init_coef ref_fir_init_coef
#define fir_init_delay ref_fir_init_delay
#define fir_32x16 ref_fir_32x16
#define fir_32x16_2x ref_fir_32x16_2x

#include "fir_generic.c"
