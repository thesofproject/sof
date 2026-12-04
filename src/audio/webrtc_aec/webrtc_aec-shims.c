// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Memory allocator shims for WebRTC modules.
//
// Maps malloc/calloc/free to the module allocator of the webrtc_aec instance
// whose memory context the current thread has entered, otherwise to SOF's
// rmalloc/rzalloc/rfree on SOF_MEM_FLAG_USER heap.

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/common.h>
#include <rtos/alloc.h>
#include <rtos/panic.h>
#include "webrtc_aec.h"
#if !defined(LLEXT_MODULE)
#include <rtos/userspace_helper.h>
#define WEBRTC_AEC_BSS APP_SYSUSER_BSS
#else
#define WEBRTC_AEC_BSS
#endif

LOG_MODULE_DECLARE(webrtc_aec, CONFIG_SOF_LOG_LEVEL);

/* Memory context entered by webrtc_aec_mem_enter(), NULL if none */
static WEBRTC_AEC_BSS struct webrtc_aec_mem *webrtc_mem_cur;

struct webrtc_aec_mem *webrtc_aec_mem_enter(struct webrtc_aec_mem *mem)
{
	struct webrtc_aec_mem *prev = webrtc_mem_cur;

	mem->thread = k_current_get();
	webrtc_mem_cur = mem;
	return prev;
}

void webrtc_aec_mem_exit(struct webrtc_aec_mem *prev)
{
	webrtc_mem_cur = prev;
}

/**
 * \brief Get the memory context entered by the current thread.
 *
 * \return Memory context, NULL if the current thread has not entered one
 */
static struct webrtc_aec_mem *webrtc_mem_get(void)
{
	struct webrtc_aec_mem *mem = webrtc_mem_cur;

	return mem && mem->thread == k_current_get() ? mem : NULL;
}

/**
 * \brief Account an allocation and report a failed one.
 *
 * \param[in] mem  Memory context of the allocation
 * \param[in] p    Allocated memory, NULL if the allocation failed
 * \param[in] size Requested size in bytes
 * \return The p argument
 */
static void *webrtc_alloc_done(struct webrtc_aec_mem *mem, void *p, size_t size)
{
	if (p)
		mem->alloc_bytes += size;
	else
		comp_err(mem->mod->dev,
			 "webrtc_aec: alloc of %zu bytes failed, %zu bytes allocated before",
			 size, mem->alloc_bytes);
	return p;
}

#if WEBRTC_AEC_HAVE_ARENA
#define WEBRTC_AEC_ARENA_ALIGN	16

/*
 * Arenas of all instances. C++ memory can be freed in any thread, e.g. in
 * processing, so a free looks up all arenas. Changed only in IPC context.
 */
static WEBRTC_AEC_BSS struct webrtc_aec_arena *webrtc_arenas[WEBRTC_AEC_ARENAS_MAX];

/**
 * \brief Add an arena to the arena list.
 *
 * \param[in] arena Arena with allocated memory
 * \return 0 on success, -ENOMEM if the list is full
 */
static int webrtc_arena_register(struct webrtc_aec_arena *arena)
{
	int i;

	for (i = 0; i < WEBRTC_AEC_ARENAS_MAX; i++) {
		if (!webrtc_arenas[i]) {
			webrtc_arenas[i] = arena;
			return 0;
		}
	}

	return -ENOMEM;
}

/**
 * \brief Remove an arena from the arena list.
 *
 * \param[in] arena Arena to remove
 */
static void webrtc_arena_unregister(struct webrtc_aec_arena *arena)
{
	int i;

	for (i = 0; i < WEBRTC_AEC_ARENAS_MAX; i++)
		if (webrtc_arenas[i] == arena)
			webrtc_arenas[i] = NULL;
}

int webrtc_aec_arena_alloc(struct webrtc_aec_mem *mem, size_t size)
{
	struct webrtc_aec_arena *arena = &mem->arena;
	int ret;

	if (arena->base && arena->size == size)
		return 0;

	webrtc_aec_arena_free(mem);
	arena->base = mod_alloc_align(mem->mod, size, WEBRTC_AEC_ARENA_ALIGN);
	if (!arena->base) {
		comp_err(mem->mod->dev, "webrtc_aec: failed to allocate %zu bytes AEC3 arena",
			 size);
		return -ENOMEM;
	}

	arena->size = size;
	arena->used = 0;
	arena->overflow = 0;
	arena->open = false;
	ret = webrtc_arena_register(arena);
	if (ret < 0) {
		comp_err(mem->mod->dev, "webrtc_aec: more than %d AEC3 arenas",
			 WEBRTC_AEC_ARENAS_MAX);
		webrtc_aec_arena_free(mem);
	}

	return ret;
}

void webrtc_aec_arena_free(struct webrtc_aec_mem *mem)
{
	struct webrtc_aec_arena *arena = &mem->arena;

	if (!arena->base)
		return;

	webrtc_arena_unregister(arena);
	mod_free(mem->mod, arena->base);
	arena->base = NULL;
	arena->size = 0;
	arena->open = false;
}

void webrtc_aec_arena_open(struct webrtc_aec_mem *mem)
{
	mem->arena.used = 0;
	mem->arena.overflow = 0;
	mem->arena.open = mem->arena.base != NULL;
}

void webrtc_aec_arena_close(struct webrtc_aec_mem *mem)
{
	mem->arena.open = false;
}

/**
 * \brief Allocate from the arena if it is open for the current thread.
 *
 * \param[in] size Requested size in bytes
 * \return Arena memory, NULL to allocate from the heap instead
 */
static void *webrtc_arena_get(size_t size)
{
	struct webrtc_aec_mem *mem = webrtc_mem_get();
	struct webrtc_aec_arena *arena;
	size_t start;

	if (!mem || !mem->arena.open)
		return NULL;

	arena = &mem->arena;
	start = ALIGN_UP(arena->used, WEBRTC_AEC_ARENA_ALIGN);
	if (start > arena->size || size > arena->size - start) {
		arena->overflow += size;
		return NULL;
	}

	arena->used = start + size;
	mem->alloc_bytes += size;
	return arena->base + start;
}

/**
 * \brief Check if memory is in an arena.
 *
 * \param[in] ptr Memory to check
 * \return True if ptr is in the arena of any instance
 */
static bool webrtc_arena_has(const void *ptr)
{
	const struct webrtc_aec_arena *arena;
	const char *p = ptr;
	int i;

	for (i = 0; i < WEBRTC_AEC_ARENAS_MAX; i++) {
		arena = webrtc_arenas[i];
		if (arena && arena->base && p >= arena->base &&
		    p < arena->base + arena->size)
			return true;
	}

	return false;
}
#else
static inline void *webrtc_arena_get(size_t size) { return NULL; }
static inline bool webrtc_arena_has(const void *ptr) { return false; }
#endif

void *webrtc_malloc(size_t size)
{
	struct webrtc_aec_mem *mem;
	void *p;

	if (size == 0)
		return NULL;

	p = webrtc_arena_get(size);
	if (p)
		return p;

	mem = webrtc_mem_get();
	if (mem)
		return webrtc_alloc_done(mem, mod_alloc(mem->mod, size), size);
	return rmalloc(SOF_MEM_FLAG_USER, size);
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
	struct webrtc_aec_mem *mem;
	void *p;

	if (size == 0)
		size = 1;

	p = webrtc_arena_get(size);
	if (p)
		return p;

	p = rmalloc(SOF_MEM_FLAG_USER, size);
	mem = webrtc_mem_get();
	if (!p)
		LOG_ERR("webrtc_aec: new of %zu bytes failed", size);
	else if (mem)
		mem->alloc_bytes += size;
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
	struct webrtc_aec_mem *mem;

	/* Arena memory is released by rewinding the whole arena */
	if (!ptr || webrtc_arena_has(ptr))
		return;

	mem = webrtc_mem_get();
	if (mem) {
		mod_free(mem->mod, ptr);
		return;
	}
	rfree(ptr);
}

void *webrtc_calloc(size_t nmemb, size_t size)
{
	struct webrtc_aec_mem *mem;
	size_t total = nmemb * size;
	void *p;

	if (total == 0)
		return NULL;

	p = webrtc_arena_get(total);
	if (p)
		return memset(p, 0, total);

	mem = webrtc_mem_get();
	if (mem)
		return webrtc_alloc_done(mem, mod_zalloc(mem->mod, total), total);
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
