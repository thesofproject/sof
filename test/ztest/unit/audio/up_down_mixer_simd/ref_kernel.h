/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef UP_DOWN_MIXER_SIMD_REF_KERNEL_H
#define UP_DOWN_MIXER_SIMD_REF_KERNEL_H

#include <stdint.h>

#include "up_down_mixer.h"

void ref_mix_s32(const struct up_down_mixer_matrix *m, const int32_t *in,
		 int32_t *out, uint32_t frames);
void ref_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
		 int32_t *out, uint32_t frames);
void ref_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
		 int32_t *out, uint32_t frames);

#endif /* UP_DOWN_MIXER_SIMD_REF_KERNEL_H */
