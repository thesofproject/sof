/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef SOF_TEST_TDFB_SIMD_REF_KERNELS_H
#define SOF_TEST_TDFB_SIMD_REF_KERNELS_H

#include <sof/audio/audio_stream.h>
#include "tdfb.h"
#include "tdfb_comp.h"

void ref_tdfb_fir_s16(struct tdfb_comp_data *cd, struct cir_buf_source *source,
		      unsigned int in_nch, struct cir_buf_sink *sink,
		      unsigned int out_nch, size_t frames);
void ref_tdfb_fir_s24(struct tdfb_comp_data *cd, struct cir_buf_source *source,
		      unsigned int in_nch, struct cir_buf_sink *sink,
		      unsigned int out_nch, size_t frames);
void ref_tdfb_fir_s32(struct tdfb_comp_data *cd, struct cir_buf_source *source,
		      unsigned int in_nch, struct cir_buf_sink *sink,
		      unsigned int out_nch, size_t frames);

#endif /* SOF_TEST_TDFB_SIMD_REF_KERNELS_H */
