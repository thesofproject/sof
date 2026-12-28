/* SPDX-License-Identifier: BSD-3-Clause
 *
 * C runtime / libc / math shims for Google Resonance Audio on SOF DSP
 * (both built-in and LLEXT contexts).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <rtos/alloc.h>

#if defined(UNIT_TEST) || defined(CONFIG_ZEPHYR_POSIX)
#include <stdlib.h>
#endif

#if !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#if defined(__ZEPHYR__)
#include <rtos/mutex.h>
#include <rtos/userspace_data.h>
#endif
#include <rtos/userspace_helper.h>
#if defined(__ZEPHYR__) && !defined(CONFIG_ZEPHYR_POSIX)
#include <zephyr/kernel.h>
static K_MUTEX_DEFINE(res_alloc_klock);
#if CONFIG_SOF_USERSPACE_LL
static APP_SYSUSER_BSS SYS_MUTEX_DEFINE(res_alloc_ulock);
#endif
#elif defined(__ZEPHYR__)
#include <zephyr/kernel.h>
static K_MUTEX_DEFINE(res_alloc_klock);
#endif
static APP_SYSUSER_BSS struct processing_module *active_res_mod;
#else
static struct processing_module *active_res_mod;
#endif

#define RES_ALLOC_MAGIC 0x52455341U /* "RESA" */
#define RES_ALLOC_HDR_SIZE ((sizeof(struct res_alloc_hdr) + 15U) & ~15U)

struct res_alloc_hdr {
	uint32_t magic;
	size_t size;
	struct processing_module *owner;
};

static void res_alloc_lock(void)
{
#if defined(__ZEPHYR__) && !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#if !defined(CONFIG_ZEPHYR_POSIX) && CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context()) {
		sys_mutex_lock(&res_alloc_ulock, K_FOREVER);
		return;
	}
#endif
	k_mutex_lock(&res_alloc_klock, K_FOREVER);
#endif
}

static void res_alloc_unlock(void)
{
#if defined(__ZEPHYR__) && !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#if !defined(CONFIG_ZEPHYR_POSIX) && CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context()) {
		sys_mutex_unlock(&res_alloc_ulock);
		return;
	}
#endif
	k_mutex_unlock(&res_alloc_klock);
#endif
}

void resonance_audio_backend_enter(struct processing_module *mod)
{
	res_alloc_lock();
	active_res_mod = mod;
}

void resonance_audio_backend_exit(struct processing_module *mod)
{
	if (active_res_mod == mod)
		active_res_mod = NULL;
	res_alloc_unlock();
}

void resonance_audio_set_active_mod(struct processing_module *mod)
{
	active_res_mod = mod;
}

struct processing_module *resonance_audio_get_active_mod(void)
{
	return active_res_mod;
}

void resonance_panic(void)
{
#if defined(UNIT_TEST) || defined(CONFIG_ZEPHYR_POSIX)
	abort();
#elif defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE)
	__builtin_trap();
#else
	k_panic();
#endif
}

#if defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE)
void abort(void)
{
	resonance_panic();
	__builtin_unreachable();
}
#endif

static void res_raw_free_for(struct processing_module *mod, void *ptr)
{
	if (mod)
		mod_free(mod, ptr);
	else
		rfree(ptr);
}

static void *res_malloc_for(struct processing_module *mod, size_t size)
{
	struct res_alloc_hdr *hdr;
	size_t total;

	if (size == 0)
		size = 1;

	total = RES_ALLOC_HDR_SIZE + size;
	hdr = mod ? mod_alloc(mod, total) : rmalloc(SOF_MEM_FLAG_USER, total);
	if (!hdr)
		return NULL;

	hdr->magic = RES_ALLOC_MAGIC;
	hdr->size = size;
	hdr->owner = mod;
	return (uint8_t *)hdr + RES_ALLOC_HDR_SIZE;
}

void *res_shim_malloc(size_t size)
{
	return res_malloc_for(active_res_mod, size);
}

void res_shim_free(void *ptr)
{
	struct res_alloc_hdr *hdr;

	if (!ptr)
		return;

	hdr = (struct res_alloc_hdr *)((uint8_t *)ptr - RES_ALLOC_HDR_SIZE);
	if (hdr->magic == RES_ALLOC_MAGIC) {
		struct processing_module *owner = hdr->owner;

		hdr->magic = 0;
		res_raw_free_for(owner, hdr);
	} else {
		res_raw_free_for(active_res_mod, ptr);
	}
}

void *res_shim_calloc(size_t nmemb, size_t size)
{
	size_t total = nmemb * size;
	void *p;

	if (nmemb != 0 && total / nmemb != size)
		return NULL;

	p = res_shim_malloc(total);
	if (p && total > 0)
		memset(p, 0, total);
	return p;
}

void *res_shim_realloc(void *ptr, size_t size)
{
	struct res_alloc_hdr *hdr;
	size_t copy_sz;
	void *new_ptr;

	if (!ptr)
		return res_shim_malloc(size);

	if (size == 0) {
		res_shim_free(ptr);
		return NULL;
	}

	hdr = (struct res_alloc_hdr *)((uint8_t *)ptr - RES_ALLOC_HDR_SIZE);
	if (hdr->magic != RES_ALLOC_MAGIC)
		return NULL;

	new_ptr = res_malloc_for(hdr->owner, size);
	if (!new_ptr)
		return NULL;

	copy_sz = hdr->size < size ? hdr->size : size;
	memcpy(new_ptr, ptr, copy_sz);
	res_shim_free(ptr);
	return new_ptr;
}

#if defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE)
void *malloc(size_t size)
{
	return res_shim_malloc(size);
}

void free(void *ptr)
{
	res_shim_free(ptr);
}

void *calloc(size_t nmemb, size_t size)
{
	return res_shim_calloc(nmemb, size);
}

void *realloc(void *ptr, size_t size)
{
	return res_shim_realloc(ptr, size);
}

static int res_llext_errno;

int *z_errno_wrap(void)
{
	return &res_llext_errno;
}

int *__errno(void)
{
	return &res_llext_errno;
}
#endif

#if !defined(UNIT_TEST) && !defined(CONFIG_ZEPHYR_POSIX)
/* ============================ PRNG ============================== */

static uint32_t res_rng_state = 0x12345678U;

void srand(unsigned int seed)
{
	res_rng_state = seed ? seed : 0x12345678U;
}

int rand(void)
{
	res_rng_state = res_rng_state * 1664525U + 1013904223U;
	return (int)((res_rng_state >> 1) & 0x7fffffffU);
}

/* ============================ Math ============================== */

float fabsf(float x)
{
	return (x < 0.0f) ? -x : x;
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

static inline float res_ldexp2(int n)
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

static float res_exp2f(float x)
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
	return p * res_ldexp2(n);
}

float expf(float x)
{
	return res_exp2f(x * 1.4426950408889634f);
}

#if defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE) || !defined(CONFIG_MINIMAL_LIBC)
float sqrtf(float x)
{
	union { float f; uint32_t i; } u = { .f = x };
	float y;

	if (x <= 0.0f)
		return 0.0f;

	u.i = (u.i >> 1) + 0x1fc00000U;
	y = u.f;
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	y = 0.5f * (y + x / y);
	return y;
}
#else
float sqrtf(float x);
#endif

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
	return res_exp2f(y * log2f(x));
}

#if defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE) || !defined(CONFIG_MINIMAL_LIBC)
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
#else
double sqrt(double x);
#endif

double pow(double x, double y)
{
	long long yi;

	if (y == 0.0)
		return 1.0;
	if (x == 0.0)
		return (y > 0.0) ? 0.0 : 1.0;
	if (y == 1.0)
		return x;
	if (y == 2.0)
		return x * x;
	if (y == 0.5)
		return sqrt(x);

	yi = (long long)y;
	if ((double)yi == y && yi >= -1024 && yi <= 1024) {
		unsigned long long n = (yi < 0) ? (unsigned long long)(-yi)
						: (unsigned long long)yi;
		double base = (yi < 0) ? (1.0 / x) : x;
		double res = 1.0;

		while (n) {
			if (n & 1ULL)
				res *= base;
			n >>= 1;
			if (n)
				base *= base;
		}
		return res;
	}

	if (x < 0.0)
		return 0.0;

	return (double)powf((float)x, (float)y);
}

static inline void res_sincosf_poly(float z, float *s_out, float *c_out)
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

	res_sincosf_poly(z, &s, &c);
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

	res_sincosf_poly(z, &s, &c);
	switch ((k % 4 + 4) % 4) {
	case 0: return c;
	case 1: return -s;
	case 2: return -c;
	case 3: default: return s;
	}
}

float tanf(float x)
{
	float c = cosf(x);

	if (fabsf(c) < 1e-7f)
		return (c >= 0.0f) ? 1e7f : -1e7f;
	return sinf(x) / c;
}

float sinhf(float x)
{
	float ep = expf(x);
	float em = expf(-x);

	return 0.5f * (ep - em);
}

static float res_atanf_unit(float x)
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

	if (ax >= ay) {
		a = res_atanf_unit(ay / ax);
	} else {
		a = half_pi - res_atanf_unit(ax / ay);
	}

	if (x < 0.0f)
		a = pi - a;
	if (y < 0.0f)
		a = -a;
	return a;
}

float acosf(float x)
{
	const float half_pi = 1.5707963267948966f;

	if (x >= 1.0f)
		return 0.0f;
	if (x <= -1.0f)
		return 3.1415926535897932f;
	return half_pi - atan2f(x, sqrtf(1.0f - x * x));
}
#endif
