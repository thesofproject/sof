// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile pcm_converter_generic.c under ref_pcm_func_* symbol names so the
 * active ARM or RISC-V SIMD converter can be verified side-by-side in the
 * same binary.
 */

#define UNIT_TEST 1
#undef PCM_CONVERTER_ARM_SIMD
#undef PCM_CONVERTER_RISCV_SIMD
#undef PCM_CONVERTER_HIFI3
#undef PCM_CONVERTER_GENERIC
#define PCM_CONVERTER_GENERIC

#define pcm_func_map ref_pcm_func_map
#define pcm_func_count ref_pcm_func_count
#define pcm_func_vc_map ref_pcm_func_vc_map
#define pcm_func_vc_count ref_pcm_func_vc_count

#include "pcm_converter_generic.c"
