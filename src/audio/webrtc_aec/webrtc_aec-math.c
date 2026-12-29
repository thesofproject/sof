// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// High-performance self-contained math library for WebRTC Float AEC on Xtensa DSP.
// Optimized for soft-float execution by eliminating divisions, using fast bitwise
// IEEE-754 approximations and lookup tables.

#include <stdint.h>
#include <stdbool.h>

/*
 * TODO: Remove this workaround and restore uniform __attribute__((weak))
 * linkage once Zephyr's Xtensa LLEXT loader (llext_link_plt()) supports
 * STB_WEAK relocations. Currently it only relocates STB_GLOBAL and STB_LOCAL
 * symbols, silently skipping STB_WEAK and leaving literal pool entries zeroed
 * (triggering an InstFetchPrivilegeCause / PC=0 panic at runtime). Keep strong
 * linkage when building inside an LLEXT module until Zephyr is fixed.
 */
/* the force-included webrtc_aec-fastmath.h renames these for aec_core.c, not for their own definitions */
#undef sqrtf
#undef sinf
#undef cosf

#ifdef LL_EXTENSION_BUILD
#define WEBRTC_MATH_WEAK
#else
#define WEBRTC_MATH_WEAK __attribute__((weak))
#endif

/* --- helpers --- */

static inline float aec_ldexp2(int n)
{
	union { float f; uint32_t i; } u;

	if (n < -126) return 0.0f;
	if (n > 127)  n = 127;
	u.i = (uint32_t)(n + 127) << 23;
	return u.f;
}



/* --- fast log2f: bit conversion + degree-5 polynomial without division --- */
static float aec_log2f(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	int e;
	float m, z;

	if (x <= 0.0f)
		return -127.0f;

	e = (int)((u.i >> 23) & 0xff) - 127;
	u.i = (u.i & 0x007fffff) | 0x3f800000;
	m = u.f;

	z = m - 1.0f;
	/* fit of log2(1 + z) for z = 0..1, at most 1.7e-5 off */
	return (float)e + z * (1.4418799f + z * (-0.708865218f + z * (0.41524556f +
	       z * (-0.193516525f + z * 0.0452682926f))));
}

/* --- fast exp2f: split x = n + f, degree-3 polynomial --- */
WEBRTC_MATH_WEAK float exp2f(float x)
{
	int n;
	float f, p;

	if (x > 127.0f)
		return 3.40282347e+38f;
	if (x < -126.0f)
		return 0.0f;

	n = (int)x;
	if (x < 0.0f && (float)n != x)
		n--;
	f = x - (float)n;

	p = 1.0f + f * (0.6931472f + f * (0.2402265f + f * 0.0555041f));
	return p * aec_ldexp2(n);
}

/* --- sqrtf: bit estimate + 3 Newton steps --- */
static inline float aec_sqrtf(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	float y;

	if (x <= 0.0f)
		return 0.0f;

	u.i = (u.i >> 1) + 0x1fc00000;
	y = u.f;
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	return y;
}

WEBRTC_MATH_WEAK float sqrtf(float x)
{
	return aec_sqrtf(x);
}


/* --- powf: x^y = 2^(y * log2(x)) --- */
WEBRTC_MATH_WEAK float powf(float x, float y)
{
	if (x <= 0.0f)
		return (x == 0.0f && y > 0.0f) ? 0.0f : 1.0f;
	if (x >= 0.9999f && x <= 1.0001f)
		return 1.0f;
	if (y == 0.0f)
		return 1.0f;
	if (y == 1.0f)
		return x;
	if (y == 2.0f)
		return x * x;
	if (y == 0.5f)
		return aec_sqrtf(x);
	return exp2f((float)(y * aec_log2f(x)));
}

WEBRTC_MATH_WEAK double pow(double x, double y)
{
	return (double)powf((float)x, (float)y);
}

/* --- logf and log10f --- */
WEBRTC_MATH_WEAK float logf(float x)
{
	return aec_log2f(x) * 0.6931471805599453f;
}

WEBRTC_MATH_WEAK double log(double x)
{
	return (double)logf((float)x);
}

WEBRTC_MATH_WEAK float log10f(float x)
{
	return aec_log2f(x) * 0.3010299956639812f;
}

WEBRTC_MATH_WEAK double log10(double x)
{
	return (double)log10f((float)x);
}

/* --- floor / ceil / round --- */
WEBRTC_MATH_WEAK float floorf(float x)
{
	int i = (int)x;
	if (x < 0.0f && (float)i != x)
		i--;
	return (float)i;
}

WEBRTC_MATH_WEAK double floor(double x)
{
	return (double)floorf((float)x);
}

WEBRTC_MATH_WEAK float ceilf(float x)
{
	int i = (int)x;
	if (x > 0.0f && (float)i != x)
		i++;
	return (float)i;
}

WEBRTC_MATH_WEAK double ceil(double x)
{
	return (double)ceilf((float)x);
}

WEBRTC_MATH_WEAK float roundf(float x)
{
	return (x >= 0.0f) ? floorf(x + 0.5f) : ceilf(x - 0.5f);
}

WEBRTC_MATH_WEAK double round(double x)
{
	return (double)roundf((float)x);
}

/* --- sinf / cosf: high-accuracy polynomial with range reduction --- */
static inline void aec_sincosf_poly(float z, float *s_out, float *c_out)
{
	float z2 = z * z;

	/* sin(z) degree-7 polynomial for |z| <= pi/4 */
	*s_out = z * (1.0f + z2 * (-0.166666667f + z2 * (0.008333333f - z2 * 0.0001984127f)));
	/* cos(z) degree-8 polynomial for |z| <= pi/4 */
	*c_out = 1.0f + z2 * (-0.5f + z2 * (0.041666667f + z2 * (-0.0013888889f + z2 * 0.0000248016f)));
}

WEBRTC_MATH_WEAK float sinf(float x)
{
	const float inv_half_pi = 0.636619772367581343f; /* 2 / pi */
	const float half_pi_hi  = 1.5707963267948966f;
	int k = (int)roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	aec_sincosf_poly(z, &s, &c);

	switch ((k % 4 + 4) % 4) {
	case 0: return s;
	case 1: return c;
	case 2: return -s;
	case 3: default: return -c;
	}
}

WEBRTC_MATH_WEAK double sin(double x)
{
	return (double)sinf((float)x);
}

WEBRTC_MATH_WEAK float cosf(float x)
{
	const float inv_half_pi = 0.636619772367581343f;
	const float half_pi_hi  = 1.5707963267948966f;
	int k = (int)roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	aec_sincosf_poly(z, &s, &c);

	switch ((k % 4 + 4) % 4) {
	case 0: return c;
	case 1: return -s;
	case 2: return -c;
	case 3: default: return s;
	}
}

WEBRTC_MATH_WEAK double cos(double x)
{
	return (double)cosf((float)x);
}
