// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Memory allocator and math shims for the webrtc_ns2 (RNNoise) backend.

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/lib/alloc.h>
#if !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#include <sof/userspace/userspace_data.h>
static APP_SYSUSER_BSS struct processing_module *active_ns2_mod;
#else
static struct processing_module *active_ns2_mod;
#endif

void webrtc_ns2_set_active_mod(struct processing_module *mod)
{
	active_ns2_mod = mod;
}

void *webrtc_ns2_malloc(size_t size)
{
	if (size == 0)
		return NULL;
	if (active_ns2_mod)
		return mod_alloc(active_ns2_mod, size);
	return rballoc(SOF_MEM_FLAG_USER, size);
}

void webrtc_ns2_free(void *ptr)
{
	if (!ptr)
		return;
	if (active_ns2_mod) {
		mod_free(active_ns2_mod, ptr);
		return;
	}
	rfree(ptr);
}

void *webrtc_ns2_calloc(size_t nmemb, size_t size)
{
	size_t total = nmemb * size;

	if (total == 0)
		return NULL;
	if (active_ns2_mod)
		return mod_zalloc(active_ns2_mod, total);
	void *p = rballoc(SOF_MEM_FLAG_USER, total);

	if (p)
		memset(p, 0, total);
	return p;
}

#if defined(LLEXT_MODULE) || defined(LL_EXTENSION_BUILD)
/* ============================ Memory ============================ */

void *malloc(size_t size)
{
	return webrtc_ns2_malloc(size);
}

void free(void *ptr)
{
	webrtc_ns2_free(ptr);
}

void *calloc(size_t nmemb, size_t size)
{
	return webrtc_ns2_calloc(nmemb, size);
}

/* ============================ String helpers ===================== */

void *memset(void *s, int c, size_t n)
{
	uint8_t *p = s;

	while (n--)
		*p++ = (uint8_t)c;
	return s;
}

void *memcpy(void *dest, const void *src, size_t n)
{
	const uint8_t *s = src;
	uint8_t *d = dest;

	while (n--)
		*d++ = *s++;
	return dest;
}

void *memmove(void *dest, const void *src, size_t n)
{
	uint8_t *d = dest;
	const uint8_t *s = src;

	if (d < s || d >= s + n) {
		while (n--)
			*d++ = *s++;
	} else {
		d += n;
		s += n;
		while (n--)
			*--d = *--s;
	}
	return dest;
}
#endif /* LLEXT_MODULE || LL_EXTENSION_BUILD */

/* ============================ Math ============================== */

static inline float ns2_ldexp2(int n)
{
	union { float f; uint32_t i; } u;

	if (n < -126)
		return 0.0f;
	if (n > 127)
		n = 127;
	u.i = (uint32_t)(n + 127) << 23;
	return u.f;
}

static float ns2_log2f(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	int e, e_bias = 127;
	float m, r, s, poly;

	if (x <= 0.0f)
		return -127.0f;

	if (u.i < 0x00800000U) {
		x *= 16777216.0f;
		u.f = x;
		e_bias = 151;
	}

	e = (int)((u.i >> 23) & 0xff) - e_bias;
	u.i = (u.i & 0x007fffff) | 0x3f800000;
	m = u.f;
	if (m > 1.4142135623730951f) {
		m *= 0.5f;
		e++;
	}

	r = (m - 1.0f) / (m + 1.0f);
	s = r * r;
	poly = 1.0f + s * (0.33333333f + s * (0.20000000f +
	       s * (0.14285714f + s * 0.11111111f)));

	return (float)e + (2.8853900817779268f * r) * poly;
}

/*
 * TODO: Remove this workaround and restore uniform __attribute__((weak))
 * linkage once Zephyr's Xtensa LLEXT loader (llext_link_plt()) supports
 * STB_WEAK relocations. Currently it only relocates STB_GLOBAL and STB_LOCAL
 * symbols, leaving STB_WEAK slots zeroed, while standalone LLEXTs have
 * isolated private symbol tables and will not collide across modules.
 */
#if defined(LLEXT_MODULE) || defined(LL_EXTENSION_BUILD)
#define NS2_SHIM_WEAK
#else
#define NS2_SHIM_WEAK __attribute__((weak))
#endif

NS2_SHIM_WEAK float log10f(float x)
{
	return ns2_log2f(x) * 0.3010299956639812f;
}

NS2_SHIM_WEAK double log10(double x)
{
	return (double)log10f((float)x);
}

NS2_SHIM_WEAK float floorf(float x)
{
	int i = (int)x;

	if (x < 0.0f && (float)i != x)
		i--;
	return (float)i;
}

NS2_SHIM_WEAK double floor(double x)
{
	return (double)floorf((float)x);
}

NS2_SHIM_WEAK float ceilf(float x)
{
	int i = (int)x;

	if (x > 0.0f && (float)i != x)
		i++;
	return (float)i;
}

static inline float ns2_roundf(float x)
{
	return (x >= 0.0f) ? floorf(x + 0.5f) : ceilf(x - 0.5f);
}

NS2_SHIM_WEAK float fabsf(float x)
{
	return (x < 0.0f) ? -x : x;
}

NS2_SHIM_WEAK double fabs(double x)
{
	return (x < 0.0) ? -x : x;
}

NS2_SHIM_WEAK float sqrtf(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	float y;

	if (x <= 0.0f)
		return 0.0f;

	u.i = 0x1fbd1df5U + (u.i >> 1);
	y = u.f;
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	return y;
}

NS2_SHIM_WEAK double sqrt(double x)
{
	return (double)sqrtf((float)x);
}

static inline void ns2_sincosf_poly(float z, float *s_out, float *c_out)
{
	float z2 = z * z;

	*s_out = z * (1.0f + z2 * (-0.166666667f + z2 * (0.008333333f - z2 * 0.0001984127f)));
	*c_out = 1.0f + z2 * (-0.5f + z2 * (0.041666667f + z2 * (-0.0013888889f + z2 * 0.0000248016f)));
}

NS2_SHIM_WEAK float sinf(float x)
{
	const float inv_half_pi = 0.636619772367581343f;
	const float half_pi_hi  = 1.5707963267948966f;
	int k = (int)ns2_roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	ns2_sincosf_poly(z, &s, &c);

	switch ((k % 4 + 4) % 4) {
	case 0: return s;
	case 1: return c;
	case 2: return -s;
	case 3: default: return -c;
	}
}

NS2_SHIM_WEAK double sin(double x)
{
	return (double)sinf((float)x);
}

NS2_SHIM_WEAK float cosf(float x)
{
	const float inv_half_pi = 0.636619772367581343f;
	const float half_pi_hi  = 1.5707963267948966f;
	int k = (int)ns2_roundf(x * inv_half_pi);
	float z = x - (float)k * half_pi_hi;
	float s, c;

	ns2_sincosf_poly(z, &s, &c);

	switch ((k % 4 + 4) % 4) {
	case 0: return c;
	case 1: return -s;
	case 2: return -c;
	case 3: default: return s;
	}
}

NS2_SHIM_WEAK double cos(double x)
{
	return (double)cosf((float)x);
}

NS2_SHIM_WEAK float exp2f(float x)
{
	int n;
	float f, p;

	if (x >= 127.0f)
		return 3.40282347e+38f;
	if (x < -126.0f)
		return 0.0f;

	n = (int)(x >= 0.0f ? x + 0.5f : x - 0.5f);
	if (n > 127)
		return 3.40282347e+38f;
	if (n < -126)
		return 0.0f;

	f = (x - (float)n) * 0.69314718f;
	p = 1.0f + f * (1.0f + f * (0.5f + f * (0.16666667f +
	    f * (0.04166667f + f * (0.00833333f + f * 0.00138889f)))));
	return p * ns2_ldexp2(n);
}

NS2_SHIM_WEAK float expf(float x)
{
	return exp2f(x * 1.4426950408889634f);
}

NS2_SHIM_WEAK double exp(double x)
{
	return (double)expf((float)x);
}
