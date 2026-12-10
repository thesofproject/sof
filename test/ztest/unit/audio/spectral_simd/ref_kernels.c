// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile generic reference implementations of stft_process and mfcc hot-path
 * kernels under distinct symbol names for side-by-side bit-exactness testing.
 */

#include <sof/audio/format.h>
#include <sof/common.h>
#include "stft_process.h"
#include <sof/audio/mfcc/mfcc_comp.h>

#undef CONFIG_COMP_STFT_PROCESS_ARM_SIMD
#undef CONFIG_COMP_STFT_PROCESS_RISCV_SIMD
#undef CONFIG_COMP_STFT_PROCESS_HIFI_3
#undef CONFIG_COMP_STFT_PROCESS_HIFI_MAX
#undef CONFIG_COMP_STFT_PROCESS_HIFI_NONE
#define CONFIG_COMP_STFT_PROCESS_HIFI_NONE 1

#undef MFCC_ARM
#undef MFCC_RISCV
#undef MFCC_HIFI3
#undef MFCC_HIFI4
#ifndef MFCC_GENERIC
#define MFCC_GENERIC
#endif

#define stft_process_overlap_add_ifft_buffer ref_stft_process_overlap_add_ifft_buffer
#define stft_process_apply_window ref_stft_process_apply_window
#define mfcc_fill_prev_samples ref_mfcc_fill_prev_samples
#define mfcc_apply_window ref_mfcc_apply_window

#include "../../../../../src/audio/stft_process/stft_process-generic.c"
#include "../../../../../src/audio/mfcc/mfcc_generic.c"
