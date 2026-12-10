/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef PCM_CONVERTER_SIMD_REF_KERNEL_H
#define PCM_CONVERTER_SIMD_REF_KERNEL_H

#include <sof/audio/pcm_converter.h>

extern const struct pcm_func_map ref_pcm_func_map[];
extern const size_t ref_pcm_func_count;
extern const struct pcm_func_vc_map ref_pcm_func_vc_map[];
extern const size_t ref_pcm_func_vc_count;

#endif /* PCM_CONVERTER_SIMD_REF_KERNEL_H */
