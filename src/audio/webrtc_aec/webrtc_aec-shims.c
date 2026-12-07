// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Memory allocator shims for WebRTC modules.
//
// Maps malloc/calloc/free to SOF's rmalloc/rzalloc/rfree on SOF_MEM_FLAG_USER heap.

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <rtos/alloc.h>
#include <rtos/panic.h>
#if !defined(LLEXT_MODULE) && !defined(LL_EXTENSION_BUILD)
#include <rtos/userspace_helper.h>
static APP_SYSUSER_BSS struct processing_module *active_aec_mod;
#else
static struct processing_module *active_aec_mod;
#endif

void webrtc_aec_set_active_mod(struct processing_module *mod)
{
	active_aec_mod = mod;
}

struct processing_module *webrtc_aec_get_active_mod(void)
{
	return active_aec_mod;
}

void *webrtc_malloc(size_t size)
{
	if (size == 0)
		return NULL;

	if (active_aec_mod)
		return mod_alloc(active_aec_mod, size);
	return rmalloc(SOF_MEM_FLAG_USER, size);
}

void webrtc_free(void *ptr)
{
	if (!ptr)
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

	if (total == 0)
		return NULL;

	if (active_aec_mod)
		return mod_zalloc(active_aec_mod, total);
	return rzalloc(SOF_MEM_FLAG_USER, total);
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
