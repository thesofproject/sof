/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __ARIA_SIMD_REF_KERNEL_H__
#define __ARIA_SIMD_REF_KERNEL_H__

#include "aria.h"

void ref_aria_algo_calc_gain(struct aria_data *cd, size_t gain_idx,
			     struct cir_buf_source *source, size_t frames);
aria_get_data_func ref_aria_algo_get_data_func(struct processing_module *mod);

#endif /* __ARIA_SIMD_REF_KERNEL_H__ */
