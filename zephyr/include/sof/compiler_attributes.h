/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2024 Intel Corporation.
 */

#ifndef __SOF_COMPILER_ATTRIBUTES_H__
#define __SOF_COMPILER_ATTRIBUTES_H__

#include <zephyr/toolchain.h>

/* Get __sparse_cache and __sparse_force definitions if __CHECKER__ is defined */
#include <zephyr/debug/sparse.h>

#ifndef __section
#define __section(x) __attribute__((section(x)))
#endif

/* Use the Zephyr __fallthrough, this is kept for out-of-tree code */
#define COMPILER_FALLTHROUGH __fallthrough

#endif /* __SOF_COMPILER_ATTRIBUTES_H__ */
