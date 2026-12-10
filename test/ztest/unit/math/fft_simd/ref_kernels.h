/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __TEST_FFT_SIMD_REF_KERNELS_H__
#define __TEST_FFT_SIMD_REF_KERNELS_H__

#include <sof/math/fft.h>
#include <stdbool.h>
#include <stdint.h>

void ref_fft_execute_16(struct fft_plan *plan, bool ifft);
void ref_fft_execute_32(struct fft_plan *plan, bool ifft);
void ref_dft3_32(struct icomplex32 *x_in, struct icomplex32 *y);
void ref_fft_multi_execute_32(struct fft_multi_plan *plan, bool ifft);
int32_t ref_sofm_exp_approx(int32_t x);
int32_t ref_sofm_exp_fixed(int32_t x);
int32_t ref_sofm_db2lin_fixed(int32_t db);

#endif /* __TEST_FFT_SIMD_REF_KERNELS_H__ */
