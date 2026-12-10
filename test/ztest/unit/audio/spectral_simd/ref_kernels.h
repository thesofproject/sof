/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __TEST_SPECTRAL_SIMD_REF_KERNELS_H__
#define __TEST_SPECTRAL_SIMD_REF_KERNELS_H__

#include <sof/audio/mfcc/mfcc_comp.h>
#include "stft_process.h"

void ref_stft_process_overlap_add_ifft_buffer(struct stft_process_state *state, int ch);
void ref_stft_process_apply_window(struct stft_process_state *state);
void ref_mfcc_fill_prev_samples(struct mfcc_buffer *buf, int16_t *prev_data,
				int prev_data_length);
void ref_mfcc_apply_window(struct mfcc_state *state, int input_shift);

#endif /* __TEST_SPECTRAL_SIMD_REF_KERNELS_H__ */
