// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * The math library of the Cadence toolchain is built against newlib and
 * reports range and domain errors through newlib's __errno(). The ISS unit
 * tests link that libm for reference calculations (exp(), pow(), ...), while
 * Zephyr is built with its minimal C library, which has no __errno(). Route
 * it to the Zephyr per-thread errno.
 */

#include <errno.h>

/**
 * @brief Return the location of errno for the newlib math library.
 * @return Pointer to the errno of the calling thread.
 */
int *__errno(void)
{
	return &errno;
}
