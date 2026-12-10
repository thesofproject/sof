/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __MIXER_DCBLOCK_LEVEL_SIMD_REF_KERNEL_H__
#define __MIXER_DCBLOCK_LEVEL_SIMD_REF_KERNEL_H__

#include <stddef.h>
#include "mixer.h"
#include "dcblock.h"
#include "level_multiplier.h"

extern const struct mixer_func_map ref_mixer_func_map[];
extern const size_t ref_mixer_func_count;

extern const struct dcblock_func_map ref_dcblock_fnmap[];
extern const size_t ref_dcblock_fncount;

level_multiplier_func ref_level_multiplier_find_proc_func(enum sof_ipc_frame src_fmt);

static inline mixer_func ref_mixer_get_func(enum sof_ipc_frame fmt)
{
	size_t i;

	for (i = 0; i < ref_mixer_func_count; i++) {
		if (ref_mixer_func_map[i].frame_fmt == fmt)
			return ref_mixer_func_map[i].func;
	}
	return NULL;
}

static inline dcblock_func ref_dcblock_find_func(enum sof_ipc_frame fmt)
{
	size_t i;

	for (i = 0; i < ref_dcblock_fncount; i++) {
		if (ref_dcblock_fnmap[i].src_fmt == fmt)
			return ref_dcblock_fnmap[i].func;
	}
	return NULL;
}

#endif /* __MIXER_DCBLOCK_LEVEL_SIMD_REF_KERNEL_H__ */
