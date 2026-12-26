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

#if defined(__ZEPHYR__)
LOG_MODULE_DECLARE(steamaudio, CONFIG_SOF_LOG_LEVEL);
#endif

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
	/*
	 * Hybrid allocator with bidirectional fallback:
	 * - Small allocations (< 4 KB): mod_alloc() -> sub-page sys_heap (sof_heap),
	 *   avoiding 4 KB MMU page waste per tiny C++ object / std::unique_ptr.
	 * - Large allocations (>= 4 KB): mod_balloc() -> 1.25 MB VMH (4 KB pages),
	 *   falling back to mod_alloc() if a single object (e.g., 113 KB ReverbEffect)
	 *   exceeds VMH's max contiguous block size.
	 */
	if (total >= 4096U) {
		raw = mod ? mod_balloc(mod, total) : rballoc(SOF_MEM_FLAG_USER, total);
		if (!raw)
			raw = mod ? mod_alloc(mod, total) : rmalloc(SOF_MEM_FLAG_USER, total);
	} else {
		raw = mod ? mod_alloc(mod, total) : rmalloc(SOF_MEM_FLAG_USER, total);
		if (!raw)
			raw = mod ? mod_balloc(mod, total) : rballoc(SOF_MEM_FLAG_USER, total);
	}
	if (!raw) {
		if (mod)
			comp_err(mod->dev, "steamaudio: OOM alloc size=%u total=%u",
				 (unsigned int)size, (unsigned int)total);
		return NULL;
	}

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
#endif
