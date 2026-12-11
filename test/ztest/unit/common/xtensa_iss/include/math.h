/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __SOF_UT_XTENSA_ISS_MATH_H__
#define __SOF_UT_XTENSA_ISS_MATH_H__

/*
 * The ISS unit tests are built with the Zephyr minimal C library, whose
 * math.h only declares sqrt() and sqrtf(). The tests calculate reference
 * values with more libm functions, which are linked from the math library of
 * the Cadence toolchain. Declare the ones in use here: without a prototype
 * the compiler assumes an int return value and the results are garbage.
 */

#include_next <math.h>

double exp(double x);
double fabs(double x);
float fabsf(float x);
double pow(double x, double y);
double round(double x);

#endif /* __SOF_UT_XTENSA_ISS_MATH_H__ */
