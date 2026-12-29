// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <sof/common.h>
#include <sof/lib/string.h>
#include "mixin_mixout.h"
#include "ref_kernel.h"

#undef CONFIG_MIXIN_MIXOUT_ARM_SIMD
#undef CONFIG_MIXIN_MIXOUT_RISCV_SIMD
#undef CONFIG_MIXIN_MIXOUT_HIFI_NONE
#define CONFIG_MIXIN_MIXOUT_HIFI_NONE 1

struct ref_mix_func_map {
	uint16_t frame_fmt;
	mix_func mix;
	mix_func gain_mix;
};

#define mix_func_map ref_mix_func_map
#define mix_count ref_mix_count
#include "../../../../../src/audio/mixin_mixout/mixin_mixout_generic.c"
#undef mix_func_map
#undef mix_count

mix_func ref_mixin_get_mix_func(int fmt)
{
	size_t i;

	for (i = 0; i < ref_mix_count; i++) {
		if (fmt == ref_mix_func_map[i].frame_fmt)
			return ref_mix_func_map[i].mix;
	}
	return NULL;
}

mix_func ref_mixin_get_gain_func(int fmt)
{
	size_t i;

	for (i = 0; i < ref_mix_count; i++) {
		if (fmt == ref_mix_func_map[i].frame_fmt)
			return ref_mix_func_map[i].gain_mix;
	}
	return NULL;
}
