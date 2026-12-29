// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/bitarray.h>

#include <sof/lib/alloc.h>
#include <sof/lib/cache.h>
#include <sof/kernel/userspace_helper.h>

#include <sof/common.h>
#include <sof/schedule/ll_schedule_domain.h>

#include <string.h>

LOG_MODULE_DECLARE(ll_schedule, CONFIG_SOF_LOG_LEVEL);

/*
 * Layout of the LL user memory region, each part page aligned:
 *
 *   | kernel RO area | fast_get area | kernel RW area | DP area | LL user heap |
 *
 * The heap, the kernel RW area and the DP area are mapped read-write into the
 * LL memory domain, the kernel RO area read-only. Kernel code allocates objects that
 * LL user threads must access from the kernel areas, see
 * zephyr_ll_karea_alloc(). The allocator state of those areas is kept in
 * ll_mem_resources, which is kernel-only. The heap allocator runs in user
 * mode, see src/schedule/zephyr_ll_user_heap.c: the kernel initialises the
 * heap at boot and does not parse its metadata after that.
 *
 * The fast_get area holds the fast_get() copies of the LL modules, see
 * zephyr_ll_fg_alloc(). Only its cached alias is mapped into the LL memory
 * domain, read-only, so kernel code can write copies through the uncached
 * alias also in system calls from LL threads.
 *
 * The DP area holds the components of the DP modules, a page each, see
 * zephyr_ll_dp_page_alloc(). A DP module maps its page read-only.
 */
#define LL_REGION_SIZE		CONFIG_SOF_ZEPHYR_SYS_USER_HEAP_SIZE
#define LL_KAREA_RO_SIZE	CONFIG_SOF_ZEPHYR_LL_KAREA_RO_SIZE
#define LL_KAREA_RW_SIZE	CONFIG_SOF_ZEPHYR_LL_KAREA_RW_SIZE
#define LL_FG_SIZE		CONFIG_SOF_ZEPHYR_LL_FG_AREA_SIZE
#ifdef CONFIG_SOF_ZEPHYR_LL_DP_AREA_SIZE
#define LL_DP_SIZE		CONFIG_SOF_ZEPHYR_LL_DP_AREA_SIZE
#else
#define LL_DP_SIZE		0	/* no DP scheduler */
#endif
#define LL_HEAP_SIZE		(LL_REGION_SIZE - LL_KAREA_RO_SIZE - LL_FG_SIZE - \
				 LL_KAREA_RW_SIZE - LL_DP_SIZE)

/* DP area allocation unit: a page, mapped on its own into a DP memory domain */
#define LL_DP_PAGE_SIZE		CONFIG_MM_DRV_PAGE_SIZE
#define LL_DP_PAGES		(LL_DP_SIZE / LL_DP_PAGE_SIZE)

/* fast_get area allocation unit, a multiple of the cache line size */
#define LL_FG_BLOCK_SIZE	256
#define LL_FG_BLOCKS		(LL_FG_SIZE / LL_FG_BLOCK_SIZE)

BUILD_ASSERT(LL_REGION_SIZE % CONFIG_MM_DRV_PAGE_SIZE == 0);
BUILD_ASSERT(LL_KAREA_RO_SIZE % CONFIG_MM_DRV_PAGE_SIZE == 0);
BUILD_ASSERT(LL_KAREA_RW_SIZE % CONFIG_MM_DRV_PAGE_SIZE == 0);
BUILD_ASSERT(LL_FG_SIZE % CONFIG_MM_DRV_PAGE_SIZE == 0);
BUILD_ASSERT(LL_DP_SIZE % CONFIG_MM_DRV_PAGE_SIZE == 0);
BUILD_ASSERT(LL_FG_BLOCK_SIZE % PLATFORM_DCACHE_ALIGN == 0);
BUILD_ASSERT(LL_KAREA_RO_SIZE + LL_FG_SIZE + LL_KAREA_RW_SIZE + LL_DP_SIZE < LL_REGION_SIZE,
	     "kernel areas do not leave room for the LL user heap");
BUILD_ASSERT(!LL_FG_SIZE || IS_ENABLED(CONFIG_CACHE_HAS_MIRRORED_MEMORY_REGIONS),
	     "the kernel writes the fast_get area through the uncached alias");

#if LL_FG_SIZE
/* allocation bitmap of the fast_get area, a bit per block */
SYS_BITARRAY_DEFINE_STATIC(ll_fg_blocks, LL_FG_BLOCKS);
#endif

#if LL_DP_SIZE
/* allocation bitmap of the DP area, a bit per page */
SYS_BITARRAY_DEFINE_STATIC(ll_dp_pages, LL_DP_PAGES);
#endif

/* A kernel-managed area, addresses are the uncached alias */
struct zephyr_ll_karea_state {
	uint8_t *base;
	size_t size;
	size_t used;
};

/**
 * Memory resources for userspace LL scheduler
 *
 * This structure encapsulates the memory management resources required for the
 * low-latency (LL) scheduler in userspace mode. It provides memory isolation
 * and heap management for LL scheduler threads. Only kernel accessible.
 */
struct zephyr_ll_mem_resources {
	struct k_mem_domain mem_domain; /**< Memory domain for LL thread isolation */
	/**
	 * Handle of the LL user heap, only used for its address, see
	 * zephyr_ll_user_heap(). The heap itself is in LL memory.
	 */
	struct k_heap heap;
	struct zephyr_ll_karea_state karea[ZEPHYR_LL_KAREA_COUNT]; /**< Kernel-managed areas */
	uint8_t *fg_base; /**< fast_get area, uncached alias */
	uint8_t *dp_base; /**< DP area, uncached alias */
};

static struct zephyr_ll_mem_resources ll_mem_resources;

static void ll_region_map_cached(uint8_t *start, size_t size, k_mem_partition_attr_t attr)
{
	struct k_mem_partition part;
	int ret;

	part.start = (uintptr_t)sys_cache_cached_ptr_get(start);
	part.size = size;
	part.attr = attr | XTENSA_MMU_CACHED_WB;

	ret = k_mem_domain_add_partition(&ll_mem_resources.mem_domain, &part);
	LOG_DBG("map %p size %#zx (cached), ret %d", (void *)part.start, size, ret);
	if (ret)
		k_panic();
}

static void ll_region_map(uint8_t *start, size_t size, k_mem_partition_attr_t attr)
{
	ll_region_map_cached(start, size, attr);

#ifdef CONFIG_CACHE_HAS_MIRRORED_MEMORY_REGIONS
	struct k_mem_partition part;
	int ret;

	part.start = (uintptr_t)sys_cache_uncached_ptr_get(start);
	part.size = size;
	part.attr = attr;

	ret = k_mem_domain_add_partition(&ll_mem_resources.mem_domain, &part);
	LOG_DBG("map %p size %#zx (uncached), ret %d", (void *)part.start, size, ret);
	if (ret)
		k_panic();
#endif
}

static void ll_region_init(void)
{
	struct zephyr_ll_karea_state *ro = &ll_mem_resources.karea[ZEPHYR_LL_KAREA_RO];
	struct zephyr_ll_karea_state *rw = &ll_mem_resources.karea[ZEPHYR_LL_KAREA_RW];
	uint8_t *mem;

	mem = rballoc_align(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, LL_REGION_SIZE,
			    CONFIG_MM_DRV_PAGE_SIZE);
	if (!mem) {
		LOG_ERR("region alloc fail");
		k_panic();
	}

	ro->base = mem;
	ro->size = LL_KAREA_RO_SIZE;
	ll_mem_resources.fg_base = mem + LL_KAREA_RO_SIZE;
	rw->base = ll_mem_resources.fg_base + LL_FG_SIZE;
	rw->size = LL_KAREA_RW_SIZE;
	ll_mem_resources.dp_base = rw->base + LL_KAREA_RW_SIZE;

	mem = ll_mem_resources.dp_base + LL_DP_SIZE;
	/* the only time the kernel writes the heap metadata */
	zephyr_ll_user_heap_init(mem, LL_HEAP_SIZE);

	if (ro->size)
		ll_region_map(ro->base, ro->size, K_MEM_PARTITION_P_RO_U_RO);

	if (LL_FG_SIZE) {
		void __sparse_cache *fg = sys_cache_cached_ptr_get(ll_mem_resources.fg_base);

		/* no dirty lines may be written back over the copies */
		sys_cache_data_flush_and_invd_range((__sparse_force void *)fg, LL_FG_SIZE);
		ll_region_map_cached(ll_mem_resources.fg_base, LL_FG_SIZE,
				     K_MEM_PARTITION_P_RO_U_RO);
	}

	/* the kernel RW area, the DP area and the heap are adjacent, map them together */
	ll_region_map(rw->base, rw->size + LL_DP_SIZE + LL_HEAP_SIZE, K_MEM_PARTITION_P_RW_U_RW);

	LOG_INF("LL region: RO area %p %#zx, fast_get area %p %#zx, RW area %p %#zx, DP area %p %#zx, heap %p %#zx",
		(void *)ro->base, ro->size, (void *)ll_mem_resources.fg_base,
		(size_t)LL_FG_SIZE, (void *)rw->base, rw->size,
		(void *)ll_mem_resources.dp_base, (size_t)LL_DP_SIZE, (void *)mem,
		(size_t)LL_HEAP_SIZE);
}

/* serialises allocations from the kernel-managed areas */
static struct k_spinlock ll_karea_lock;

void *zephyr_ll_karea_alloc(enum zephyr_ll_karea area, uint32_t flags, size_t bytes,
			    size_t alignment)
{
	struct zephyr_ll_karea_state *ka;
	k_spinlock_key_t key;
	uintptr_t start;
	void *ptr = NULL;

	__ASSERT(!k_is_user_context(), "kernel context only");

	if (area >= ZEPHYR_LL_KAREA_COUNT || !bytes)
		return NULL;

	ka = &ll_mem_resources.karea[area];

	/* never share a cache line between objects with different aliases */
	alignment = MAX(alignment, PLATFORM_DCACHE_ALIGN);
	/* area bases are page aligned, so offsets keep alignments up to a page */
	if (!IS_POWER_OF_TWO(alignment) || alignment > CONFIG_MM_DRV_PAGE_SIZE ||
	    bytes > ka->size)
		return NULL;
	bytes = ROUND_UP(bytes, PLATFORM_DCACHE_ALIGN);

	key = k_spin_lock(&ll_karea_lock);

	/* offsets from the area base, all at most ka->size, cannot overflow */
	start = ROUND_UP(ka->used, alignment);
	if (start <= ka->size && bytes <= ka->size - start) {
		ka->used = start + bytes;
		ptr = ka->base + start;
	}

	k_spin_unlock(&ll_karea_lock, key);

	if (!ptr) {
		LOG_ERR("kernel area %d full: %zu bytes requested, %zu of %zu used",
		       area, bytes, ka->used, ka->size);
		return NULL;
	}

	LOG_DBG("kernel area %d: %zu bytes at %p, %zu of %zu used", area, bytes, ptr,
	       ka->used, ka->size);

	if (!(flags & SOF_MEM_FLAG_COHERENT))
		ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	return ptr;
}

bool zephyr_ll_karea_contains(enum zephyr_ll_karea area, const void *ptr, size_t bytes)
{
	const struct zephyr_ll_karea_state *ka;
	uintptr_t start;

	if (area >= ZEPHYR_LL_KAREA_COUNT)
		return false;

	ka = &ll_mem_resources.karea[area];
	start = (uintptr_t)sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);

	return start >= (uintptr_t)ka->base && bytes <= ka->size &&
	       start - (uintptr_t)ka->base <= ka->size - bytes;
}

bool zephyr_ll_fg_contains(const void *ptr, size_t bytes)
{
	uintptr_t base = (uintptr_t)ll_mem_resources.fg_base;
	uintptr_t start;

	start = (uintptr_t)sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);

	return LL_FG_SIZE && start >= base && bytes <= LL_FG_SIZE &&
	       start - base <= LL_FG_SIZE - bytes;
}

#if LL_FG_SIZE
void *zephyr_ll_fg_alloc(size_t bytes)
{
	size_t offset;
	int ret;

	__ASSERT(!k_is_user_context(), "kernel context only");

	if (!bytes || bytes > LL_FG_SIZE)
		return NULL;

	ret = sys_bitarray_alloc(&ll_fg_blocks, DIV_ROUND_UP(bytes, LL_FG_BLOCK_SIZE), &offset);
	if (ret) {
		LOG_WRN("fast_get area full: %zu bytes requested, %zu of %zu used", bytes,
			zephyr_ll_fg_used(), (size_t)LL_FG_SIZE);
		return NULL;
	}

	return ll_mem_resources.fg_base + offset * LL_FG_BLOCK_SIZE;
}

void zephyr_ll_fg_free(void *ptr, size_t bytes)
{
	uintptr_t start;
	int ret = -EINVAL;

	__ASSERT(!k_is_user_context(), "kernel context only");

	start = (uintptr_t)sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);
	start -= (uintptr_t)ll_mem_resources.fg_base;

	if (bytes && zephyr_ll_fg_contains(ptr, bytes) && !(start % LL_FG_BLOCK_SIZE))
		ret = sys_bitarray_free(&ll_fg_blocks, DIV_ROUND_UP(bytes, LL_FG_BLOCK_SIZE),
					start / LL_FG_BLOCK_SIZE);
	if (ret)
		LOG_ERR("bad fast_get area free of %zu bytes at %p: %d", bytes, ptr, ret);
}

size_t zephyr_ll_fg_used(void)
{
	uint32_t count = 0;

	sys_bitarray_popcount_region(&ll_fg_blocks, LL_FG_BLOCKS, 0, &count);

	return (size_t)count * LL_FG_BLOCK_SIZE;
}
#else
void *zephyr_ll_fg_alloc(size_t bytes)
{
	return NULL;
}

void zephyr_ll_fg_free(void *ptr, size_t bytes)
{
}

size_t zephyr_ll_fg_used(void)
{
	return 0;
}
#endif

bool zephyr_ll_dp_page_contains(const void *ptr)
{
	uintptr_t start;

	start = (uintptr_t)sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);
	start -= (uintptr_t)ll_mem_resources.dp_base;

	/* offsets below the base wrap around and fail the size check */
	return LL_DP_SIZE && start < LL_DP_SIZE;
}

#if LL_DP_SIZE
void *zephyr_ll_dp_page_alloc(void)
{
	size_t offset;
	uint8_t *page;

	__ASSERT(!k_is_user_context(), "kernel context only");

	if (sys_bitarray_alloc(&ll_dp_pages, 1, &offset)) {
		LOG_ERR("DP area full: %u pages", (unsigned int)LL_DP_PAGES);
		return NULL;
	}

	page = ll_mem_resources.dp_base + offset * LL_DP_PAGE_SIZE;
	memset(page, 0, LL_DP_PAGE_SIZE);

	return page;
}

void zephyr_ll_dp_page_free(void *ptr)
{
	uintptr_t start;
	int ret = -EINVAL;

	__ASSERT(!k_is_user_context(), "kernel context only");

	if (!ptr)
		return;

	start = (uintptr_t)sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ptr);
	start -= (uintptr_t)ll_mem_resources.dp_base;

	/* offsets below the base wrap around and fail the size check */
	if (start < LL_DP_SIZE && !(start % LL_DP_PAGE_SIZE))
		ret = sys_bitarray_free(&ll_dp_pages, 1, start / LL_DP_PAGE_SIZE);
	if (ret)
		LOG_ERR("bad DP area free at %p: %d", ptr, ret);
}
#else
void *zephyr_ll_dp_page_alloc(void)
{
	return NULL;
}

void zephyr_ll_dp_page_free(void *ptr)
{
}
#endif

size_t zephyr_ll_dp_page_size(void)
{
	return LL_DP_SIZE ? LL_DP_PAGE_SIZE : 0;
}

void zephyr_ll_user_resources_init(void)
{
	int ret;

	k_mem_domain_init(&ll_mem_resources.mem_domain, 0, NULL);

	ll_region_init();

	/* attach common partition to LL domain */
	user_memory_attach_common_partition(zephyr_ll_mem_domain());

	ret = user_memory_attach_system_user_partition(zephyr_ll_mem_domain());
	if (ret)
		k_panic();
}

size_t zephyr_ll_user_heap_size(void)
{
	return LL_HEAP_SIZE;
}

/**
 * Returns heap object to use in user-space LL code.
 *
 * Can be called from both kernel and user-space. The returned object is a
 * kernel-only handle that is never initialised as a heap: its address,
 * a link-time constant, selects the LL user heap in sof_heap_alloc() and
 * sof_heap_free(), which then call zephyr_ll_user_heap_alloc() and
 * zephyr_ll_user_heap_free().
 *
 * Do not cache the pointer in user-writable memory for kernel use: kernel
 * code must call this function, so it never trusts a stored copy.
 *
 * @return heap pointer that can be passed to sof_heap_alloc()
 */
struct k_heap *zephyr_ll_user_heap(void)
{
	return &ll_mem_resources.heap;
}

/**
 * Returns pointer to LL user-space memory domain.
 *
 * Available only in kernel mode.
 *
 * @return pointer to memory domain
 */
struct k_mem_domain *zephyr_ll_mem_domain(void)
{
	return &ll_mem_resources.mem_domain;
}
