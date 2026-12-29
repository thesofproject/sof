/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Fast single-precision sqrtf, sinf and cosf for aec_core.c, force-included by CMake.
 *
 * The libc sqrtf iterates with a division per step and the comfort noise of the float AEC calls
 * sqrtf twice, sinf and cosf once per bin and block. These are inline, have no division and are
 * accurate to about 2e-7, far below what noise needs. Everything else in the AEC keeps libm.
 */
#ifndef WEBRTC_AEC_FASTMATH_H
#define WEBRTC_AEC_FASTMATH_H

#include <float.h>
#include <stdint.h>

static inline float aec_fast_sqrtf(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	float y, xh;

	/* the estimate below needs a normal x and 0.5f * x */
	if (x < 2.0f * FLT_MIN)
		return 0.0f;
	xh = 0.5f * x;
	u.i = 0x5f3759df - (u.i >> 1);	/* 1/sqrt(x) estimate, then 3 Newton steps, then * x */
	y = u.f;
	y = y * (1.5f - xh * y * y);
	y = y * (1.5f - xh * y * y);
	y = y * (1.5f - xh * y * y);
	return x * y;
}

/* sin and cos of x: reduce to |z| <= pi/4 and a quadrant, then a polynomial for each */
static inline void aec_fast_sincosf(float x, float *s_out, float *c_out)
{
	const float t = x * 0.636619772367581343f;	/* 2 / pi */
	const int k = (int)(t + (t < 0.0f ? -0.5f : 0.5f));
	const float z = x - (float)k * 1.5707963267948966f;
	const float z2 = z * z;
	const float s = z * (1.0f + z2 * (-0.166666667f + z2 * (0.008333333f - z2 * 0.0001984127f)));
	const float c = 1.0f + z2 * (-0.5f + z2 * (0.041666667f + z2 * (-0.0013888889f + z2 * 0.0000248016f)));

	switch (k & 3) {
	case 0: *s_out = s;  *c_out = c;  break;
	case 1: *s_out = c;  *c_out = -s; break;
	case 2: *s_out = -s; *c_out = -c; break;
	default: *s_out = -c; *c_out = s; break;
	}
}

static inline float aec_fast_sinf(float x)
{
	float s, c;

	aec_fast_sincosf(x, &s, &c);
	return s;
}

static inline float aec_fast_cosf(float x)
{
	float s, c;

	aec_fast_sincosf(x, &s, &c);
	return c;
}

#define sqrtf aec_fast_sqrtf
#define sinf aec_fast_sinf
#define cosf aec_fast_cosf

#endif
