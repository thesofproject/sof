/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Prototypes of the math functions the WebRTC NS sources call, force-included by CMake.
 *
 * Zephyr's minimal libc math.h declares only sqrt(), and these sources are built with
 * -Wno-implicit-function-declaration. Without prototypes a call such as exp(x) or log(x) is
 * compiled as an implicit int function, so its result is read as an integer. fft4g.c built its
 * twiddle table that way from cos() and sin(), and the float NS produced NaN for every non-silent
 * frame on the i.MX8MP. The definitions are the math shims in webrtc_ns-shims.c.
 */
#ifndef WEBRTC_NS_MATHDECL_H
#define WEBRTC_NS_MATHDECL_H

double fabs(double x);
float fabsf(float x);
double exp(double x);
double log(double x);
double tanh(double x);
double floor(double x);
double sin(double x);
double cos(double x);
float expf(float x);
float logf(float x);
float powf(float x, float y);
float floorf(float x);
float atanf(float x);
float sinf(float x);
float cosf(float x);

#endif
