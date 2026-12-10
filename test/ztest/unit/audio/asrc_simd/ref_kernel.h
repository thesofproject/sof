/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __ASRC_SIMD_REF_KERNEL_H__
#define __ASRC_SIMD_REF_KERNEL_H__

#include <stdint.h>
#include "asrc_farrow.h"

void ref_asrc_fir_filter16(struct asrc_farrow *src_obj, int16_t **output_buffers,
			   int index_output_frame);
void ref_asrc_fir_filter32(struct asrc_farrow *src_obj, int32_t **output_buffers,
			   int index_output_frame);
void ref_asrc_calc_impulse_response_n4(struct asrc_farrow *src_obj);
void ref_asrc_calc_impulse_response_n5(struct asrc_farrow *src_obj);
void ref_asrc_calc_impulse_response_n6(struct asrc_farrow *src_obj);
void ref_asrc_calc_impulse_response_n7(struct asrc_farrow *src_obj);

#endif /* __ASRC_SIMD_REF_KERNEL_H__ */
