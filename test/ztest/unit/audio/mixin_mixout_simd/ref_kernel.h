/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
 */

#ifndef __MIXIN_MIXOUT_SIMD_REF_KERNEL_H__
#define __MIXIN_MIXOUT_SIMD_REF_KERNEL_H__

#include "mixin_mixout.h"

mix_func ref_mixin_get_mix_func(int fmt);
mix_func ref_mixin_get_gain_func(int fmt);

#endif /* __MIXIN_MIXOUT_SIMD_REF_KERNEL_H__ */
