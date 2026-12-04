/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Prototypes of the math functions that aec_core.c and the webrtc_aec backends call without
 * declaring them, force-included by CMake into the built-in module sources. The LLEXT build
 * compiles the webrtc_aec sources without it, so the backends that call these include it.
 *
 * Zephyr's minimal libc math.h declares only sqrt(), and the float AEC sources are built with
 * -Wno-implicit-function-declaration. Without prototypes a call such as powf(x, y) or log(x) is
 * compiled as an implicit int function with its arguments promoted to double. On the i.MX8MP HiFi4
 * the suppressor gains and the overdrive of the residual echo suppressor came out as garbage: the
 * overdrive stayed at 1.0 and the suppressor barely suppressed. The definitions are the math shims
 * in webrtc_aec-math.c.
 */
#ifndef WEBRTC_AEC_MATHDECL_H
#define WEBRTC_AEC_MATHDECL_H

double log(double x);
double log10(double x);
double sin(double x);
double cos(double x);
double floor(double x);
float powf(float x, float y);
float log10f(float x);
float sinf(float x);
float cosf(float x);

#endif
