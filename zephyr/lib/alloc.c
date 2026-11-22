// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2022 Intel Corporation. All rights reserved.
 *
 */

#include <sof/init.h>
#include <rtos/alloc.h>
#include <sof/kernel/rtos/idc.h>
#include <rtos/interrupt.h>
#include <sof/kernel/drivers/interrupt-map.h>
#include <sof/schedule/schedule.h>
#include <sof/lib/memory.h>
#include <sof/lib/notifier.h>
#include <sof/lib/pm_runtime.h>
#include <sof/kernel/platform.h>
#include <sof/audio/pipeline.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/schedule/ll_schedule_domain.h> /* for zephyr_ll_user_heap() */
#include <sof/trace/trace.h>
#include <rtos/symbol.h>
#include <rtos/wait.h>

#define SHARED_BUFFER_HEAP_MEM_SIZE	0

#if CONFIG_L3_HEAP
#include <rimage/sof/user/manifest.h>
#if CONFIG_MMU
#include <kernel_arch_interface.h>
#endif
#endif

#if CONFIG_VIRTUAL_HEAP
#include <sof/kernel/lib/regions_mm.h>
#include <zephyr/drivers/mm/mm_drv_intel_adsp_mtl_tlb.h>

struct vmh_heap;
struct vmh_heap *virtual_buffers_heap;
#endif /* CONFIG_VIRTUAL_HEAP */

#if CONFIG_SOF_VREGIONS
#include <sof/kernel/lib/vpage.h>
#include <sof/lib/cold.h>
#endif


/* Zephyr includes */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/policy.h>
#include <zephyr/version.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/cache.h>

#if CONFIG_SYS_HEAP_RUNTIME_STATS && CONFIG_IPC_MAJOR_4
#include <zephyr/sys/sys_heap.h>
#endif

LOG_MODULE_REGISTER(mem_allocator, CONFIG_SOF_LOG_LEVEL);

extern struct tr_ctx zephyr_tr;

/*
 * Memory - Create Zephyr HEAP for SOF.
 *
 * Currently functional but some items still WIP.
 */

#ifndef HEAP_RUNTIME_SIZE
#define HEAP_RUNTIME_SIZE	0
#endif

/* system size not declared on some platforms */
#ifndef HEAP_SYSTEM_SIZE
#define HEAP_SYSTEM_SIZE	0
#endif

/* The Zephyr heap */

#if defined(CONFIG_IMX) || defined(CONFIG_AMD)

#ifdef CONFIG_XTENSA
#define HEAPMEM_SIZE		(HEAP_SYSTEM_SIZE + HEAP_RUNTIME_SIZE + HEAP_BUFFER_SIZE)

/*
 * Include heapmem variable in .heap_mem section, otherwise the HEAPMEM_SIZE is
 * duplicated in two sections and the sdram0 region overflows.
 */
__section(".heap_mem") static uint8_t __aligned(64) heapmem[HEAPMEM_SIZE];

#else

/* for ARM64 the heap is placed inside the .bss section.
 *
 * This is because we want to avoid introducing new sections in
 * the arm64 linker script. Also, is there really a need to place
 * it inside a special section?
 *
 * i.MX93 is the only ARM64-based platform so defining the heap this way
 * for all ARM64-based platforms should be safe.
 */
static uint8_t __aligned(PLATFORM_DCACHE_ALIGN) heapmem[HEAPMEM_SIZE];
#endif /* CONFIG_XTENSA */

#elif CONFIG_ACE

/*
 * System heap definition for ACE is defined below.
 * It needs to be explicitly packed into dedicated section
 * to allow memory management driver to control unused
 * memory pages.
 */
#if CONFIG_USERSPACE
#undef SHARED_BUFFER_HEAP_MEM_SIZE
#define SHARED_BUFFER_HEAP_MEM_SIZE	ROUND_UP(CONFIG_SOF_ZEPHYR_SHARED_BUFFER_HEAP_SIZE, \
						 HOST_PAGE_SIZE)
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
__section(".shared_heap_mem")
static uint8_t __aligned(HOST_PAGE_SIZE) shared_heapmem[SHARED_BUFFER_HEAP_MEM_SIZE];
#endif
#endif /* CONFIG_USERSPACE */
__section(".heap_mem")
static uint8_t __aligned(HOST_PAGE_SIZE) heapmem[HEAPMEM_SIZE - SHARED_BUFFER_HEAP_MEM_SIZE];

#elif defined(CONFIG_ARCH_POSIX)

/* Zephyr native_posix links as a host binary and lacks the automated heap markers */
#define HEAPMEM_SIZE (256 * 1024)
char __aligned(8) heapmem[HEAPMEM_SIZE];

#elif defined(CONFIG_SOC_FAMILY_MTK)

extern char _mtk_adsp_sram_end;
#if defined(CONFIG_SOC_MT8365)
#define SRAM_START DT_REG_ADDR(DT_NODELABEL(sram1))
#define SRAM_SIZE  DT_REG_SIZE(DT_NODELABEL(sram1))
#define heapmem ((uint8_t *)SRAM_START)
#else
#define SRAM_START DT_REG_ADDR(DT_NODELABEL(sram0))
#define SRAM_SIZE  DT_REG_SIZE(DT_NODELABEL(sram0))
#define heapmem ((uint8_t *)ALIGN_UP((uintptr_t)&_mtk_adsp_sram_end, PLATFORM_DCACHE_ALIGN))
#endif /* CONFIG_SOC_MT8365 */

#define SRAM_END   (SRAM_START + SRAM_SIZE)

/* Heap size is limited to 0x7fffU chunk units when CONFIG_SYS_HEAP_SMALL_ONLY is set */
#if defined(CONFIG_SYS_HEAP_SMALL_ONLY)
#define HEAPMEM_SIZE MIN(((uint8_t *)SRAM_END - heapmem), 0x7fff * 8)
#else
#define HEAPMEM_SIZE ((uint8_t *)SRAM_END - heapmem)
#endif /* CONFIG_SYS_HEAP_SMALL_ONLY */

#else

extern char _end[], _heap_sentry[];
#define heapmem ((uint8_t *)ALIGN_UP((uintptr_t)_end, PLATFORM_DCACHE_ALIGN))
#define HEAPMEM_SIZE ((uint8_t *)_heap_sentry - heapmem)

#endif

static struct k_heap sof_heap;

#if !defined(CONFIG_SOF_NATIVE_SIM_HOST_HEAP) && defined(CONFIG_SOF_TELEMETRY_MEMORY)
#define TEL_HEAP_SYS_IDX	0
#define TEL_HEAP_SHARED_IDX	1
#define TEL_HEAP_LL_USER_IDX	2
#define TEL_HEAP_L3_IMR_IDX	3
#define TEL_HEAP_OTHER_IDX	4

static uint16_t heap_fail_counts[SOF_TEL_MAX_HEAPS];

void telemetry_notify_mem_alloc_fail(uint16_t heap_type)
{
	switch (heap_type) {
	case SOF_TEL_HEAP_SYS:
		heap_fail_counts[TEL_HEAP_SYS_IDX]++;
		break;
	case SOF_TEL_HEAP_SHARED:
		heap_fail_counts[TEL_HEAP_SHARED_IDX]++;
		break;
	case SOF_TEL_HEAP_LL_USER:
		heap_fail_counts[TEL_HEAP_LL_USER_IDX]++;
		break;
	case SOF_TEL_HEAP_L3_IMR:
		heap_fail_counts[TEL_HEAP_L3_IMR_IDX]++;
		break;
	default:
		heap_fail_counts[TEL_HEAP_OTHER_IDX]++;
		break;
	}
}
#endif

#if !defined(CONFIG_SOF_NATIVE_SIM_HOST_HEAP)
/**
 * Checks whether pointer is from a given heap memory.
 * @param heap Pointer to a heap.
 * @param ptr Pointer to memory being checked.
 * @return True if pointer falls into heap memory region, false otherwise.
 */
static bool is_heap_pointer(const struct k_heap *heap, void *ptr)
{
	uintptr_t heap_start =
		POINTER_TO_UINT(sys_cache_cached_ptr_get(heap->heap.init_mem));
	uintptr_t heap_end = heap_start + heap->heap.init_bytes;

	if (!sys_cache_is_ptr_cached(ptr))
		ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	return ((POINTER_TO_UINT(ptr) >= heap_start) &&
		(POINTER_TO_UINT(ptr) < heap_end));
}
#endif

#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
static struct k_heap shared_buffer_heap;

/**
 * Returns the start of HPSRAM Shared memory heap.
 * @return Pointer to the HPSRAM Shared memory location which can be used
 * for HPSRAM Shared heap.
 */
uintptr_t get_shared_buffer_heap_start(void)
{
	return ROUND_UP(POINTER_TO_UINT(shared_heapmem), HOST_PAGE_SIZE);
}

/**
 * Returns the size of HPSRAM Shared memory heap.
 * @return Size of the HPSRAM Shared memory region which can be used for HPSRAM Shared heap.
 */
size_t get_shared_buffer_heap_size(void)
{
	return ROUND_DOWN(SHARED_BUFFER_HEAP_MEM_SIZE, HOST_PAGE_SIZE);
}
#endif /* CONFIG_SOF_USERSPACE_USE_SHARED_HEAP */

#if CONFIG_L3_HEAP
static struct k_heap l3_heap;
static struct k_heap l3_heap_copy __imrdata;

/**
 * Calculates the start of L3 memory heap.
 * @return Pointer to the L3 memory location which can be used for L3 heap.
 *
 * The firmware image stays in IMR after boot and is copied to SRAM again
 * from there when the DSP is resumed from IMR. The heap must not overlap
 * with the image, so start the heap after the end of the image, which is
 * calculated from the preload page count in the firmware manifest.
 */
static uintptr_t calc_l3_heap_start(void)
{
	const struct sof_man_fw_desc *desc =
		sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)
					   IMR_BOOT_LDR_MANIFEST_BASE);
	uintptr_t image_end;

	image_end = IMR_BOOT_LDR_MANIFEST_BASE +
		desc->header.preload_page_count * HOST_PAGE_SIZE;

	return ROUND_UP(image_end, L3_MEM_PAGE_SIZE);
}

/**
 * Calculates the size of L3 memory heap.
 * @param start Start of L3 heap, see calc_l3_heap_start().
 * @return Size of the L3 memory region which can be used for L3 heap.
 */
static size_t calc_l3_heap_size(uintptr_t start)
{
	uintptr_t imr_end = L3_MEM_BASE_ADDR + ace_imr_get_mem_size();

	if (start >= imr_end)
		return 0;

	return ROUND_DOWN(imr_end - start, L3_MEM_PAGE_SIZE);
}

void l3_heap_save(void)
{
	l3_heap_copy = l3_heap;
	LOG_DBG("L3 heap copy: %p", (void *)l3_heap_copy.heap.heap);
	sys_cache_data_flush_range(&l3_heap_copy, sizeof(l3_heap_copy));
	sys_cache_data_flush_range(l3_heap.heap.init_mem, l3_heap.heap.init_bytes);
}

static void *l3_heap_alloc_aligned(struct k_heap *h, size_t min_align, size_t bytes)
{
	k_spinlock_key_t key;
	void *ret;
#if CONFIG_SYS_HEAP_RUNTIME_STATS && CONFIG_IPC_MAJOR_4
	struct sys_memory_stats stats;
#endif
	if (!cpu_is_primary(arch_proc_id())) {
		tr_err(&zephyr_tr, "L3_HEAP available only for primary core!");
		telemetry_notify_mem_alloc_fail(SOF_TEL_HEAP_L3_IMR);
		return NULL;
	}

	/* not initialized, e.g. if no IMR space left after the image */
	if (!h->heap.heap) {
		telemetry_notify_mem_alloc_fail(SOF_TEL_HEAP_L3_IMR);
		return NULL;
	}

	key = k_spin_lock(&h->lock);
	ret = sys_heap_aligned_alloc(&h->heap, min_align, bytes);
	k_spin_unlock(&h->lock, key);

	if (!ret)
		telemetry_notify_mem_alloc_fail(SOF_TEL_HEAP_L3_IMR);

#if CONFIG_SYS_HEAP_RUNTIME_STATS && CONFIG_IPC_MAJOR_4
	sys_heap_runtime_stats_get(&h->heap, &stats);
	tr_dbg(&zephyr_tr, "heap allocated: %u free: %u max allocated: %u",
		stats.allocated_bytes, stats.free_bytes, stats.max_allocated_bytes);
#endif

	return ret;
}

static void l3_heap_free(struct k_heap *h, void *mem)
{
	if (!cpu_is_primary(arch_proc_id())) {
		tr_err(&zephyr_tr, "L3_HEAP available only for primary core!");
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&h->lock);

	sys_heap_free(&h->heap, mem);
	k_spin_unlock(&h->lock, key);
}

#endif

#if CONFIG_VIRTUAL_HEAP
static void *virtual_heap_alloc(struct vmh_heap *heap, uint32_t flags, size_t bytes,
				uint32_t align)
{
	void *mem = vmh_alloc(heap, bytes);

	if (!mem) {
#ifdef CONFIG_SYS_MEM_BLOCKS_RUNTIME_STATS
		vmh_log_stats(heap);
#endif
		return NULL;
	}

	__ASSERT_NO_MSG(align == 0 || IS_ALIGNED(mem, align));

	if (flags & SOF_MEM_FLAG_COHERENT)
		mem = sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)mem);

#ifdef CONFIG_SYS_MEM_BLOCKS_RUNTIME_STATS
	vmh_log_alloc_stats(heap);
#endif

	return mem;
}

/**
 * Checks whether pointer is from virtual memory range.
 * @param ptr Pointer to memory being checked.
 * @return True if pointer falls into virtual memory region, false otherwise.
 */
static bool is_virtual_heap_pointer(void *ptr)
{
	uintptr_t virtual_heap_start =
		POINTER_TO_UINT(adsp_mm_get_unused_l2_start_aligned());
	uintptr_t virtual_heap_end = virtual_heap_start +
		CONFIG_SOF_ZEPHYR_VIRTUAL_HEAP_REGION_SIZE;

	if (!sys_cache_is_ptr_cached(ptr))
		ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	return ((POINTER_TO_UINT(ptr) >= virtual_heap_start) &&
		(POINTER_TO_UINT(ptr) < virtual_heap_end));
}

static void virtual_heap_free(void *ptr)
{
	int ret;

	ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	ret = vmh_free(virtual_buffers_heap, ptr);
	if (ret) {
		tr_err(&zephyr_tr, "Unable to free %p! %d", ptr, ret);
		k_panic();
	}
}

static const struct vmh_heap_config static_hp_buffers = {
	{
		{ 128, 32},
		{ 512, 8},
		{ 1024, 44},
		{ 2048, 8},
		{ 4096, 11},
		{ 8192, 10},
#if CONFIG_VIRTUAL_HEAP_EXTENDED
		{ 32768, 8},
#endif
		{ 65536, 3},
		{ 131072, 1},
		{ 524288, 1} /* buffer for kpb */
	},
};

static int virtual_heap_init(void)
{
	int ret;

	if (virtual_buffers_heap)
		return -EEXIST;

	/* add a virtual memory region */
	ret = adsp_add_virtual_memory_region(adsp_mm_get_unused_l2_start_aligned(),
					     CONFIG_SOF_ZEPHYR_VIRTUAL_HEAP_REGION_SIZE,
					     VIRTUAL_REGION_SHARED_HEAP_ATTR);
	if (ret)
		return ret;

	virtual_buffers_heap = vmh_init_heap(&static_hp_buffers, false);
	if (!virtual_buffers_heap) {
		tr_err(&zephyr_tr, "Unable to init virtual heap");
		return -ENOMEM;
	}

	return 0;
}

SYS_INIT(virtual_heap_init, POST_KERNEL, 1);

#endif /* CONFIG_VIRTUAL_HEAP */

#if CONFIG_SOF_VREGIONS
/*
 * Back a system heap allocation that did not fit with whole vpages. This
 * takes the place of the virtual heap fallback for allocations that are
 * not in a pipeline vregion, e.g. the KPB history buffer.
 */
static void *vpage_heap_alloc(uint32_t flags, size_t bytes, uint32_t align)
{
	void *mem;

	/* vpages are only page aligned, and are cold code for the LL thread */
	if (align > CONFIG_MM_DRV_PAGE_SIZE || ll_sch_is_current())
		return NULL;

	mem = vpage_alloc(DIV_ROUND_UP(bytes, CONFIG_MM_DRV_PAGE_SIZE));
	if (!mem)
		return NULL;

	tr_warn(&zephyr_tr, "system heap allocation of %zu bytes backed by vpages", bytes);

	if (flags & SOF_MEM_FLAG_COHERENT)
		mem = sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)mem);

	return mem;
}

static void vpage_heap_free(void *ptr)
{
	if (sys_cache_is_ptr_uncached(ptr))
		ptr = (__sparse_force void *)sys_cache_cached_ptr_get(ptr);

	vpage_free(ptr);
}
#endif /* CONFIG_SOF_VREGIONS */

#if CONFIG_SOF_FULL_ZEPHYR_APPLICATION
/* unit-test builds get a static inline NULL stub from rtos/alloc.h */
struct k_heap *sof_sys_heap_get(void)
{
	return &sof_heap;
}
#endif

struct k_heap *sof_sys_user_heap_get(void)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	return zephyr_ll_user_heap();
#else
	/* let sof_heap_alloc() pick */
	return NULL;
#endif
}

#if !defined(CONFIG_SOF_NATIVE_SIM_HOST_HEAP)
static void *heap_alloc_aligned(struct k_heap *h, size_t min_align, size_t bytes)
{
	k_spinlock_key_t key;
	void *ret;
#if CONFIG_SYS_HEAP_RUNTIME_STATS && CONFIG_IPC_MAJOR_4
	struct sys_memory_stats stats;
#endif

	/*
	 * Zephyr sys_heap stores metadata at start of each
	 * heap allocation. To ensure no allocated cached buffer
	 * overlaps the same cacheline with the metadata chunk,
	 * align both allocation start and size of allocation
	 * to cacheline. As cached and non-cached allocations are
	 * mixed, same rules need to be followed for both type of
	 * allocations.
	 */
#ifdef CONFIG_SOF_ZEPHYR_HEAP_CACHED
	min_align = MAX(PLATFORM_DCACHE_ALIGN, min_align);
	bytes = ALIGN_UP(bytes, PLATFORM_DCACHE_ALIGN);
#endif

	key = k_spin_lock(&h->lock);
	ret = sys_heap_aligned_alloc(&h->heap, min_align, bytes);
	k_spin_unlock(&h->lock, key);

#ifdef CONFIG_SOF_TELEMETRY_MEMORY
	if (!ret) {
		if (h == &sof_heap)
			heap_fail_counts[TEL_HEAP_SYS_IDX]++;
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
		else if (h == &shared_buffer_heap)
			heap_fail_counts[TEL_HEAP_SHARED_IDX]++;
#endif
		else
			heap_fail_counts[TEL_HEAP_OTHER_IDX]++;
	}
#endif

#if CONFIG_SYS_HEAP_RUNTIME_STATS && CONFIG_IPC_MAJOR_4
	sys_heap_runtime_stats_get(&h->heap, &stats);
	tr_dbg(&zephyr_tr, "heap allocated: %u free: %u max allocated: %u",
		stats.allocated_bytes, stats.free_bytes, stats.max_allocated_bytes);
#endif

	return ret;
}

static void __sparse_cache *heap_alloc_aligned_cached(struct k_heap *h,
						      size_t min_align, size_t bytes)
{
	void __sparse_cache *ptr;

	ptr = (__sparse_force void __sparse_cache *)heap_alloc_aligned(h, min_align, bytes);

#ifdef CONFIG_SOF_ZEPHYR_HEAP_CACHED
	if (ptr)
		ptr = sys_cache_cached_ptr_get((__sparse_force void *)ptr);
#endif

	return ptr;
}

static void heap_free(struct k_heap *h, void *mem)
{
	k_spinlock_key_t key = k_spin_lock(&h->lock);
#ifdef CONFIG_SOF_ZEPHYR_HEAP_CACHED
	void *mem_uncached;

	if (sys_cache_is_ptr_cached(mem)) {
		mem_uncached = sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)mem);
		sys_cache_data_flush_and_invd_range(mem,
				sys_heap_usable_size(&h->heap, mem_uncached));

		mem = mem_uncached;
	}
#endif

	sys_heap_free(&h->heap, mem);

	k_spin_unlock(&h->lock, key);
}
#endif


#if defined(CONFIG_SOF_NATIVE_SIM_HOST_HEAP)
#include <nsi_host_trampolines.h>
#include <string.h>

void *rmalloc_align(uint32_t flags, size_t bytes, uint32_t alignment)
{
	void *ptr;
	void *raw;

	if (bytes > 16 * 1024 * 1024) {
		tr_err(&zephyr_tr, "rmalloc_align: requested %zu bytes exceeds 16MB limit", bytes);
		return NULL;
	}

	if (alignment < sizeof(void *))
		alignment = sizeof(void *);

	/* the mask-based round-up below is only valid for a power-of-two
	 * alignment, so round any other value up to the next power of two
	 */
	if (alignment & (alignment - 1)) {
		size_t pot = sizeof(void *);

		while (pot < alignment)
			pot <<= 1;
		alignment = pot;
	}

	/* bytes is capped at 16MB above and this is a 64-bit host build, so
	 * the sum below cannot overflow size_t
	 */
	raw = nsi_host_malloc(bytes + alignment + sizeof(void *));
	if (!raw)
		return NULL;

	ptr = (void *)(((uintptr_t)raw + sizeof(void *) + alignment - 1) & ~(alignment - 1));
	((void **)ptr)[-1] = raw;

	return ptr;
}

void *rmalloc(uint32_t flags, size_t bytes)
{
	return rmalloc_align(flags, bytes, 0);
}

void *rbrealloc_align(void *ptr, uint32_t flags, size_t bytes,
		      size_t old_bytes, uint32_t alignment)
{
	void *new_ptr;

	if (!ptr)
		return rmalloc_align(flags, bytes, alignment);

	if (!bytes) {
		void *raw = ((void **)ptr)[-1];

		nsi_host_free(raw);
		return NULL;
	}

	new_ptr = rmalloc_align(flags, bytes, alignment);
	if (!new_ptr)
		return NULL;

	if (!(flags & SOF_MEM_FLAG_NO_COPY))
		memcpy_s(new_ptr, bytes, ptr, MIN(bytes, old_bytes));

	void *raw_old = ((void **)ptr)[-1];

	nsi_host_free(raw_old);

	return new_ptr;
}

void *rzalloc(uint32_t flags, size_t bytes)
{
	void *ptr = rmalloc_align(flags, bytes, 0);

	if (ptr)
		memset(ptr, 0, bytes);
	return ptr;
}

void *rballoc_align(uint32_t flags, size_t bytes, uint32_t align)
{
	return rmalloc_align(flags, bytes, align);
}

void rfree(void *ptr)
{
	if (!ptr)
		return;

	void *raw = ((void **)ptr)[-1];

	nsi_host_free(raw);
}

void *z_impl_sof_heap_alloc(struct k_heap *heap, uint32_t flags, size_t bytes,
			    size_t alignment)
{
	return rmalloc_align(flags, bytes, alignment);
}

void z_impl_sof_heap_free(struct k_heap *heap, void *addr)
{
	rfree(addr);
}

void *sof_heap_alloc(struct k_heap *heap, uint32_t flags, size_t bytes,
		     size_t alignment)
{
	return z_impl_sof_heap_alloc(heap, flags, bytes, alignment);
}

void sof_heap_free(struct k_heap *heap, void *addr)
{
	z_impl_sof_heap_free(heap, addr);
}

#else

void *rmalloc_align(uint32_t flags, size_t bytes, uint32_t alignment)
{
	void *ptr;
	struct k_heap *heap;

	/* choose a heap */
	if (flags & SOF_MEM_FLAG_L3) {
#if CONFIG_L3_HEAP
		heap = &l3_heap;
		/* Uncached L3_HEAP should not be used */
		if (flags & SOF_MEM_FLAG_COHERENT) {
			tr_err(&zephyr_tr, "L3_HEAP available for cached addresses only!");
			return NULL;
		}
		ptr = (__sparse_force void *)l3_heap_alloc_aligned(heap, alignment, bytes);

		return ptr;
#else
		k_panic();
#endif
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	} else if (flags & SOF_MEM_FLAG_USER_SHARED_BUFFER) {
		heap = &shared_buffer_heap;
#endif
	} else {
		heap = &sof_heap;
	}

	if (!(flags & SOF_MEM_FLAG_COHERENT)) {
		ptr = (__sparse_force void *)heap_alloc_aligned_cached(heap, alignment, bytes);
	} else {
		ptr = heap_alloc_aligned(heap, alignment, bytes);
	}

#if CONFIG_VIRTUAL_HEAP
	if (!ptr && heap == &sof_heap && virtual_buffers_heap) {
		tr_warn(&zephyr_tr, "system heap allocation of %zu failed, trying VMH", bytes);
		ptr = virtual_heap_alloc(virtual_buffers_heap, flags, bytes, alignment);
	}
#endif
#if CONFIG_SOF_VREGIONS
	if (!ptr && heap == &sof_heap)
		ptr = vpage_heap_alloc(flags, bytes, alignment);
#endif

	return ptr;
}
EXPORT_SYMBOL(rmalloc_align);

void *rmalloc(uint32_t flags, size_t bytes)
{
	return rmalloc_align(flags, bytes, 0);
}
EXPORT_SYMBOL(rmalloc);

void *rbrealloc_align(void *ptr, uint32_t flags, size_t bytes,
		      size_t old_bytes, uint32_t alignment)
{
	void *new_ptr;

	if (!ptr) {
		return rballoc_align(flags, bytes, alignment);
	}

	/* Original version returns NULL without freeing this memory */
	if (!bytes) {
		/* TODO: Should we call rfree(ptr); */
		tr_err(&zephyr_tr, "realloc failed for 0 bytes");
		return NULL;
	}

	new_ptr = rballoc_align(flags, bytes, alignment);
	if (!new_ptr)
		return NULL;

	if (!(flags & SOF_MEM_FLAG_NO_COPY))
		memcpy_s(new_ptr, bytes, ptr, MIN(bytes, old_bytes));

	rfree(ptr);

	tr_dbg(&zephyr_tr, "rbealloc: new ptr %p", new_ptr);

	return new_ptr;
}

/**
 * Similar to rmalloc(), guarantees that returned block is zeroed.
 */
void *rzalloc(uint32_t flags, size_t bytes)
{
	void *ptr = rmalloc(flags, bytes);

	if (ptr)
		memset(ptr, 0, bytes);

	return ptr;
}
EXPORT_SYMBOL(rzalloc);

/**
 * Allocates memory block.
 * @param flags see SOF_MEM_FLAG_...
 * @param bytes Size in bytes.
 * @param align Alignment in bytes.
 * @return Pointer to the allocated memory or NULL if failed.
 */
void *rballoc_align(uint32_t flags, size_t bytes, uint32_t align)
{
	struct k_heap *heap;
	void *ptr;

	/* choose a heap */
	if (flags & SOF_MEM_FLAG_L3) {
#if CONFIG_L3_HEAP
		heap = &l3_heap;
		return (__sparse_force void *)l3_heap_alloc_aligned(heap, align, bytes);
#else
		tr_err(&zephyr_tr, "L3_HEAP not available.");
		return NULL;
#endif
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	} else if (flags & SOF_MEM_FLAG_USER_SHARED_BUFFER) {
		heap = &shared_buffer_heap;
#endif /* CONFIG_USERSPACE */
	} else {
#if CONFIG_VIRTUAL_HEAP
		/* Use virtual heap if it is available */
		if (virtual_buffers_heap)
			return virtual_heap_alloc(virtual_buffers_heap, flags, bytes, align);
#endif /* CONFIG_VIRTUAL_HEAP */

		heap = &sof_heap;
	}

	if (flags & SOF_MEM_FLAG_COHERENT)
		ptr = heap_alloc_aligned(heap, align, bytes);
	else
		ptr = (__sparse_force void *)heap_alloc_aligned_cached(heap, align, bytes);

#if CONFIG_SOF_VREGIONS
	if (!ptr && heap == &sof_heap)
		ptr = vpage_heap_alloc(flags, bytes, align);
#endif

	return ptr;
}
EXPORT_SYMBOL(rballoc_align);

/*
 * Free's memory allocated by above alloc calls.
 */
void rfree(void *ptr)
{
	if (!ptr)
		return;

#if CONFIG_L3_HEAP
	if (is_heap_pointer(&l3_heap, ptr)) {
		l3_heap_free(&l3_heap, ptr);
		return;
	}
#endif

#if CONFIG_VIRTUAL_HEAP
	if (is_virtual_heap_pointer(ptr)) {
		virtual_heap_free(ptr);
		return;
	}
#endif

#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	if (is_heap_pointer(&shared_buffer_heap, ptr)) {
		heap_free(&shared_buffer_heap, ptr);
		return;
	}
#endif

#if CONFIG_SOF_VREGIONS
	if (vpage_is_ptr(ptr)) {
		vpage_heap_free(ptr);
		return;
	}
#endif

	heap_free(&sof_heap, ptr);
}
EXPORT_SYMBOL(rfree);

/*
 * To match the fall-back SOF main heap all private heaps should also be in the
 * uncached address range.
 */
#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * The LL user heap metadata is in memory that user threads can write, so
 * kernel code, including system calls made by user threads, must not run its
 * allocator. Only LL and IPC user threads allocate from it, in user mode.
 */
static void ll_heap_kernel_refuse(const char *op, const void *ptr, size_t bytes,
				  const void *caller)
{
	struct k_thread *thread = k_current_get();

	tr_err(&zephyr_tr, "LL user heap %s in kernel mode refused, thread %s: %p %zu bytes, caller %p",
	       op, k_thread_name_get(thread) ? k_thread_name_get(thread) : "?", ptr, bytes,
	       caller);
}
#endif

void *z_impl_sof_heap_alloc(struct k_heap *heap, uint32_t flags, size_t bytes,
			    size_t alignment)
{
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	/*
	 * FLAG_USER_SHARED_BUFFER maps to a specific heap, so
	 * the passed 'heap' can be ignored
	 */
	if (flags & SOF_MEM_FLAG_USER_SHARED_BUFFER)
		return rballoc_align(flags, bytes, alignment);
#endif

	if (!heap) {
		/*
		 * Ensure virtual heap is utilized for large buffers
		 * if no heap is explicitly passed. rballoc_align()
		 * has this logic.
		 */
		if (flags & SOF_MEM_FLAG_LARGE_BUFFER)
			return rballoc_align(flags, bytes, alignment);

		heap = &sof_heap;
	}

#ifdef CONFIG_SOF_USERSPACE_LL
	if (heap == zephyr_ll_user_heap()) {
		ll_heap_kernel_refuse("alloc", NULL, bytes, __builtin_return_address(0));
		return NULL;
	}
#endif

	void *ptr;

	if (flags & SOF_MEM_FLAG_COHERENT)
		ptr = heap_alloc_aligned(heap, alignment, bytes);
	else
		ptr = (__sparse_force void *)heap_alloc_aligned_cached(heap, alignment, bytes);

#if CONFIG_VIRTUAL_HEAP
	if (!ptr && heap == &sof_heap && virtual_buffers_heap) {
		tr_warn(&zephyr_tr, "system heap allocation of %zu failed, trying VMH", bytes);
		ptr = virtual_heap_alloc(virtual_buffers_heap, flags, bytes, alignment);
	}
#endif
#if CONFIG_SOF_VREGIONS
	if (!ptr && heap == &sof_heap)
		ptr = vpage_heap_alloc(flags, bytes, alignment);
#endif

	return ptr;
}

void z_impl_sof_heap_free(struct k_heap *heap, void *addr)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	/*
	 * The kernel-managed LL areas are inside a kernel heap block and are
	 * never freed: passing such memory to rfree() would corrupt the
	 * kernel heap.
	 */
	if (addr && (zephyr_ll_karea_contains(ZEPHYR_LL_KAREA_RW, addr, 1) ||
		     zephyr_ll_karea_contains(ZEPHYR_LL_KAREA_RO, addr, 1))) {
		tr_err(&zephyr_tr, "%p is in a kernel LL area, not freed", addr);
		return;
	}

	if (heap == zephyr_ll_user_heap()) {
		/* leaks the memory, but leaves the kernel heap intact */
		if (addr)
			ll_heap_kernel_refuse("free", addr, 0, __builtin_return_address(0));
		return;
	}
#endif

	if (heap && addr && is_heap_pointer(heap, addr))
		heap_free(heap, addr);
	else
		rfree(addr);
}

/*
 * Putting these as inlines in alloc.h breaks Zephyr native
 * ztests like sof/test/ztest/unit/fast-get that include rtos/alloc.h
 * but do not link lib/alloc.c . To to keep the tests happy,
 * implement the functions here.
 */

void *sof_heap_alloc(struct k_heap *heap, uint32_t flags, size_t bytes,
		     size_t alignment)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	/* the LL and IPC user threads only have the LL user heap */
	if (k_is_user_context()) {
		if (heap != zephyr_ll_user_heap())
			k_oops();

		return zephyr_ll_user_heap_alloc(flags, bytes, alignment);
	}

	if (heap == zephyr_ll_user_heap()) {
		ll_heap_kernel_refuse("alloc", NULL, bytes, __builtin_return_address(0));
		return NULL;
	}
#endif

	return z_impl_sof_heap_alloc(heap, flags, bytes, alignment);
}

void sof_heap_free(struct k_heap *heap, void *addr)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context()) {
		if (heap != zephyr_ll_user_heap())
			k_oops();

		zephyr_ll_user_heap_free(addr);
		return;
	}

	if (heap == zephyr_ll_user_heap()) {
		if (addr)
			ll_heap_kernel_refuse("free", addr, 0, __builtin_return_address(0));
		return;
	}
#endif

	z_impl_sof_heap_free(heap, addr);
}
#endif /* CONFIG_SOF_NATIVE_SIM_HOST_HEAP */

#if CONFIG_L3_HEAP
static void l3_heap_init(void)
{
	uintptr_t start = calc_l3_heap_start();
	size_t l3_heap_size = calc_l3_heap_size(start);
	void *l3_heap_start = UINT_TO_POINTER(start);

	/* no IMR space left after the image, L3 allocations will fail */
	if (!l3_heap_size)
		return;

#if CONFIG_MMU
	void *cached_ptr = sys_cache_cached_ptr_get(l3_heap_start);
	uintptr_t va = POINTER_TO_UINT(cached_ptr);

	arch_mem_map(l3_heap_start, va, l3_heap_size, K_MEM_PERM_RW | K_MEM_CACHE_WB);
#endif
	if (l3_heap_copy.heap.heap) {
		l3_heap = l3_heap_copy;
	} else {
		l3_heap.heap.init_mem = l3_heap_start;
		l3_heap.heap.init_bytes = l3_heap_size;
		sys_heap_init(&l3_heap.heap, l3_heap_start, l3_heap_size);
	}
}
#endif

static int heap_init(void)
{
	sys_heap_init(&sof_heap.heap, heapmem, HEAPMEM_SIZE - SHARED_BUFFER_HEAP_MEM_SIZE);

#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	shared_buffer_heap.heap.init_mem = shared_heapmem;
	shared_buffer_heap.heap.init_bytes = SHARED_BUFFER_HEAP_MEM_SIZE;
	sys_heap_init(&shared_buffer_heap.heap, shared_heapmem, SHARED_BUFFER_HEAP_MEM_SIZE);
#endif

#if CONFIG_L3_HEAP
	if (ace_imr_used())
		l3_heap_init();
#endif

	return 0;
}

/* This is a weak stub for the Cadence libc's allocator (which is just
 * a newlib build).  It's traditionally been provided like this in SOF
 * for the benefit of C++ code where the standard library needs to
 * link to a working malloc() even if it will never call it.
 */
struct _reent;
__weak void *_sbrk_r(struct _reent *ptr, ptrdiff_t incr)
{
	k_panic();
	return NULL;
}

#ifdef CONFIG_SOF_TELEMETRY_MEMORY
static void fill_one_heap_telemetry(struct sof_tel_heap_info *dst, struct k_heap *h,
				    uint16_t type, uint16_t fail_cnt)
{
	dst->heap_type = type;
	dst->alloc_fail_count = fail_cnt;
	if (!h || !h->heap.heap) {
		dst->total_bytes = 0;
		dst->allocated_bytes = 0;
		dst->free_bytes = 0;
		dst->max_allocated_bytes = 0;
		return;
	}

	dst->total_bytes = (uint32_t)h->heap.init_bytes;
#if CONFIG_SYS_HEAP_RUNTIME_STATS
	struct sys_memory_stats stats = { 0 };
	int ret = sys_heap_runtime_stats_get(&h->heap, &stats);

	if (ret == 0) {
		dst->allocated_bytes = (uint32_t)stats.allocated_bytes;
		dst->free_bytes = (uint32_t)stats.free_bytes;
		dst->max_allocated_bytes = (uint32_t)stats.max_allocated_bytes;
		if (dst->total_bytes == 0)
			dst->total_bytes = dst->allocated_bytes + dst->free_bytes;
	}
#endif
}

#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * The LL user heap metadata is user-writable, so do not parse it: report the
 * counters that the user-mode allocator keeps. Those are in LL user memory,
 * which kernel threads such as the telemetry work must not access: that
 * leaves kernel-ring DTLB entries, on which the user threads of the same core
 * then fault. So read a copy that the LL and IPC user threads make in system
 * calls: every 1024 LL ticks, when LL tasks start and stop, and after the IPC
 * commands, which create and free most LL resources.
 */
static struct zephyr_ll_user_heap_stats ll_user_heap_stats_copy;

void telemetry_sample_ll_user_heap(void)
{
	zephyr_ll_user_heap_stats_get(&ll_user_heap_stats_copy);
}

static void fill_ll_user_heap_telemetry(struct sof_tel_heap_info *dst, uint16_t fail_cnt)
{
	struct zephyr_ll_user_heap_stats stats = ll_user_heap_stats_copy;
	size_t total = zephyr_ll_user_heap_size();

	dst->heap_type = SOF_TEL_HEAP_LL_USER;
	dst->alloc_fail_count = fail_cnt + stats.fail_count;
	dst->total_bytes = (uint32_t)total;
	dst->allocated_bytes = (uint32_t)MIN(stats.allocated_bytes, total);
	dst->free_bytes = (uint32_t)(total - dst->allocated_bytes);
	dst->max_allocated_bytes = (uint32_t)MIN(stats.max_allocated_bytes, total);
}
#endif

void telemetry_collect_mem_stats(struct sof_tel_mem_section *mem)
{
	uint32_t free_heap_pages;

	if (!mem)
		return;

	fill_one_heap_telemetry(&mem->heaps[TEL_HEAP_SYS_IDX], &sof_heap,
				SOF_TEL_HEAP_SYS, heap_fail_counts[TEL_HEAP_SYS_IDX]);
#if CONFIG_SOF_USERSPACE_USE_SHARED_HEAP
	fill_one_heap_telemetry(&mem->heaps[TEL_HEAP_SHARED_IDX], &shared_buffer_heap,
				SOF_TEL_HEAP_SHARED, heap_fail_counts[TEL_HEAP_SHARED_IDX]);
#endif
#ifdef CONFIG_SOF_USERSPACE_LL
	fill_ll_user_heap_telemetry(&mem->heaps[TEL_HEAP_LL_USER_IDX],
				    heap_fail_counts[TEL_HEAP_LL_USER_IDX]);
#endif
#if CONFIG_L3_HEAP
	fill_one_heap_telemetry(&mem->heaps[TEL_HEAP_L3_IMR_IDX], &l3_heap,
				SOF_TEL_HEAP_L3_IMR, heap_fail_counts[TEL_HEAP_L3_IMR_IDX]);
#endif

	free_heap_pages = (mem->heaps[TEL_HEAP_SYS_IDX].free_bytes +
			   mem->heaps[TEL_HEAP_SHARED_IDX].free_bytes +
			   mem->heaps[TEL_HEAP_LL_USER_IDX].free_bytes) / HOST_PAGE_SIZE;

#if defined(CONFIG_SOC_SERIES_INTEL_ADSP_ACE)
	uint32_t hp_banks = ace_hpsram_get_bank_count();
	uint32_t lp_banks = ace_lpsram_get_bank_count();
	uint64_t hp_mask = 0;
	uint32_t lp_mask = 0;
	uint32_t active_hp_banks = 0;
	uint32_t active_lp_banks = 0;
	uint32_t unpowered_hp_pages = 0;
	uint32_t unpowered_lp_pages = 0;

	for (uint32_t i = 0; i < MIN(hp_banks, 64U); i++) {
		if (HPSRAM_REGS(i)->HSxPGISTS == 0) {
			hp_mask |= BIT64(i);
			active_hp_banks++;
		}
	}
	for (uint32_t i = 0; i < MIN(lp_banks, 32U); i++) {
		if (LPSRAM_REGS(i)->USxPGISTS == 0) {
			lp_mask |= BIT(i);
			active_lp_banks++;
		}
	}
	mem->sram.hp_sram_total_pages = (uint16_t)(L2_SRAM_SIZE / HOST_PAGE_SIZE);
	if (hp_banks && hp_banks >= active_hp_banks)
		unpowered_hp_pages =
			(mem->sram.hp_sram_total_pages * (hp_banks - active_hp_banks)) / hp_banks;
	mem->sram.hp_sram_free_pages =
		(uint16_t)MIN((uint32_t)mem->sram.hp_sram_total_pages,
			      unpowered_hp_pages + free_heap_pages);

	mem->sram.lp_sram_total_pages = (uint16_t)(LP_SRAM_SIZE / HOST_PAGE_SIZE);
	if (lp_banks && lp_banks >= active_lp_banks)
		unpowered_lp_pages =
			(mem->sram.lp_sram_total_pages * (lp_banks - active_lp_banks)) / lp_banks;
	mem->sram.lp_sram_free_pages = (uint16_t)unpowered_lp_pages;
	mem->sram.ebb_power_mask_lo = (uint32_t)(hp_mask & 0xFFFFFFFFU);
	mem->sram.ebb_power_mask_hi = (uint32_t)(hp_mask >> 32);
	mem->sram.lpsram_ebb_mask = lp_mask;
#elif defined(PLATFORM_HPSRAM_EBB_COUNT)
	mem->sram.hp_sram_total_pages =
		(uint16_t)((SRAM_BANK_SIZE * PLATFORM_HPSRAM_EBB_COUNT) / HOST_PAGE_SIZE);
	mem->sram.hp_sram_free_pages =
		(uint16_t)MIN((uint32_t)mem->sram.hp_sram_total_pages, free_heap_pages);
	mem->sram.ebb_power_mask_lo = HPSRAM_REGS(0)->HSxPGCTL;
#if PLATFORM_HPSRAM_EBB_COUNT > 32
	mem->sram.ebb_power_mask_hi = HPSRAM_REGS(1)->HSxPGCTL;
#endif
#endif

#if CONFIG_VIRTUAL_HEAP
	if (virtual_buffers_heap)
		vmh_fill_telemetry_stats(virtual_buffers_heap, mem);
#endif

#if defined(CONFIG_FAST_GET) && defined(CONFIG_COLD_STORE_EXECUTE_DRAM)
	telemetry_collect_fast_get_stats(&mem->fast_get);
#endif
}
#endif

SYS_INIT(heap_init, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_OBJECTS);
