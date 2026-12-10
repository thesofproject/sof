/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __SRC_SIMD_REF_KERNEL_H__
#define __SRC_SIMD_REF_KERNEL_H__

#include "src_common.h"

void ref_src_polyphase_stage_cir(struct src_stage_prm *s);
void ref_src_polyphase_stage_cir_s16(struct src_stage_prm *s);

#endif /* __SRC_SIMD_REF_KERNEL_H__ */
