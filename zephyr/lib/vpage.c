// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2025 Intel Corporation.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/check.h>
#include <sof/lib/cold.h>
#include <sof/kernel/lib/regions_mm.h>
#include <sof/kernel/lib/vpage.h>
#include <sof/debug/telemetry/telemetry.h>
#include <zephyr/drivers/mm/mm_drv_intel_adsp_mtl_tlb.h>

LOG_MODULE_REGISTER(vpage, CONFIG_SOF_LOG_LEVEL);

/* Simple Page Allocator.
 *
 * This allocator manages the allocation and deallocation of virtual memory
 * pages from a predefined virtual memory region which is larger than the
 * physical memory region.
 *
 * Both memory regions are divided into pages (usually 4kB) that are represented
 * as blocks in a bitmap using the zephyr sys_mem_blocks API. The virtual block
 * map tracks the allocation of virtual memory pages while the physical block
 * map in the Zephyr MM driver tracks the allocation of physical memory pages.
 */

/* max number of allocations */
#define VPAGE_MAX_ALLOCS	CONFIG_SOF_VPAGE_MAX_ALLOCS

/*
 * Virtual memory allocation element - tracks allocated virtual page id and size
 */
struct valloc_elem {
	unsigned short pages;	/* number of pages allocated in contiguous block */
	unsigned short vpage;	/* virtual page number from start of region */
};

/*
 * Virtual page allocator context
 *
 * This structure holds all information about virtual memory pages including the
 * number of free and total pages, the virtual memory region, the block
 * allocator for virtual pages and the allocations.
 */
struct vpage_context {
	struct k_mutex lock;
	unsigned int free_pages;		/* number of free pages */
	unsigned int total_pages;		/* total number of pages */

	/* Virtual memory region information */
	const struct sys_mm_drv_region *virtual_region;
	struct sys_mem_blocks vpage_blocks;
	sys_bitarray_t bitmap;

	/* allocation elements to track page id to allocation size */
	unsigned int num_elems_in_use;		/* number of allocated elements in use*/
	struct valloc_elem velems[VPAGE_MAX_ALLOCS];
};

/* uncache persistent across all cores */
static struct vpage_context vpage_ctx;
#ifdef CONFIG_SOF_TELEMETRY_VREGION
static uint16_t vpage_min_free_pages = UINT16_MAX;
static uint32_t vpage_alloc_fail_count;
#endif

static inline void vpage_telemetry_record(int ret)
{
#ifdef CONFIG_SOF_TELEMETRY_VREGION
	if (ret < 0)
		vpage_alloc_fail_count++;
	else if (vpage_ctx.free_pages < vpage_min_free_pages)
		vpage_min_free_pages = (uint16_t)vpage_ctx.free_pages;
#else
	ARG_UNUSED(ret);
#endif
}

/**
 * @brief Find the allocation element of a range of virtual memory pages
 *
 * @param ptr Pointer to the first page of the range.
 * @param elem_idx Pointer to store the index of the allocation element.
 * @retval number of pages in the range or 0 if not found.
 */
static unsigned int vpages_find(void *ptr, unsigned int *elem_idx)
{
	unsigned int alloc_idx, i;

	/* check for valid ptr which must be page aligned */
	CHECKIF(!IS_ALIGNED(ptr, CONFIG_MM_DRV_PAGE_SIZE)) {
		LOG_ERR("error: invalid non aligned page pointer %p", ptr);
		return 0;
	}

	alloc_idx = (POINTER_TO_UINT(ptr) - POINTER_TO_UINT(vpage_ctx.virtual_region->addr)) /
		CONFIG_MM_DRV_PAGE_SIZE;

	/* find the allocation element */
	for (i = 0; i < vpage_ctx.num_elems_in_use; i++) {
		if (vpage_ctx.velems[i].vpage == alloc_idx) {
			LOG_DBG("found allocation element %d pages %u vpage %u for ptr %p",
				i, vpage_ctx.velems[i].pages, vpage_ctx.velems[i].vpage, ptr);
			*elem_idx = i;
			return vpage_ctx.velems[i].pages;
		}
	}

	LOG_ERR("error: invalid page pointer %p not found", ptr);
	return 0;
}

/**
 * @brief Account for a reserved range of virtual memory pages
 *
 * @param vaddr Pointer to the first page of the range.
 * @param pages Number of pages in the range.
 */
static void vpages_add_elem(void *vaddr, unsigned int pages)
{
	vpage_ctx.free_pages -= pages;

	/* Elements are acquired densely, just use the next one */
	vpage_ctx.velems[vpage_ctx.num_elems_in_use].pages = pages;
	vpage_ctx.velems[vpage_ctx.num_elems_in_use].vpage =
		(POINTER_TO_UINT(vaddr) -
		 POINTER_TO_UINT(vpage_ctx.virtual_region->addr)) /
		CONFIG_MM_DRV_PAGE_SIZE;
	vpage_ctx.num_elems_in_use++;
}

/**
 * @brief Release a range of virtual memory pages
 *
 * Returns the virtual pages to the allocator. Doesn't touch any mappings.
 *
 * @param ptr Pointer to the first page of the range.
 * @param elem_idx Index of the allocation element of the range.
 * @param pages Number of pages in the range.
 * @retval 0 if successful.
 */
static int vpages_release_elem(void *ptr, unsigned int elem_idx, unsigned int pages)
{
	int ret;

	/* free virtual blocks */
	ret = sys_mem_blocks_free_contiguous(&vpage_ctx.vpage_blocks, ptr, pages);
	if (ret < 0) {
		LOG_ERR("error: failed to free %u continuous virtual page blocks at %p, error %d",
			pages, ptr, ret);
		return ret;
	}

	/*
	 * Keep the elements dense: move the last in-use element (num_elems_in_use - 1)
	 * over the released one and clear the last slot.
	 */
	vpage_ctx.num_elems_in_use--;
	if (vpage_ctx.num_elems_in_use != elem_idx)
		vpage_ctx.velems[elem_idx] = vpage_ctx.velems[vpage_ctx.num_elems_in_use];
	vpage_ctx.velems[vpage_ctx.num_elems_in_use].pages = 0;
	vpage_ctx.velems[vpage_ctx.num_elems_in_use].vpage = 0;

	/* success update the free pages */
	vpage_ctx.free_pages += pages;

	return 0;
}

/**
 * @brief Reserve virtual memory pages
 *
 * Reserves memory pages from the virtual page allocator without mapping
 * them.
 *
 * @param pages Number of pages to reserve.
 * @param ptr Pointer to store the address of reserved pages.
 * @retval 0 if successful.
 */
__cold static int vpages_reserve(unsigned int pages, void **ptr)
{
	void *vaddr;
	int ret;

	assert_can_be_cold();

	/* check for valid pages and ptr */
	if (!ptr)
		return -EINVAL;

	/* the virtual region is missing if init found no space for it */
	if (!vpage_ctx.virtual_region)
		return -ENODEV;

	if (!pages) {
		*ptr = NULL;
		return 0;
	}

	/* quick check for enough free pages */
	if (vpage_ctx.free_pages < pages) {
		LOG_ERR("error: not enough free pages %u for requested pages %u",
			vpage_ctx.free_pages, pages);
		return -ENOMEM;
	}

	/* check for allocation elements */
	if (vpage_ctx.num_elems_in_use >= VPAGE_MAX_ALLOCS) {
		LOG_ERR("error: max allocation elements reached");
		return -ENOMEM;
	}

	/* allocate virtual continuous blocks */
	ret = sys_mem_blocks_alloc_contiguous(&vpage_ctx.vpage_blocks, pages, &vaddr);
	if (ret < 0) {
		LOG_ERR("error: failed to allocate %u continuous virtual pages, free %u",
			pages, vpage_ctx.free_pages);
		return ret;
	}

	vpages_add_elem(vaddr, pages);

	/* return the virtual address */
	*ptr = vaddr;

	return 0;
}

/**
 * @brief Reserve a specific range of virtual memory pages
 *
 * Reserves memory pages at a given address, e.g. for users that had them
 * reserved before the DSP was powered down and are restored at the same
 * address.
 *
 * @param ptr Pointer to the first page to reserve.
 * @param pages Number of pages to reserve.
 * @retval 0 if successful.
 */
__cold static int vpages_reserve_at(void *ptr, unsigned int pages)
{
	uintptr_t start, end;
	int ret;

	assert_can_be_cold();

	/* the virtual region is missing if init found no space for it */
	if (!vpage_ctx.virtual_region)
		return -ENODEV;

	if (!pages)
		return 0;

	CHECKIF(!IS_ALIGNED(ptr, CONFIG_MM_DRV_PAGE_SIZE)) {
		LOG_ERR("error: invalid non aligned page pointer %p", ptr);
		return -EINVAL;
	}

	start = POINTER_TO_UINT(vpage_ctx.virtual_region->addr);
	end = start + vpage_ctx.virtual_region->size;
	if (POINTER_TO_UINT(ptr) < start || POINTER_TO_UINT(ptr) >= end ||
	    pages > (end - POINTER_TO_UINT(ptr)) / CONFIG_MM_DRV_PAGE_SIZE) {
		LOG_ERR("error: %u pages at %p outside of the virtual region", pages, ptr);
		return -EINVAL;
	}

	/* check for allocation elements */
	if (vpage_ctx.num_elems_in_use >= VPAGE_MAX_ALLOCS) {
		LOG_ERR("error: max allocation elements reached");
		return -ENOMEM;
	}

	/* fails if any of the pages is already in use */
	ret = sys_mem_blocks_get(&vpage_ctx.vpage_blocks, ptr, pages);
	if (ret < 0) {
		LOG_ERR("error: failed to reserve %u virtual pages at %p, error %d",
			pages, ptr, ret);
		return ret;
	}

	vpages_add_elem(ptr, pages);

	return 0;
}

/**
 * @brief Allocate and map virtual memory pages
 *
 * Allocates memory pages from the virtual page allocator.
 * Maps physical memory pages to the virtual region as needed.
 *
 * @param pages Number of pages to allocate.
 * @param ptr Pointer to store the address of allocated pages.
 * @retval 0 if successful.
 */
__cold static int vpages_alloc_and_map(unsigned int pages, void **ptr)
{
	int ret;

	assert_can_be_cold();

	ret = vpages_reserve(pages, ptr);
	if (ret < 0 || !*ptr)
		return ret;

	/* map the virtual blocks in virtual region to free physical blocks */
	ret = sys_mm_drv_map_region_safe(vpage_ctx.virtual_region, *ptr,
					 0, pages * CONFIG_MM_DRV_PAGE_SIZE, SYS_MM_MEM_PERM_RW);
	if (ret < 0) {
		LOG_ERR("error: failed to map virtual region %p to physical region %p, error %d",
			*ptr, vpage_ctx.virtual_region->addr, ret);

		/*
		 * The driver maps page by page and leaves already mapped pages (and
		 * their physical pages) in place on failure, e.g. when physical L2 is
		 * exhausted. Release them so they do not leak.
		 */
		for (unsigned int i = 0; i < pages; i++) {
			void *va = (uint8_t *)*ptr + i * CONFIG_MM_DRV_PAGE_SIZE;

			if (!sys_mm_drv_page_phys_get(va, NULL))
				sys_mm_drv_unmap_page(va);
		}

		/* the element just added is the last one */
		vpages_release_elem(*ptr, vpage_ctx.num_elems_in_use - 1, pages);
		*ptr = NULL;
		return ret;
	}

	return 0;
}

/**
 * @brief Allocate virtual memory pages
 *
 * Allocates virtual memory pages from the virtual page allocator.
 *
 * @param pages Number of pages (usually 4kB large) to allocate.
 * @retval NULL on allocation failure.
 */
__cold void *vpage_alloc(unsigned int pages)
{
	void *ptr = NULL;
	int ret;

	assert_can_be_cold();

	k_mutex_lock(&vpage_ctx.lock, K_FOREVER);
	ret = vpages_alloc_and_map(pages, &ptr);
	vpage_telemetry_record(ret);
	k_mutex_unlock(&vpage_ctx.lock);
	if (ret < 0)
		LOG_ERR("vpage_alloc failed %d for %d pages, total %d free %d",
			ret, pages, vpage_ctx.total_pages, vpage_ctx.free_pages);
	else
		LOG_INF("vpage_alloc ptr %p pages %u free %u/%u", ptr, pages, vpage_ctx.free_pages,
			vpage_ctx.total_pages);
	telemetry_notify_vregion_change();
	return ptr;
}

/**
 * @brief Free and unmap virtual memory pages
 *
 * Frees previously allocated virtual memory pages and unmaps them.
 *
 * @param ptr Pointer to the memory pages to free.
 * @retval 0 if successful.
 * @retval -EINVAL if ptr is invalid.
 */
static int vpages_free_and_unmap(void *ptr)
{
	unsigned int elem_idx, pages;
	int ret;

	if (!vpage_ctx.virtual_region)
		return -ENODEV;

	pages = vpages_find(ptr, &elem_idx);
	if (!pages)
		return -EINVAL;

	/* unmap the pages from virtual region */
	ret = sys_mm_drv_unmap_region(ptr, pages * CONFIG_MM_DRV_PAGE_SIZE);
	if (ret < 0) {
		LOG_ERR("error: failed to unmap virtual region %p pages %u, error %d",
			ptr, pages, ret);
		return ret;
	}

	return vpages_release_elem(ptr, elem_idx, pages);
}

/**
 * @brief Free virtual pages
 * Frees previously allocated virtual memory pages and unmaps them.
 *
 * @param ptr
 */
void vpage_free(void *ptr)
{
	int ret;

	k_mutex_lock(&vpage_ctx.lock, K_FOREVER);
	ret = vpages_free_and_unmap(ptr);
	k_mutex_unlock(&vpage_ctx.lock);

	if (!ret) {
		LOG_INF("vptr %p free/total pages %d/%d", ptr, vpage_ctx.free_pages,
			vpage_ctx.total_pages);
		telemetry_notify_vregion_change();
	}
}

/**
 * @brief Reserve virtual pages
 * Reserves virtual memory pages without mapping them.
 *
 * @param pages Number of pages (usually 4kB large) to reserve.
 * @retval NULL on reservation failure.
 */
__cold void *vpage_reserve(unsigned int pages)
{
	void *ptr = NULL;
	int ret;

	assert_can_be_cold();

	k_mutex_lock(&vpage_ctx.lock, K_FOREVER);
	ret = vpages_reserve(pages, &ptr);
	vpage_telemetry_record(ret);
	k_mutex_unlock(&vpage_ctx.lock);
	if (ret < 0)
		LOG_ERR("vpage_reserve failed %d for %u pages, total %u free %u",
			ret, pages, vpage_ctx.total_pages, vpage_ctx.free_pages);
	else
		LOG_INF("vpage_reserve ptr %p pages %u free %u/%u", ptr, pages,
			vpage_ctx.free_pages, vpage_ctx.total_pages);
	telemetry_notify_vregion_change();
	return ptr;
}

/**
 * @brief Reserve virtual pages at a given address
 * Reserves virtual memory pages at a given address without mapping them.
 *
 * @param ptr Pointer to the first page to reserve.
 * @param pages Number of pages (usually 4kB large) to reserve.
 * @retval 0 if successful.
 */
__cold int vpage_reserve_at(void *ptr, unsigned int pages)
{
	int ret;

	assert_can_be_cold();

	k_mutex_lock(&vpage_ctx.lock, K_FOREVER);
	ret = vpages_reserve_at(ptr, pages);
	vpage_telemetry_record(ret);
	k_mutex_unlock(&vpage_ctx.lock);
	if (ret < 0)
		LOG_ERR("vpage_reserve_at failed %d for %u pages at %p, total %u free %u",
			ret, pages, ptr, vpage_ctx.total_pages, vpage_ctx.free_pages);
	else
		LOG_INF("vpage_reserve_at ptr %p pages %u free %u/%u", ptr, pages,
			vpage_ctx.free_pages, vpage_ctx.total_pages);
	telemetry_notify_vregion_change();
	return ret;
}

/**
 * @brief Release reserved virtual pages
 * Releases virtual memory pages, reserved with vpage_reserve() or
 * vpage_reserve_at(). Any mappings have to be removed by the caller.
 *
 * @param ptr Pointer to the first reserved page.
 */
void vpage_release(void *ptr)
{
	unsigned int elem_idx, pages;
	int ret = -ENODEV;

	k_mutex_lock(&vpage_ctx.lock, K_FOREVER);
	if (vpage_ctx.virtual_region) {
		pages = vpages_find(ptr, &elem_idx);
		ret = pages ? vpages_release_elem(ptr, elem_idx, pages) : -EINVAL;
	}
	k_mutex_unlock(&vpage_ctx.lock);

	if (!ret) {
		LOG_INF("vptr %p release free/total pages %u/%u", ptr, vpage_ctx.free_pages,
			vpage_ctx.total_pages);
		telemetry_notify_vregion_change();
	}
}

/**
 * @brief Get the virtual memory region of the allocator
 *
 * @retval the region or NULL if there is no virtual page region.
 */
const struct sys_mm_drv_region *vpage_get_region(void)
{
	return vpage_ctx.virtual_region;
}

#ifdef CONFIG_SOF_TELEMETRY_VREGION
void telemetry_collect_vpage_stats(struct sof_tel_vregion_section *vsec)
{
	if (!vsec || !vpage_ctx.virtual_region)
		return;

	vsec->total_pages = (uint16_t)vpage_ctx.total_pages;
	vsec->free_pages = (uint16_t)vpage_ctx.free_pages;
	vsec->min_free_pages = (vpage_min_free_pages == UINT16_MAX) ?
			       (uint16_t)vpage_ctx.free_pages :
			       vpage_min_free_pages;
	vsec->num_elems_in_use = (uint16_t)vpage_ctx.num_elems_in_use;
	vsec->alloc_fail_count = vpage_alloc_fail_count;
	vsec->region_base_va = (uint32_t)POINTER_TO_UINT(vpage_ctx.virtual_region->addr);

	for (int i = 0; i < SOF_TEL_MAX_VPAGE_ELEMS; i++) {
		if (i < VPAGE_MAX_ALLOCS) {
			vsec->velems[i].pages = vpage_ctx.velems[i].pages;
			vsec->velems[i].vpage = vpage_ctx.velems[i].vpage;
		} else {
			vsec->velems[i].pages = 0;
			vsec->velems[i].vpage = 0;
		}
	}
}
#endif

/**
 * @brief Initialize virtual page allocator
 *
 * Initializes a virtual page allocator that manages a virtual memory region
 * using a page table and block structures.
 *
 * @retval 0 if successful.
 * @retval -ENOMEM on creation failure.
 */
__cold static int vpage_init(void)
{
	const struct sys_mm_drv_region *virtual_memory_regions;
	const struct sys_mm_drv_region *region;
	uint32_t *bundles = NULL;
	unsigned int block_count, bitmap_num_bundles;
	int ret;

	/* create the virtual memory region and add it to the system */
	uintptr_t l2_end = L2_SRAM_BASE + L2_SRAM_SIZE;
	uintptr_t start = adsp_mm_get_unused_l2_start_aligned() +
		CONFIG_SOF_ZEPHYR_VIRTUAL_HEAP_REGION_SIZE;
	uintptr_t end;
	size_t remaining_ram;
	/*
	 * The LLEXT library manager places relocatable modules in vpages, only
	 * shared object modules use the library region, so L2 has to be kept
	 * for it only when modules are built as shared objects.
	 */
	const size_t library_l2_size = IS_ENABLED(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE) ?
		0 : CONFIG_LIBRARY_REGION_SIZE;

	assert_can_be_cold();

	k_mutex_init(&vpage_ctx.lock);

	if (!IS_ENABLED(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE) &&
	    start + library_l2_size + CONFIG_MM_DRV_PAGE_SIZE <= l2_end) {
		/* virtual heap and library regions fit in L2, vpages get the rest */
		end = l2_end - library_l2_size;
	} else {
		/*
		 * Relocatable LLEXTs or small L2 (e.g. NVL-S / MTL with virtual heap):
		 * the virtual heap and library regions are only virtual address space
		 * backed on demand, so they need not fit in L2 together with the
		 * vpages. Use the virtual space up to the library region (or the end
		 * of virtual memory) and cap it below by the physical L2 left after
		 * the image, as vpages can never use more.
		 * Using pages beyond physical L2 needs the Zephyr TLB driver to map
		 * the uncached alias too, see
		 * https://github.com/zephyrproject-rtos/zephyr/pull/122801
		 */
		end = L2_VIRTUAL_SRAM_BASE + L2_VIRTUAL_SRAM_SIZE;
		if (IS_ENABLED(CONFIG_LIBRARY_MANAGER) && CONFIG_LIBRARY_BASE_ADDRESS < end)
			end = CONFIG_LIBRARY_BASE_ADDRESS;
	}

	/* the image or virtual heap may leave no room, don't let this underflow */
	if (end < start + CONFIG_MM_DRV_PAGE_SIZE) {
		LOG_WRN("no space left for vpages, start %#lx end %#lx",
			(unsigned long)start, (unsigned long)end);
		return -ENOMEM;
	}

	remaining_ram = end - start;
	if (end > l2_end) {
		uintptr_t image_end = adsp_mm_get_unused_l2_start_aligned();
		size_t phys_left = image_end < l2_end ? l2_end - image_end : 0;

		remaining_ram = MIN(remaining_ram, phys_left);
	}

	/* revalidate, the physical cap can leave less than a page */
	if (remaining_ram < CONFIG_MM_DRV_PAGE_SIZE) {
		LOG_WRN("no physical L2 left for vpages");
		return -ENOMEM;
	}

	ret = adsp_add_virtual_memory_region(start, remaining_ram, VIRTUAL_REGION_VPAGES_ATTR);
	if (ret)
		return ret;

	/* now find the virtual region in all memory regions */
	virtual_memory_regions = sys_mm_drv_query_memory_regions();
	SYS_MM_DRV_MEMORY_REGION_FOREACH(virtual_memory_regions, region) {
		if (region->attr == VIRTUAL_REGION_VPAGES_ATTR) {
			vpage_ctx.virtual_region = region;
			break;
		}
	}
	sys_mm_drv_query_memory_regions_free(virtual_memory_regions);

	/* check for a valid region */
	if (!vpage_ctx.virtual_region) {
		LOG_ERR("error: no valid virtual region found");
		k_panic();
	}

	block_count = region->size / CONFIG_MM_DRV_PAGE_SIZE;
	if (block_count == 0) {
		LOG_ERR("error: virtual region too small %zu", region->size);
		k_panic();
	}

	vpage_ctx.total_pages = block_count;
	vpage_ctx.free_pages = block_count;
	vpage_ctx.num_elems_in_use = 0;

	/* bundles are uint32_t of bits */
	bitmap_num_bundles = SOF_DIV_ROUND_UP(block_count, sizeof(uint32_t) * 8);

	/* allocate memory for bitmap bundles */
	bundles = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
			  bitmap_num_bundles * sizeof(uint32_t));
	if (!bundles) {
		LOG_ERR("error: virtual region bitmap alloc failed");
		k_panic();
	}

	/* Fill allocators data based on config and virtual region data */
	vpage_ctx.vpage_blocks.info.num_blocks = block_count;
	vpage_ctx.vpage_blocks.info.blk_sz_shift = ilog2(CONFIG_MM_DRV_PAGE_SIZE);
	/* buffer is the start of the virtual memory region */
	vpage_ctx.vpage_blocks.buffer = (uint8_t *)vpage_ctx.virtual_region->addr;

	/* initialize bitmap */
	vpage_ctx.bitmap.num_bits = block_count;
	vpage_ctx.bitmap.num_bundles = bitmap_num_bundles;
	vpage_ctx.bitmap.bundles = bundles;
	vpage_ctx.vpage_blocks.bitmap = &vpage_ctx.bitmap;

	LOG_INF("region %p size %#zx pages %u",
		(void *)vpage_ctx.virtual_region->addr,
		vpage_ctx.virtual_region->size, block_count);

	return 0;
}

SYS_INIT(vpage_init, POST_KERNEL, 1);
