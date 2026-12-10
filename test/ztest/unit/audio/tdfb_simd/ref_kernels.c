// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile generic reference implementations of fir_32x16_2x and tdfb_fir_s*
 * under distinct symbol names for side-by-side bit-exactness verification.
 */

#include <sof/common.h>
#include <sof/audio/audio_stream.h>
#include <sof/math/fir_generic.h>
#include <rtos/symbol.h>
#include "tdfb.h"
#include "tdfb_comp.h"

#undef EXPORT_SYMBOL
#define EXPORT_SYMBOL(sym)

#undef CONFIG_FILTER_HIFI_5
#undef CONFIG_FILTER_HIFI_4
#undef CONFIG_FILTER_HIFI_3
#undef CONFIG_FILTER_HIFI_2
#undef CONFIG_FILTER_HIFI_MAX
#undef CONFIG_FILTER_ARM_SIMD
#undef CONFIG_FILTER_RISCV_SIMD
#undef CONFIG_FILTER_HIFI_NONE
#define CONFIG_FILTER_HIFI_NONE 1

#undef TDFB_HIFI3
#undef TDFB_HIFI2
#undef TDFB_ARM
#undef TDFB_RISCV
#undef TDFB_GENERIC
#define TDFB_GENERIC 1

#define fir_reset ref_fir_reset
#define fir_delay_size ref_fir_delay_size
#define fir_init_coef ref_fir_init_coef
#define fir_init_delay ref_fir_init_delay
#define fir_32x16 ref_fir_32x16
#define fir_32x16_2x ref_fir_32x16_2x
#define tdfb_fir_s16 ref_tdfb_fir_s16
#define tdfb_fir_s24 ref_tdfb_fir_s24
#define tdfb_fir_s32 ref_tdfb_fir_s32
#define tdfb_fir_float ref_tdfb_fir_float

#include "../../../../../src/math/fir_generic.c"
#include "../../../../../src/audio/tdfb/tdfb_generic.c"
