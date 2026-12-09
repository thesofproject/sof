// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile up_down_mixer_generic.c under ref_mix_* symbol names so the
 * architecture-specific SIMD kernel can be tested side-by-side against the
 * generic C reference in the same test binary.
 */

#undef CONFIG_UP_DOWN_MIXER_ARM_SIMD
#undef CONFIG_UP_DOWN_MIXER_RISCV_SIMD
#undef CONFIG_UP_DOWN_MIXER_HIFI_MAX
#undef CONFIG_UP_DOWN_MIXER_HIFI_3
#undef CONFIG_UP_DOWN_MIXER_HIFI_4
#undef CONFIG_UP_DOWN_MIXER_HIFI_5
#undef CONFIG_UP_DOWN_MIXER_HIFI_NONE
#define CONFIG_UP_DOWN_MIXER_HIFI_NONE 1

#define up_down_mixer_mix_s32 ref_mix_s32
#define up_down_mixer_mix_s24 ref_mix_s24
#define up_down_mixer_mix_s16 ref_mix_s16

#include "up_down_mixer_generic.c"
