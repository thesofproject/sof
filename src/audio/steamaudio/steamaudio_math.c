/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Single-precision math & complex runtime shims for Valve Steam Audio on SOF DSP,
 * compiled with Clang HW-FPU (-mcpu=intel_ace15_mtpm / intel_ace30_ptl) so all
 * math ops execute on hardware FPU (add.s/sub.s/mul.s/madd.s/abs.s/rsqrt0.s).
 */
#include <stdint.h>

float fabsf(float x)
{
	return __builtin_fabsf(x);
}

double fabs(double x)
{
	return (x < 0.0) ? -x : x;
}

float floorf(float x)
{
	int i = (int)x;

	if (x < 0.0f && (float)i != x)
		i--;
	return (float)i;
}

double floor(double x)
{
	long long i = (long long)x;

	if (x < 0.0 && (double)i != x)
		i--;
	return (double)i;
}

float ceilf(float x)
{
	int i = (int)x;

	if (x > 0.0f && (float)i != x)
		i++;
	return (float)i;
}

float roundf(float x)
{
	return (x >= 0.0f) ? floorf(x + 0.5f) : ceilf(x - 0.5f);
}

float fmodf(float x, float y)
{
	if (y == 0.0f)
		return 0.0f;
	return x - (float)((int)(x / y)) * y;
}

static inline float sa_ldexp2(int n)
{
	union { float f; uint32_t i; } u;

	if (n < -126)
		return 0.0f;
	if (n > 127)
		n = 127;
	u.i = (uint32_t)(n + 127) << 23;
	return u.f;
}

float log2f(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	int e;
	float m, z;

	if (x <= 0.0f)
		return -127.0f;

	e = (int)((u.i >> 23) & 0xff) - 127;
	u.i = (u.i & 0x007fffffU) | 0x3f800000U;
	m = u.f;
	z = m - 1.0f;
	return (float)e + z * (1.44269504f - z * (0.72134752f - z * 0.48089834f));
}

float logf(float x)
{
	return log2f(x) * 0.6931471805599453f;
}

float log10f(float x)
{
	return log2f(x) * 0.3010299956639812f;
}

static float sa_exp2f(float x)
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
	return p * sa_ldexp2(n);
}

float expf(float x)
{
	return sa_exp2f(x * 1.4426950408889634f);
}

float sqrtf(float x)
{
	if (x <= 0.0f)
		return 0.0f;
	return __builtin_sqrtf(x);
}

double sqrt(double x)
{
	union { double d; uint64_t i; } u = { .d = x };
	double y;

	if (x <= 0.0)
		return 0.0;

	u.i = (u.i >> 1) + 0x1ff8000000000000ULL;
	y = u.d;
	y = 0.5 * (y + x / y);
	y = 0.5 * (y + x / y);
	y = 0.5 * (y + x / y);
	y = 0.5 * (y + x / y);
	return y;
}

float powf(float x, float y)
{
	if (y == 0.0f)
		return 1.0f;
	if (x == 0.0f)
		return (y > 0.0f) ? 0.0f : 1.0f;
	if (y == 1.0f)
		return x;
	if (y == 2.0f)
		return x * x;
	if (y == 0.5f)
		return sqrtf(x);
	if (x < 0.0f) {
		long yi = (long)y;

		if ((float)yi == y) {
			float mag = powf(-x, y);

			return (yi & 1L) ? -mag : mag;
		}
		return 0.0f;
	}
	return sa_exp2f(y * log2f(x));
}

double pow(double x, double y)
{
	if (y == 0.0)
		return 1.0;
	if (x == 0.0)
		return (y > 0.0) ? 0.0 : 1.0;
	if (x < 0.0)
		return 0.0;
	return (double)powf((float)x, (float)y);
}

static inline void sa_sincosf_poly(float z, float *s_out, float *c_out)
{
	float z2 = z * z;

	*s_out = z * (1.0f + z2 * (-0.166666667f + z2 * (0.008333333f - z2 * 0.0001984127f)));
	*c_out = 1.0f + z2 * (-0.5f + z2 * (0.041666667f + z2 * (-0.0013888889f + z2 * 0.0000248016f)));
}

float sinf(float x)
{
	const float inv_half_pi = 0.636619772367581343f;
	const float half_pi_hi = 1.5707963267948966f;
	int k = (int)roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	sa_sincosf_poly(z, &s, &c);
	switch ((k % 4 + 4) % 4) {
	case 0: return s;
	case 1: return c;
	case 2: return -s;
	case 3: default: return -c;
	}
}

float cosf(float x)
{
	const float inv_half_pi = 0.636619772367581343f;
	const float half_pi_hi = 1.5707963267948966f;
	int k = (int)roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	sa_sincosf_poly(z, &s, &c);
	switch ((k % 4 + 4) % 4) {
	case 0: return c;
	case 1: return -s;
	case 2: return -c;
	case 3: default: return s;
	}
}

double sin(double x) { return (double)sinf((float)x); }
double cos(double x) { return (double)cosf((float)x); }

float tanf(float x)
{
	float c = cosf(x);

	if (fabsf(c) < 1e-7f)
		return (c >= 0.0f) ? 1e7f : -1e7f;
	return sinf(x) / c;
}

static float sa_atanf_unit(float x)
{
	float x2 = x * x;

	return x * (0.9998660f + x2 * (-0.3302995f + x2 * (0.1801410f +
		    x2 * (-0.0851330f + x2 * 0.0208351f))));
}

float atan2f(float y, float x)
{
	const float pi = 3.1415926535897932f;
	const float half_pi = 1.5707963267948966f;
	float ax = fabsf(x);
	float ay = fabsf(y);
	float a;

	if (ax == 0.0f && ay == 0.0f)
		return 0.0f;

	if (ax >= ay)
		a = sa_atanf_unit(ay / ax);
	else
		a = half_pi - sa_atanf_unit(ax / ay);

	if (x < 0.0f)
		a = pi - a;
	if (y < 0.0f)
		a = -a;
	return a;
}

double atan2(double y, double x) { return (double)atan2f((float)y, (float)x); }

float acosf(float x)
{
	const float half_pi = 1.5707963267948966f;

	if (x >= 1.0f)
		return 0.0f;
	if (x <= -1.0f)
		return 3.1415926535897932f;
	return half_pi - atan2f(x, sqrtf(1.0f - x * x));
}

double acos(double x) { return (double)acosf((float)x); }

float asinf(float x)
{
	if (x >= 1.0f)
		return 1.5707963267948966f;
	if (x <= -1.0f)
		return -1.5707963267948966f;
	return atan2f(x, sqrtf(1.0f - x * x));
}

double asin(double x) { return (double)asinf((float)x); }

float _Complex __mulsc3(float a, float b, float c, float d)
{
	return (a * c - b * d) + (a * d + b * c) * 1.0if;
}

float cabsf(float _Complex z)
{
	float r = __real__ z;
	float i = __imag__ z;

	return sqrtf(r * r + i * i);
}

float cargf(float _Complex z)
{
	return atan2f(__imag__ z, __real__ z);
}

float _Complex cexpf(float _Complex z)
{
	float er = expf(__real__ z);
	float im = __imag__ z;

	return (er * cosf(im)) + (er * sinf(im)) * 1.0if;
}

/*
 * Hardware-FPU / HiFi 4 VFPU PCM <-> F32 conversion helpers.
 * Compiled with Clang HW-FPU (-mcpu=intel_ace15_mtpm / intel_ace30_ptl / intel_ace40)
 * so PCM I/O avoids GCC soft-FP library calls on the SOF pipeline tick.
 */
#if (defined(IPL_XTENSA_HIFI4_VFPU) || defined(IPL_XTENSA_HIFI5_VFPU)) && defined(__has_include)
  #if __has_include(<xtensa/tie/xt_hifi4.h>)
    #include <xtensa/tie/xt_hifi4.h>
  #elif __has_include(<xtensahifiintrin.h>)
    #include <xtensahifiintrin.h>
  #endif
#endif

void sa_pcm_s16_pair_to_f32(const int16_t *src, float *dst)
{
#if defined(XT_FLOAT_SX2)
	int32_t s0 = src[0];
	int32_t s1 = src[1];
	ae_int32x2 v = ((ae_int32x2)(uint32_t)s0) | (((ae_int32x2)(uint32_t)s1) << 32);
	ae_xtfloatx2 f = XT_FLOAT_SX2(v, 15);

	__builtin_memcpy(dst, &f, 8);
#else
	dst[0] = (float)src[0] * (1.0f / 32768.0f);
	dst[1] = (float)src[1] * (1.0f / 32768.0f);
#endif
}

void sa_pcm_f32_pair_to_s16(const float *src, int16_t *dst)
{
#if defined(XT_TRUNC_SX2)
	float v0 = src[0];
	float v1 = src[1];

	if (v0 > 1.0f)
		v0 = 1.0f;
	else if (v0 < -1.0f)
		v0 = -1.0f;
	if (v1 > 1.0f)
		v1 = 1.0f;
	else if (v1 < -1.0f)
		v1 = -1.0f;

	float clamped[2] = { v0, v1 };
	ae_xtfloatx2 f;
	__builtin_memcpy(&f, clamped, 8);
	ae_int32x2 v = XT_TRUNC_SX2(f, 15);
	int32_t s0 = (int32_t)(v & 0xffffffffLL);
	int32_t s1 = (int32_t)((uint64_t)v >> 32);

	if (s0 > 32767)
		s0 = 32767;
	else if (s0 < -32768)
		s0 = -32768;
	if (s1 > 32767)
		s1 = 32767;
	else if (s1 < -32768)
		s1 = -32768;
	dst[0] = (int16_t)s0;
	dst[1] = (int16_t)s1;
#else
	for (int i = 0; i < 2; ++i) {
		float v = src[i];

		if (v > 1.0f)
			v = 1.0f;
		else if (v < -1.0f)
			v = -1.0f;
		dst[i] = (int16_t)(int32_t)(v * 32767.0f);
	}
#endif
}

float sa_pcm_read_f32(const uint8_t *ptr, int fmt)
{
	switch (fmt) {
	case 0: { /* SOF_IPC_FRAME_S16_LE */
		int16_t s;
		__builtin_memcpy(&s, ptr, sizeof(s));
		return (float)s * (1.0f / 32768.0f);
	}
	case 1: { /* SOF_IPC_FRAME_S24_4LE */
		int32_t s;
		__builtin_memcpy(&s, ptr, sizeof(s));
		s = (s << 8) >> 8;
		return (float)s * (1.0f / 8388608.0f);
	}
	case 2: { /* SOF_IPC_FRAME_S32_LE */
		int32_t s;
		__builtin_memcpy(&s, ptr, sizeof(s));
		return (float)s * (1.0f / 2147483648.0f);
	}
	case 3: { /* SOF_IPC_FRAME_FLOAT */
		float f;
		__builtin_memcpy(&f, ptr, sizeof(f));
		return f;
	}
	default:
		return 0.0f;
	}
}

void sa_pcm_write_f32(uint8_t *ptr, int fmt, float v)
{
	if (v > 1.0f)
		v = 1.0f;
	else if (v < -1.0f)
		v = -1.0f;

	switch (fmt) {
	case 0: { /* SOF_IPC_FRAME_S16_LE */
		int16_t s16 = (int16_t)(int32_t)(v * 32767.0f);
		__builtin_memcpy(ptr, &s16, sizeof(s16));
		break;
	}
	case 1: { /* SOF_IPC_FRAME_S24_4LE */
		int32_t s = (int32_t)(v * 8388607.0f);
		__builtin_memcpy(ptr, &s, sizeof(s));
		break;
	}
	case 2: { /* SOF_IPC_FRAME_S32_LE */
		int32_t s = (int32_t)(v * 2147483647.0f);
		__builtin_memcpy(ptr, &s, sizeof(s));
		break;
	}
	case 3: { /* SOF_IPC_FRAME_FLOAT */
		__builtin_memcpy(ptr, &v, sizeof(v));
		break;
	}
	default:
		break;
	}
}
