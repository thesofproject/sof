// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * User-mode interim heaps of the virtual regions with VREGION_FLAG_USER_HEAP,
 * and of the regions with VREGION_FLAG_OWNER_HEAP.
 *
 * The pipeline regions are mapped into the LL memory domain, and the IPC user
 * threads allocate from their interim heap. The heap metadata is in the
 * region memory, which LL and IPC user threads can write, so the heap runs in
 * those threads, in user mode: the kernel only reserves the interim range,
 * and vregion_user_heap_add() initialises the heap in it. The heap header at
 * the start of the range holds the usage counters and the sys_heap object.
 *
 * The user threads find the header of a region in a table in the system user
 * partition, which is mapped only into the LL memory domain, so DP threads
 * cannot add or change entries. One sys_mutex, also in that partition,
 * serialises the table and all the heaps.
 *
 * The region of a DP module is mapped into the memory domain of its DP thread,
 * the owner of the region, which is the only user of its interim heap. The
 * DP thread initialises the heap on its first interim allocation, in user
 * mode, and keeps the header in its allocation context, which only it trusts.
 * As it is the only user, the heap has no lock.
 */

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/sys_heap.h>

#include <sof/lib/alloc.h>
#include <sof/userspace/userspace_data.h>

#include <sof/common.h>
#include <sof/lib/vregion.h>
#include <sof/userspace/syscall_caller.h>

LOG_MODULE_DECLARE(vregion, CONFIG_SOF_LOG_LEVEL);

struct vregion_user_hdr {
	/* first, the kernel reads them for telemetry */
	struct vregion_user_heap_stats stats;
	struct sys_heap heap;
};

/* the heap starts at the cache line after the header */
#define VREGION_USER_HDR_SIZE	ROUND_UP(sizeof(struct vregion_user_hdr), PLATFORM_DCACHE_ALIGN)
/* sys_heap_init() asserts with too little memory, see interim_heap_init() */
#define VREGION_USER_HEAP_MIN	1024

/*
 * Initialise the heap in an interim range from vregion_interim_get(), in user
 * mode. Returns the header, at the uncached alias of the range start.
 */
static struct vregion_user_hdr *vheap_init(uintptr_t start, size_t size)
{
	struct vregion_user_hdr *hdr;

	if (size < VREGION_USER_HDR_SIZE + VREGION_USER_HEAP_MIN)
		return NULL;

	/*
	 * The metadata is only accessed through the uncached alias. Write back
	 * and drop any cached lines of the range, so that none is written back
	 * over it later.
	 */
	sys_cache_data_flush_and_invd_range(UINT_TO_POINTER(start), size);
	hdr = sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)
					 UINT_TO_POINTER(start));

	memset(&hdr->stats, 0, sizeof(hdr->stats));
	sys_heap_init(&hdr->heap, (uint8_t *)hdr + VREGION_USER_HDR_SIZE,
		      size - VREGION_USER_HDR_SIZE);
	/* sys_heap_init() does not set these */
	hdr->heap.init_mem = (uint8_t *)hdr + VREGION_USER_HDR_SIZE;
	hdr->heap.init_bytes = size - VREGION_USER_HDR_SIZE;

	return hdr;
}

/* Allocate from a heap. Returns the uncached alias. */
static void *vheap_alloc(struct vregion_user_hdr *hdr, size_t size, size_t alignment)
{
	void *ptr;

	/*
	 * The heap metadata is next to the allocations and both aliases are
	 * used, so never share a cache line between a cached allocation and
	 * metadata or another allocation.
	 */
	alignment = MAX(PLATFORM_DCACHE_ALIGN, alignment);
	if (size > SIZE_MAX - PLATFORM_DCACHE_ALIGN)
		return NULL;
	size = ROUND_UP(size, PLATFORM_DCACHE_ALIGN);

	ptr = sys_heap_aligned_alloc(&hdr->heap, alignment, size);
	if (ptr) {
		hdr->stats.allocated_bytes += sys_heap_usable_size(&hdr->heap, ptr);
		hdr->stats.max_allocated_bytes = MAX(hdr->stats.max_allocated_bytes,
						     hdr->stats.allocated_bytes);
	} else {
		hdr->stats.fail_count++;
		LOG_WRN("user heap alloc of %zu at %p failed", size, (void *)hdr);
	}

	return ptr;
}

/* bounds from user-writable memory, so for user-mode checks only */
static bool vheap_owns(struct vregion_user_hdr *hdr, void *uncached)
{
	uintptr_t start = (uintptr_t)hdr->heap.init_mem;
	uintptr_t addr = (uintptr_t)uncached;

	return addr >= start && addr - start < hdr->heap.init_bytes;
}

static void *vheap_uncached(void *ptr)
{
	if (sys_cache_is_ptr_cached(ptr))
		return sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);

	return ptr;
}

/* Free @ptr, either alias, to a heap that owns it */
static void vheap_free(struct vregion_user_hdr *hdr, void *ptr)
{
	void *uncached = vheap_uncached(ptr);
	size_t usable = sys_heap_usable_size(&hdr->heap, uncached);

	if (uncached != ptr)
		sys_cache_data_flush_and_invd_range(ptr, usable);

	hdr->stats.allocated_bytes -= MIN(usable, hdr->stats.allocated_bytes);
	sys_heap_free(&hdr->heap, uncached);
}

#if CONFIG_SOF_VREGION_USER_HEAP
struct vregion_user_entry {
	struct vregion *vr;
	struct vregion_user_hdr *hdr;	/* uncached alias */
};

static APP_SYSUSER_BSS struct vregion_user_entry vregion_user_heaps[CONFIG_SOF_VREGION_USER_HEAP_COUNT];
static APP_SYSUSER_BSS SYS_MUTEX_DEFINE(vregion_user_lock);

/* the table entry of vr, a free entry for NULL. Call with vregion_user_lock held. */
static struct vregion_user_entry *vregion_user_find(struct vregion *vr)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vregion_user_heaps); i++)
		if (vregion_user_heaps[i].vr == vr)
			return &vregion_user_heaps[i];

	return NULL;
}

/*
 * Whether vr may have a user-mode heap, without taking the lock, so that
 * allocations from the regions without one cost no lock. That includes all
 * lifetime allocations. Entries are only added and removed by the thread
 * that completes and frees the pipeline of the region, not while other
 * threads allocate from it. The table is in uncached memory.
 */
static bool vregion_user_listed(struct vregion *vr)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vregion_user_heaps); i++)
		if (vregion_user_heaps[i].vr == vr)
			return true;

	return false;
}

int vregion_user_heap_add(struct vregion *vr)
{
	struct vregion_user_entry *entry;
	struct vregion_user_hdr *hdr;
	uintptr_t start;
	size_t size;
	int ret;

	if (!vr)
		return -EINVAL;

	/* the kernel never runs the heap on user-writable metadata */
	if (!k_is_user_context()) {
		LOG_ERR("error: user heap of %p added in kernel context", (void *)vr);
		return -EPERM;
	}

	ret = vregion_interim_get(vr, &start, &size);
	if (ret < 0)
		goto out;

	ret = sys_mutex_lock(&vregion_user_lock, K_FOREVER);
	if (ret)
		goto out;

	/* reuse a stale entry of the same region */
	entry = vregion_user_find(vr);
	if (!entry)
		entry = vregion_user_find(NULL);

	hdr = entry ? vheap_init(start, size) : NULL;
	if (hdr) {
		entry->vr = vr;
		entry->hdr = hdr;
	} else {
		ret = entry ? -ENOMEM : -ENOSPC;
	}

	sys_mutex_unlock(&vregion_user_lock);

out:
	if (ret < 0)
		LOG_ERR("error: no user heap for %p: %d", (void *)vr, ret);

	return ret;
}

void vregion_user_heap_remove(struct vregion *vr)
{
	struct vregion_user_entry *entry;

	if (!vr || !k_is_user_context())
		return;

	if (sys_mutex_lock(&vregion_user_lock, K_FOREVER))
		return;

	entry = vregion_user_find(vr);
	if (entry) {
		if (entry->hdr->stats.allocated_bytes)
			LOG_WRN("user heap of %p removed with %zu bytes allocated",
				(void *)vr, entry->hdr->stats.allocated_bytes);
		entry->vr = NULL;
		entry->hdr = NULL;
	}

	sys_mutex_unlock(&vregion_user_lock);
}

int vregion_user_heap_stats_get(struct vregion *vr, struct vregion_user_heap_stats *stats)
{
	struct vregion_user_entry *entry;
	int ret;

	if (!vr || !k_is_user_context())
		return -ENOENT;

	ret = sys_mutex_lock(&vregion_user_lock, K_FOREVER);
	if (ret)
		return ret;

	entry = vregion_user_find(vr);
	if (entry)
		*stats = entry->hdr->stats;

	sys_mutex_unlock(&vregion_user_lock);

	return entry ? 0 : -ENOENT;
}

/*
 * Allocate from the user-mode heap of vr. Returns the uncached alias. Clears
 * @found if vr has no user-mode heap.
 */
static void *vregion_user_heap_alloc(struct vregion *vr, size_t size, size_t alignment,
				     bool *found)
{
	struct vregion_user_entry *entry;
	void *ptr = NULL;

	*found = false;

	if (!k_is_user_context() || !vregion_user_listed(vr))
		return NULL;

	if (sys_mutex_lock(&vregion_user_lock, K_FOREVER))
		return NULL;

	entry = vregion_user_find(vr);
	if (entry) {
		*found = true;
		ptr = vheap_alloc(entry->hdr, size, alignment);
	}

	sys_mutex_unlock(&vregion_user_lock);

	return ptr;
}

void *vregion_user_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	bool found;
	void *ptr;

	if (!vr || !size)
		return NULL;

	ptr = vregion_user_heap_alloc(vr, size, alignment, &found);
	if (!found)
		return vregion_alloc_align(vr, size, alignment);

	return ptr ? (__sparse_force void *)sys_cache_cached_ptr_get(ptr) : NULL;
}

void *vregion_user_alloc_coherent_align(struct vregion *vr, size_t size, size_t alignment)
{
	bool found;
	void *ptr;

	if (!vr || !size)
		return NULL;

	/*
	 * No cached lines: the range is flushed when the heap is added, and
	 * every cached allocation when it is freed.
	 */
	ptr = vregion_user_heap_alloc(vr, size, alignment, &found);
	if (!found)
		return vregion_alloc_coherent_align(vr, size, alignment);

	return ptr;
}

/* Free ptr to the user-mode heap of vr. Returns false if ptr is not in it. */
static bool vregion_user_heap_free(struct vregion *vr, void *ptr)
{
	struct vregion_user_entry *entry;
	bool freed = false;

	if (!k_is_user_context() || !vregion_user_listed(vr))
		return false;

	if (sys_mutex_lock(&vregion_user_lock, K_FOREVER))
		/* do not pass a heap pointer to the kernel */
		return true;

	entry = vregion_user_find(vr);
	if (entry && vheap_owns(entry->hdr, vheap_uncached(ptr))) {
		vheap_free(entry->hdr, ptr);
		freed = true;
	}

	sys_mutex_unlock(&vregion_user_lock);

	return freed;
}

#if CONFIG_SOF_BOOT_TEST_STANDALONE
void vregion_user_heap_test_get(struct vregion *vr, struct sys_heap **heap,
				struct sys_mutex **lock)
{
	struct vregion_user_entry *entry = vregion_user_find(vr);

	*heap = entry ? &entry->hdr->heap : NULL;
	*lock = &vregion_user_lock;
}
#endif

void vregion_user_free(struct vregion *vr, void *ptr)
{
	if (!vr || !ptr)
		return;

	/* lifetime allocations and the regions without a user-mode heap */
	if (!vregion_user_heap_free(vr, ptr))
		vregion_free(vr, ptr);
}
#endif /* CONFIG_SOF_VREGION_USER_HEAP */

#if CONFIG_SOF_VREGION_OWNER_HEAP
/* In user mode, a thread that is not the LL or IPC user thread: the owner */
static bool vregion_ctx_owner(void)
{
	return k_is_user_context() && !sof_user_thread_is_infra();
}

/*
 * The heap of the owner, set up on its first interim allocation. NULL while
 * the region is in lifetime mode, and for regions without an owner heap.
 */
static struct vregion_user_hdr *vregion_owner_heap(struct mod_alloc_ctx *ctx)
{
	uintptr_t start;
	size_t size;

	if (ctx->uheap)
		return ctx->uheap;

	if (vregion_interim_get(ctx->vreg, &start, &size) < 0)
		return NULL;

	ctx->uheap = vheap_init(start, size);
	if (!ctx->uheap)
		LOG_ERR("error: no owner heap for %p", (void *)ctx->vreg);

	return ctx->uheap;
}

static void *vregion_owner_alloc(struct mod_alloc_ctx *ctx, uint32_t flags, size_t size,
				 size_t alignment)
{
	struct vregion_user_hdr *hdr = vregion_owner_heap(ctx);
	void *ptr;

	/* the lifetime allocator, before the pipeline is complete */
	if (!hdr) {
		if (flags & SOF_MEM_FLAG_COHERENT)
			return vregion_alloc_coherent_align(ctx->vreg, size, alignment);

		return vregion_alloc_align(ctx->vreg, size, alignment);
	}

	ptr = vheap_alloc(hdr, size, alignment);
	if (ptr && !(flags & SOF_MEM_FLAG_COHERENT))
		ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	return ptr;
}

static void vregion_owner_free(struct mod_alloc_ctx *ctx, void *ptr)
{
	struct vregion_user_hdr *hdr = ctx->uheap;

	/* a lifetime free only counts frees, so skip the system call */
	if (hdr && vheap_owns(hdr, vheap_uncached(ptr)))
		vheap_free(hdr, ptr);
}

#if CONFIG_SOF_BOOT_TEST_STANDALONE
struct sys_heap *vregion_owner_heap_test_get(struct mod_alloc_ctx *ctx)
{
	struct vregion_user_hdr *hdr = ctx->uheap;

	return hdr ? &hdr->heap : NULL;
}
#endif
#endif /* CONFIG_SOF_VREGION_OWNER_HEAP */

void *vregion_ctx_alloc(struct mod_alloc_ctx *ctx, uint32_t flags, size_t size,
			size_t alignment)
{
	if (!ctx || !ctx->vreg || !size)
		return NULL;

#if CONFIG_SOF_VREGION_OWNER_HEAP
	if (vregion_ctx_owner())
		return vregion_owner_alloc(ctx, flags, size, alignment);
#endif

	if (flags & SOF_MEM_FLAG_COHERENT)
		return vregion_user_alloc_coherent_align(ctx->vreg, size, alignment);

	return vregion_user_alloc_align(ctx->vreg, size, alignment);
}

void vregion_ctx_free(struct mod_alloc_ctx *ctx, void *ptr)
{
	if (!ctx || !ctx->vreg || !ptr)
		return;

#if CONFIG_SOF_VREGION_OWNER_HEAP
	if (vregion_ctx_owner()) {
		vregion_owner_free(ctx, ptr);
		return;
	}
#endif

	vregion_user_free(ctx->vreg, ptr);
}
