// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include "ref_kernel.h"

#undef CONFIG_SRC_ARM_SIMD
#undef CONFIG_SRC_RISCV_SIMD
#undef CONFIG_FILTER_HIFI_5
#undef CONFIG_FILTER_HIFI_4
#undef CONFIG_FILTER_HIFI_3
#undef CONFIG_FILTER_HIFI_2
#undef CONFIG_FILTER_HIFI_MAX
#undef SRC_ARM
#undef SRC_RISCV

#define src_polyphase_stage_cir ref_src_polyphase_stage_cir
#define src_polyphase_stage_cir_s16 ref_src_polyphase_stage_cir_s16
#include "../../../../../src/audio/src/src_generic.c"
#undef src_polyphase_stage_cir
#undef src_polyphase_stage_cir_s16
