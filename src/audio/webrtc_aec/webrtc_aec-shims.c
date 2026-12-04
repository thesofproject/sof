// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Memory allocator shims for WebRTC modules.
//
// Maps malloc/calloc/free to SOF's rmalloc/rzalloc/rfree on SOF_MEM_FLAG_USER heap.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/common.h>
#include <rtos/alloc.h>
#include <rtos/panic.h>
#include "webrtc_aec.h"
#if !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#include <rtos/userspace_helper.h>
static APP_SYSUSER_BSS struct processing_module *active_aec_mod;
static APP_SYSUSER_BSS size_t webrtc_alloc_bytes;
#else
static struct processing_module *active_aec_mod;
static size_t webrtc_alloc_bytes;
#endif

LOG_MODULE_DECLARE(webrtc_aec, CONFIG_SOF_LOG_LEVEL);

#if WEBRTC_AEC_HAVE_ARENA
/**
 * \brief Bump allocator arena for the AEC3 instance.
 *
 * The WebRTC C++ code cannot report an allocation failure without
 * exceptions, so a failed new panics the DSP. To fail gracefully the AEC3
 * backend allocates the whole instance memory as one block in prepare,
 * where a failure is returned as -ENOMEM, and builds the instance into it.
 * Frees of arena memory are ignored, the arena is rewound when the
 * instance is destroyed. Allocations are served from the arena only in the
 * thread that opened it, and when the arena is full they fall back to the
 * heap.
 */
struct webrtc_aec_arena {
	char *base;		/**< Arena start, NULL if not allocated */
	size_t size;		/**< Arena size in bytes */
	size_t used;		/**< Bytes used since the last rewind */
	size_t overflow;	/**< Bytes that did not fit and came from the heap */
	k_tid_t owner;		/**< Thread that may allocate, NULL if closed */
};

#if !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
static APP_SYSUSER_BSS struct webrtc_aec_arena webrtc_arena;
#else
static struct webrtc_aec_arena webrtc_arena;
#endif

#define WEBRTC_AEC_ARENA_ALIGN	16
#endif

/**
 * \brief Get the bytes allocated by the WebRTC library since the last reset.
 *
 * Frees are not subtracted, so this is the allocated total, e.g. the
 * footprint of a backend instance when read after its creation.
 *
 * \return Allocated bytes
 */
size_t webrtc_aec_get_alloc_bytes(void)
{
	return webrtc_alloc_bytes;
}

/**
 * \brief Reset the allocated bytes counter, see webrtc_aec_get_alloc_bytes().
 */
void webrtc_aec_reset_alloc_bytes(void)
{
	webrtc_alloc_bytes = 0;
}

/**
 * \brief Account an allocation and report a failed one.
 *
 * \param[in] p    Allocated memory, NULL if the allocation failed
 * \param[in] size Requested size in bytes
 * \return The p argument
 */
static void *webrtc_alloc_done(void *p, size_t size)
{
	if (p)
		webrtc_alloc_bytes += size;
	else if (active_aec_mod)
		comp_err(active_aec_mod->dev,
			 "webrtc_aec: alloc of %zu bytes failed, %zu bytes allocated before",
			 size, webrtc_alloc_bytes);
	return p;
}

void webrtc_aec_set_active_mod(struct processing_module *mod)
{
	active_aec_mod = mod;
}

struct processing_module *webrtc_aec_get_active_mod(void)
{
	return active_aec_mod;
}

#if WEBRTC_AEC_HAVE_ARENA
int webrtc_aec_arena_alloc(struct processing_module *mod, size_t size)
{
	if (webrtc_arena.base && webrtc_arena.size == size)
		return 0;

	webrtc_aec_arena_free(mod);
	webrtc_arena.base = mod_alloc_align(mod, size, WEBRTC_AEC_ARENA_ALIGN);
	if (!webrtc_arena.base) {
		comp_err(mod->dev, "webrtc_aec: failed to allocate %zu bytes AEC3 arena", size);
		return -ENOMEM;
	}

	webrtc_arena.size = size;
	webrtc_arena.used = 0;
	webrtc_arena.overflow = 0;
	webrtc_arena.owner = NULL;
	return 0;
}

void webrtc_aec_arena_free(struct processing_module *mod)
{
	if (webrtc_arena.base)
		mod_free(mod, webrtc_arena.base);

	webrtc_arena.base = NULL;
	webrtc_arena.size = 0;
	webrtc_arena.owner = NULL;
}

void webrtc_aec_arena_open(void)
{
	webrtc_arena.used = 0;
	webrtc_arena.overflow = 0;
	webrtc_arena.owner = webrtc_arena.base ? k_current_get() : NULL;
}

void webrtc_aec_arena_close(void)
{
	webrtc_arena.owner = NULL;
}

size_t webrtc_aec_arena_used(void)
{
	return webrtc_arena.used;
}

size_t webrtc_aec_arena_overflow(void)
{
	return webrtc_arena.overflow;
}

/**
 * \brief Check if the arena is open for the current thread.
 *
 * \return True if the current thread is creating an instance in the arena
 */
static bool webrtc_arena_owner_is_me(void)
{
	return webrtc_arena.owner && webrtc_arena.owner == k_current_get();
}

/**
 * \brief Allocate from the arena if it is open for the current thread.
 *
 * \param[in] size Requested size in bytes
 * \return Arena memory, NULL to allocate from the heap instead
 */
static void *webrtc_arena_get(size_t size)
{
	size_t start = ALIGN_UP(webrtc_arena.used, WEBRTC_AEC_ARENA_ALIGN);

	if (!webrtc_arena_owner_is_me())
		return NULL;

	if (start > webrtc_arena.size || size > webrtc_arena.size - start) {
		webrtc_arena.overflow += size;
		return NULL;
	}

	webrtc_arena.used = start + size;
	webrtc_alloc_bytes += size;
	return webrtc_arena.base + start;
}

/**
 * \brief Check if memory is in the arena.
 *
 * \param[in] ptr Memory to check
 * \return True if ptr is in the arena
 */
static bool webrtc_arena_has(const void *ptr)
{
	const char *p = ptr;

	return webrtc_arena.base && p >= webrtc_arena.base &&
	       p < webrtc_arena.base + webrtc_arena.size;
}
#else
static inline void *webrtc_arena_get(size_t size) { return NULL; }
static inline bool webrtc_arena_owner_is_me(void) { return false; }
static inline bool webrtc_arena_has(const void *ptr) { return false; }
#endif

void *webrtc_malloc(size_t size)
{
	void *p;

	if (size == 0)
		return NULL;

	p = webrtc_arena_get(size);
	if (p)
		return p;

	if (active_aec_mod)
		return webrtc_alloc_done(mod_alloc(active_aec_mod, size), size);
	return webrtc_alloc_done(rmalloc(SOF_MEM_FLAG_USER, size), size);
}

/**
 * \brief Allocate memory for the C++ new operators.
 *
 * The new operators are global, so they serve also other C++ modules than
 * the AEC, possibly on other cores. Use the AEC3 arena when it is open for
 * the current thread, otherwise the system heap. The module allocator of the
 * AEC is not used since the memory could then be freed with the AEC module.
 *
 * \param[in] size Requested size in bytes
 * \return Allocated memory or NULL
 */
void *webrtc_cxx_malloc(size_t size)
{
	void *p;

	if (size == 0)
		size = 1;

	p = webrtc_arena_get(size);
	if (p)
		return p;

	p = rmalloc(SOF_MEM_FLAG_USER, size);
	if (!p)
		LOG_ERR("webrtc_aec: new of %zu bytes failed", size);
	else if (webrtc_arena_owner_is_me())
		webrtc_alloc_bytes += size;
	return p;
}

/**
 * \brief Free memory from webrtc_cxx_malloc().
 *
 * \param[in] ptr Memory to free, arena memory is ignored
 */
void webrtc_cxx_free(void *ptr)
{
	if (!ptr || webrtc_arena_has(ptr))
		return;

	rfree(ptr);
}

void webrtc_free(void *ptr)
{
	/* Arena memory is released by rewinding the whole arena */
	if (!ptr || webrtc_arena_has(ptr))
		return;

	if (active_aec_mod) {
		mod_free(active_aec_mod, ptr);
		return;
	}
	rfree(ptr);
}

void *webrtc_calloc(size_t nmemb, size_t size)
{
	size_t total = nmemb * size;
	void *p;

	if (total == 0)
		return NULL;

	p = webrtc_arena_get(total);
	if (p)
		return memset(p, 0, total);

	if (active_aec_mod)
		return webrtc_alloc_done(mod_zalloc(active_aec_mod, total), total);
	return webrtc_alloc_done(rzalloc(SOF_MEM_FLAG_USER, total), total);
}

void *webrtc_realloc(void *ptr, size_t size)
{
	if (!ptr)
		return webrtc_malloc(size);

	if (size == 0) {
		webrtc_free(ptr);
		return NULL;
	}

	/* Not called by AECm; k_panic() is not exported to LLEXT modules */
	return NULL;
}

#if defined(LLEXT_MODULE) || defined(LL_EXTENSION_BUILD)
/*
 * The base firmware does not export abs() and qsort() to LLEXT modules, the
 * Float AEC needs them. The only qsort() call sorts a few tens of floats
 * once per 10 ms block, so an insertion sort is sufficient.
 */

/**
 * \brief Absolute value of an integer.
 *
 * \param[in] x Integer value
 * \return Absolute value of x
 */
int abs(int x)
{
	return x < 0 ? -x : x;
}

/**
 * \brief Sort an array, insertion sort replacement of the C library qsort().
 *
 * Adjacent elements are swapped byte by byte, so any element size works.
 *
 * \param[in,out] base  Array to sort
 * \param[in]     nmemb Number of elements
 * \param[in]     size  Element size in bytes
 * \param[in]     compar Comparison function as for qsort()
 */
void qsort(void *base, size_t nmemb, size_t size,
	   int (*compar)(const void *, const void *))
{
	uint8_t *a = base;
	uint8_t *p, *q, t;
	size_t i, j, k;

	for (i = 1; i < nmemb; i++) {
		for (j = i; j > 0; j--) {
			p = a + (j - 1) * size;
			q = p + size;
			if (compar(p, q) <= 0)
				break;
			for (k = 0; k < size; k++) {
				t = p[k];
				p[k] = q[k];
				q[k] = t;
			}
		}
	}
}
#endif /* LLEXT_MODULE || LL_EXTENSION_BUILD */
