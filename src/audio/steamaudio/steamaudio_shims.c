/* SPDX-License-Identifier: BSD-3-Clause
 *
 * C runtime / libc / math shims for Valve Steam Audio on SOF DSP
 * (both built-in and LLEXT contexts).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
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
static K_MUTEX_DEFINE(sa_alloc_klock);
#if CONFIG_SOF_USERSPACE_LL
static APP_SYSUSER_BSS SYS_MUTEX_DEFINE(sa_alloc_ulock);
#endif
#elif defined(__ZEPHYR__)
#include <zephyr/kernel.h>
static K_MUTEX_DEFINE(sa_alloc_klock);
#endif
static APP_SYSUSER_BSS struct processing_module *active_sa_mod;
#else
static struct processing_module *active_sa_mod;
#endif

#define SA_ALLOC_MAGIC 0x53544541U /* "STEA" */
#define SA_ALLOC_HDR_SIZE ((sizeof(struct sa_alloc_hdr) + 15U) & ~15U)

struct sa_alloc_hdr {
	uint32_t magic;
	size_t size;
	struct processing_module *owner;
	void *raw_base;
};

static void sa_alloc_lock(void)
{
#if defined(__ZEPHYR__) && !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#if !defined(CONFIG_ZEPHYR_POSIX) && CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context()) {
		sys_mutex_lock(&sa_alloc_ulock, K_FOREVER);
		return;
	}
#endif
	k_mutex_lock(&sa_alloc_klock, K_FOREVER);
#endif
}

static void sa_alloc_unlock(void)
{
#if defined(__ZEPHYR__) && !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#if !defined(CONFIG_ZEPHYR_POSIX) && CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context()) {
		sys_mutex_unlock(&sa_alloc_ulock);
		return;
	}
#endif
	k_mutex_unlock(&sa_alloc_klock);
#endif
}

void steamaudio_backend_enter(struct processing_module *mod)
{
	sa_alloc_lock();
	active_sa_mod = mod;
}

void steamaudio_backend_exit(struct processing_module *mod)
{
	if (active_sa_mod == mod)
		active_sa_mod = NULL;
	sa_alloc_unlock();
}

void steamaudio_panic(void)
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
	steamaudio_panic();
	__builtin_unreachable();
}
#endif

static void sa_raw_free_for(struct processing_module *mod, void *ptr)
{
	if (mod)
		mod_free(mod, ptr);
	else
		rfree(ptr);
}

static void *sa_aligned_alloc_for(struct processing_module *mod, size_t alignment, size_t size)
{
	size_t align = alignment < 16U ? 16U : alignment;
	size_t total;
	void *raw;
	uintptr_t aligned_addr;
	struct sa_alloc_hdr *hdr;

	if (size == 0)
		size = 1;

	total = size + align + SA_ALLOC_HDR_SIZE;
	raw = mod ? mod_alloc(mod, total) : rmalloc(SOF_MEM_FLAG_USER, total);
	if (!raw)
		return NULL;

	aligned_addr = ((uintptr_t)raw + SA_ALLOC_HDR_SIZE + align - 1U) & ~(align - 1U);
	hdr = (struct sa_alloc_hdr *)(aligned_addr - SA_ALLOC_HDR_SIZE);
	hdr->magic = SA_ALLOC_MAGIC;
	hdr->size = size;
	hdr->owner = mod;
	hdr->raw_base = raw;
	return (void *)aligned_addr;
}

void *sa_shim_malloc(size_t size)
{
	return sa_aligned_alloc_for(active_sa_mod, 16U, size);
}

int sa_shim_posix_memalign(void **memptr, size_t alignment, size_t size)
{
	void *p;

	if (!memptr)
		return -1;
	p = sa_aligned_alloc_for(active_sa_mod, alignment, size);
	if (!p)
		return 12; /* ENOMEM */
	*memptr = p;
	return 0;
}

void sa_shim_free(void *ptr)
{
	struct sa_alloc_hdr *hdr;

	if (!ptr)
		return;

	hdr = (struct sa_alloc_hdr *)((uint8_t *)ptr - SA_ALLOC_HDR_SIZE);
	if (hdr->magic == SA_ALLOC_MAGIC) {
		struct processing_module *owner = hdr->owner;
		void *raw = hdr->raw_base;

		hdr->magic = 0;
		sa_raw_free_for(owner, raw);
	} else {
		sa_raw_free_for(active_sa_mod, ptr);
	}
}

void *sa_shim_calloc(size_t nmemb, size_t size)
{
	size_t total = nmemb * size;
	void *p;

	if (nmemb != 0 && total / nmemb != size)
		return NULL;

	p = sa_shim_malloc(total);
	if (p && total > 0)
		memset(p, 0, total);
	return p;
}

void *sa_shim_realloc(void *ptr, size_t size)
{
	struct sa_alloc_hdr *hdr;
	size_t copy_sz;
	void *new_ptr;

	if (!ptr)
		return sa_shim_malloc(size);

	if (size == 0) {
		sa_shim_free(ptr);
		return NULL;
	}

	hdr = (struct sa_alloc_hdr *)((uint8_t *)ptr - SA_ALLOC_HDR_SIZE);
	if (hdr->magic != SA_ALLOC_MAGIC)
		return NULL;

	new_ptr = sa_aligned_alloc_for(hdr->owner, 16U, size);
	if (!new_ptr)
		return NULL;

	copy_sz = hdr->size < size ? hdr->size : size;
	memcpy(new_ptr, ptr, copy_sz);
	sa_shim_free(ptr);
	return new_ptr;
}

#if defined(LL_EXTENSION_BUILD) || defined(LLEXT_MODULE)
void *malloc(size_t size) { return sa_shim_malloc(size); }
void free(void *ptr) { sa_shim_free(ptr); }
void *calloc(size_t nmemb, size_t size) { return sa_shim_calloc(nmemb, size); }
void *realloc(void *ptr, size_t size) { return sa_shim_realloc(ptr, size); }
int posix_memalign(void **memptr, size_t alignment, size_t size)
{
	return sa_shim_posix_memalign(memptr, alignment, size);
}

static int sa_llext_errno;
int *z_errno_wrap(void) { return &sa_llext_errno; }
int *__errno(void) { return &sa_llext_errno; }
#endif

#if !defined(UNIT_TEST) && !defined(CONFIG_ZEPHYR_POSIX)
/* Minimal stdio / PRNG stubs for Valve ipl::Log & reverb */
static uint32_t sa_rng_state = 0x12345678U;

int rand(void)
{
	sa_rng_state = sa_rng_state * 1664525U + 1013904223U;
	return (int)((sa_rng_state >> 1) & 0x7fffffffU);
}

int vsnprintf(char *str, size_t size, const char *format, va_list ap)
{
	(void)ap;
	if (str && size > 0) {
		size_t n = 0;

		while (format && format[n] && n + 1 < size) {
			str[n] = format[n];
			n++;
		}
		str[n] = '\0';
		return (int)n;
	}
	return 0;
}

int vsprintf(char *str, const char *format, va_list ap)
{
	return vsnprintf(str, 256, format, ap);
}

int sprintf(char *str, const char *format, ...)
{
	va_list ap;
	int r;

	va_start(ap, format);
	r = vsnprintf(str, 256, format, ap);
	va_end(ap);
	return r;
}

int printf(const char *format, ...)
{
	(void)format;
	return 0;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, void *stream)
{
	(void)ptr;
	(void)size;
	(void)stream;
	return nmemb;
}

int finite(double x)
{
	union { double d; uint64_t u; } v = { .d = x };

	return ((v.u >> 52) & 0x7ffU) != 0x7ffU;
}

float sqrtf(float x);
float expf(float x);
float sinf(float x);
float cosf(float x);
float atan2f(float y, float x);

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

/* ============================ Math ============================== */

float fabsf(float x)
{
	return (x < 0.0f) ? -x : x;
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
#endif
