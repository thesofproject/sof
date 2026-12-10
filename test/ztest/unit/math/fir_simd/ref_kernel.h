/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef FIR_SIMD_REF_KERNEL_H
#define FIR_SIMD_REF_KERNEL_H

#include <sof/math/fir_generic.h>
#include <stdint.h>

void ref_fir_reset(struct fir_state_32x16 *fir);
int ref_fir_delay_size(struct sof_fir_coef_data *config);
int ref_fir_init_coef(struct fir_state_32x16 *fir, struct sof_fir_coef_data *config);
void ref_fir_init_delay(struct fir_state_32x16 *fir, int32_t **data);
int32_t ref_fir_32x16(struct fir_state_32x16 *fir, int32_t x);
void ref_fir_32x16_2x(struct fir_state_32x16 *fir, int32_t x0, int32_t x1,
		      int32_t *y0, int32_t *y1);

#endif /* FIR_SIMD_REF_KERNEL_H */
