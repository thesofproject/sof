// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile mixer_generic.c, dcblock_generic.c, and level_multiplier-generic.c
 * under renamed symbols so the SIMD implementations can be verified side-by-side
 * in the same binary.
 */

#include <sof/common.h>
#include <sof/audio/component.h>
#include <sof/audio/format.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/source_api.h>

#undef CONFIG_MIXER_ARM_SIMD
#undef CONFIG_MIXER_RISCV_SIMD
#undef CONFIG_DCBLOCK_ARM_SIMD
#undef CONFIG_DCBLOCK_RISCV_SIMD
#undef CONFIG_LEVEL_MULTIPLIER_ARM_SIMD
#undef CONFIG_LEVEL_MULTIPLIER_RISCV_SIMD
#undef CONFIG_DCBLOCK_HIFI_NONE
#undef CONFIG_VOLUME_HIFI_3
#undef CONFIG_VOLUME_HIFI_4
#undef CONFIG_VOLUME_HIFI_5
#undef CONFIG_VOLUME_HIFI_MAX
#define CONFIG_DCBLOCK_HIFI_NONE 1

#define mixer_func_map ref_mixer_func_map
#define mixer_func_count ref_mixer_func_count
#include "../../../../../src/audio/mixer/mixer_generic.c"
#undef mixer_func_map
#undef mixer_func_count

#define dcblock_fnmap ref_dcblock_fnmap
#define dcblock_fncount ref_dcblock_fncount
#include "../../../../../src/audio/dcblock/dcblock_generic.c"
#undef dcblock_fnmap
#undef dcblock_fncount

#define level_multiplier_proc_fnmap ref_level_multiplier_proc_fnmap
#define level_multiplier_find_proc_func ref_level_multiplier_find_proc_func
#include "../../../../../src/audio/level_multiplier/level_multiplier-generic.c"
#undef level_multiplier_proc_fnmap
#undef level_multiplier_find_proc_func
