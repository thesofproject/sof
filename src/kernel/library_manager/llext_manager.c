// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Jaroslaw Stelter <jaroslaw.stelter@intel.com>
//         Pawel Dobrowolski<pawelx.dobrowolski@intel.com>

/*
 * Dynamic module loading functions using Zephyr Linkable Loadable Extensions (LLEXT) interface.
 */

#include <sof/audio/buffer.h>
#include <sof/audio/codec_info.h>
#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/common.h>
#include <sof/compiler_attributes.h>
#include <sof/ipc/topology.h>

#include <rtos/sof.h>
#include <zephyr/spinlock.h>
#include <sof/lib/cold.h>
#include <sof/lib/cpu-clk-manager.h>
#include <sof/lib_manager.h>
#include <sof/kernel/lib/regions_mm.h>
#include <sof/kernel/lib/vpage.h>
#include <sof/kernel/llext_manager.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/module_adapter/module/modules.h>
#include <sof/schedule/ll_schedule_domain.h>

#include <zephyr/cache.h>
#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/drivers/mm/system_mm.h>
#include <zephyr/llext/buf_loader.h>
#include <zephyr/llext/loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/llext/inspect.h>
#include <zephyr/sys/math_extras.h>
#include <kernel_arch_interface.h>

#include <rimage/sof/user/manifest.h>
#include <module/module/api_ver.h>

#include <adsp_memory_regions.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_DECLARE(lib_manager, CONFIG_SOF_LOG_LEVEL);


#define PAGE_SZ		CONFIG_MM_DRV_PAGE_SIZE

static int llext_manager_update_flags(void __sparse_cache *vma, size_t size, uint32_t flags)
{
	size_t pre_pad_size = (uintptr_t)vma & (PAGE_SZ - 1);
	void *aligned_vma = (__sparse_force uint8_t *)vma - pre_pad_size;

	return sys_mm_drv_update_region_flags(aligned_vma,
					      ROUND_UP(pre_pad_size + size, PAGE_SZ), flags);
}

static int llext_manager_align_map(const struct sys_mm_drv_region *virtual_region,
				   void __sparse_cache *vma, size_t size, uint32_t flags)
{
	size_t pre_pad_size = (uintptr_t)vma & (PAGE_SZ - 1);
	void *aligned_vma = (__sparse_force uint8_t *)vma - pre_pad_size;
	return sys_mm_drv_map_region_safe(virtual_region, aligned_vma, POINTER_TO_UINT(NULL),
					  ROUND_UP(pre_pad_size + size, PAGE_SZ), flags);
}

static int llext_manager_align_unmap(void __sparse_cache *vma, size_t size)
{
	size_t pre_pad_size = (uintptr_t)vma & (PAGE_SZ - 1);
	void *aligned_vma = (__sparse_force uint8_t *)vma - pre_pad_size;

	return sys_mm_drv_unmap_region(aligned_vma, ROUND_UP(pre_pad_size + size, PAGE_SZ));
}

/*
 * Update MMU permissions for detached .cold/.coldrodata pages backed by l3_heap.
 * Used both to tighten loaded pages to RX/RO and to restore K_MEM_PERM_RW when
 * unmapping or rolling back so freeing back to l3_heap never panics later loads.
 */
static void llext_manager_detached_update_flags(void __sparse_cache *vma,
						size_t size, uint32_t flags)
{
#ifdef CONFIG_MMU
	size_t pre_pad_size = (uintptr_t)vma & (PAGE_SZ - 1);
	void *aligned_vma = (__sparse_force uint8_t *)vma - pre_pad_size;
	/* Always preserve write-back cacheability on DRAM-backed heap pages. */
	uint32_t k_flags = K_MEM_CACHE_WB;

	/* Skip empty segments so arch_mem_map() is not called with zero size. */
	if (!size)
		return;

	if (flags & SYS_MM_MEM_PERM_RW)
		k_flags |= K_MEM_PERM_RW;
	if (flags & SYS_MM_MEM_PERM_EXEC)
		k_flags |= K_MEM_PERM_EXEC;

	/* Use cached virtual address */
	uintptr_t va = POINTER_TO_UINT(sys_cache_cached_ptr_get(aligned_vma));

	arch_mem_map(aligned_vma, va, ROUND_UP(pre_pad_size + size, PAGE_SZ), k_flags);
#endif
}

/*
 * Map the memory range covered by 'vma' and 'size' as writable, copy all
 * sections that belong to the specified 'region' and are contained in the
 * memory range, then remap the same area according to the 'flags' parameter.
 */
__cold static int
llext_manager_load_data_from_storage(const struct sys_mm_drv_region *virtual_region,
				     struct llext_loader *ldr,
				     const struct llext *ext,
				     enum llext_mem region,
				     void __sparse_cache *vma,
				     size_t size, uint32_t flags)
{
	unsigned int i;
	const void *region_addr;

	assert_can_be_cold();

	/* check if there region to be mapped exists */
	if (size == 0)
		return 0;

	int ret = llext_manager_align_map(virtual_region, vma, size, SYS_MM_MEM_PERM_RW);

	if (ret < 0) {
		LOG_ERR("cannot map %u of %p", size, (__sparse_force void *)vma);
		return ret;
	}

	llext_get_region_info(ldr, ext, region, NULL, &region_addr, NULL);

	/* Need to copy sections within regions individually, offsets may differ */
	for (i = 0; i < llext_section_count(ext); i++) {
		const elf_shdr_t *shdr;
		enum llext_mem s_region = LLEXT_MEM_COUNT;
		size_t s_offset = 0;
		int ret = llext_get_section_info(ldr, ext, i, &shdr, &s_region, &s_offset);

		if (ret < 0) {
			LOG_ERR("no section info: %d", ret);
			continue;
		}

		/* skip sections not in the requested region */
		if (s_region != region)
			continue;

		/*
		 * skip detached sections (will be outside requested VMA area),
		 * they stay in the ELF buffer
		 */
		if ((uintptr_t)shdr->sh_addr < (uintptr_t)vma ||
		    (uintptr_t)shdr->sh_addr >= (uintptr_t)vma + size) {
			void __sparse_cache *sect_addr = (__sparse_force void __sparse_cache *)
				llext_peek(ldr, shdr->sh_offset);

			llext_manager_detached_update_flags(sect_addr, shdr->sh_size, flags);
			if (flags & SYS_MM_MEM_PERM_EXEC)
				sys_cache_instr_invd_range((__sparse_force void *)sect_addr,
							   shdr->sh_size);
			continue;
		}

		ret = memcpy_s((__sparse_force void *)shdr->sh_addr, size - s_offset,
			       (const uint8_t *)region_addr + s_offset, shdr->sh_size);
		if (ret < 0)
			return ret;
	}

	/*
	 * We don't know what flags we're changing to, maybe the buffer will be
	 * executable or read-only. Need to write back caches now
	 */
	sys_cache_data_flush_range((__sparse_force void *)vma, size);

	ret = llext_manager_update_flags(vma, size, flags);
	if (!ret && (flags & SYS_MM_MEM_PERM_EXEC))
		sys_cache_instr_invd_range((__sparse_force void *)vma, size);

	return ret;
}

#ifdef CONFIG_USERSPACE
static int llext_manager_add_partition(struct k_mem_domain *domain,
				       uintptr_t addr, size_t size,
				       k_mem_partition_attr_t attr)
{
	size_t pre_pad_size = addr & (PAGE_SZ - 1);
	struct k_mem_partition part = {
		.start = addr - pre_pad_size,
		.size = ROUND_UP(pre_pad_size + size, PAGE_SZ),
		.attr = attr,
	};

	LOG_DBG("add %#zx @ %lx partition", part.size, part.start);
	return k_mem_domain_add_partition(domain, &part);
}

static int llext_manager_rm_partition(struct k_mem_domain *domain,
				       uintptr_t addr, size_t size,
				       k_mem_partition_attr_t attr)
{
	size_t pre_pad_size = addr & (PAGE_SZ - 1);
	struct k_mem_partition part = {
		.start = addr - pre_pad_size,
		.size = ROUND_UP(pre_pad_size + size, PAGE_SZ),
		.attr = attr,
	};

	LOG_DBG("remove %#zx @ %lx partition", part.size, part.start);
	return k_mem_domain_remove_partition(domain, &part);
}

/**
 * Detach .cold and .coldrodata partitions from @domain without clearing
 * segment metadata, since a DP module may belong to both DP and LL domains.
 */
static int llext_manager_rm_cold_partitions(struct lib_manager_module *mctx,
					    struct k_mem_domain *domain)
{
	int err, ret = 0;

	if (mctx->segment[LIB_MANAGER_COLD].addr) {
		ret = llext_manager_rm_partition(domain,
						 mctx->segment[LIB_MANAGER_COLD].addr,
						 mctx->segment[LIB_MANAGER_COLD].size,
						 K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);
		if (ret < 0)
			LOG_ERR("failed to remove .cold memory partition: %d", ret);
	}

	if (mctx->segment[LIB_MANAGER_COLDRODATA].addr) {
		err = llext_manager_rm_partition(domain,
						 mctx->segment[LIB_MANAGER_COLDRODATA].addr,
						 mctx->segment[LIB_MANAGER_COLDRODATA].size,
						 K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB);
		if (err < 0) {
			LOG_ERR("failed to remove .coldrodata memory partition: %d", err);
			if (!ret)
				ret = err;
		}
	}

	return ret;
}

static void llext_manager_clear_cold_partitions(struct lib_manager_module *mctx)
{
	mctx->segment[LIB_MANAGER_COLD].addr = 0;
	mctx->segment[LIB_MANAGER_COLD].size = 0;
	mctx->segment[LIB_MANAGER_COLDRODATA].addr = 0;
	mctx->segment[LIB_MANAGER_COLDRODATA].size = 0;
}
#endif /* CONFIG_USERSPACE */

static void llext_manager_unmap_detached_sections(struct llext_loader *ldr,
						  const struct llext *ext,
						  enum llext_mem region,
						  void __sparse_cache *vma,
						  size_t size)
{
#ifdef CONFIG_MMU
	unsigned int i;

	for (i = 0; i < llext_section_count(ext); i++) {
		const elf_shdr_t *shdr;
		enum llext_mem s_region = LLEXT_MEM_COUNT;

		llext_get_section_info(ldr, ext, i, &shdr, &s_region, NULL);

		/* skip sections not in the requested region */
		if (s_region != region)
			continue;

		/* restore writable heap permissions for detached sections */
		if ((uintptr_t)shdr->sh_addr < (uintptr_t)vma ||
		    (uintptr_t)shdr->sh_addr >= (uintptr_t)vma + size)
			llext_manager_detached_update_flags((__sparse_force void __sparse_cache *)
							    llext_peek(ldr, shdr->sh_offset),
							    shdr->sh_size, SYS_MM_MEM_PERM_RW);
	}
#endif /* CONFIG_MMU */
}

#ifdef CONFIG_USERSPACE
static int llext_manager_add_mod_domain(struct lib_manager_module *mctx,
					struct k_mem_domain *domain);
static int llext_manager_rm_mod_domain(struct lib_manager_module *mctx,
				       struct k_mem_domain *domain);
#endif

__cold static int llext_manager_load_module(struct lib_manager_module *mctx)
{
	/* Executable code (.text) */
	void __sparse_cache *va_base_text = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_TEXT].addr;
	size_t text_size = mctx->segment[LIB_MANAGER_TEXT].size;

	/* Read-only data (.rodata and others) */
	void __sparse_cache *va_base_rodata = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_RODATA].addr;
	size_t rodata_size = mctx->segment[LIB_MANAGER_RODATA].size;

	/* Writable data (.data, .bss and others) */
	void __sparse_cache *va_base_data = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_DATA].addr;
	size_t data_size = mctx->segment[LIB_MANAGER_DATA].size;

	/* .bss, should be within writable data above */
	void __sparse_cache *bss_addr = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_BSS].addr;
	size_t bss_size = mctx->segment[LIB_MANAGER_BSS].size;
	int ret;

	assert_can_be_cold();

	/* Check, that .bss is within .data */
	if (bss_size &&
	    ((uintptr_t)bss_addr + bss_size <= (uintptr_t)va_base_data ||
	     (uintptr_t)bss_addr >= (uintptr_t)va_base_data + data_size)) {
		size_t bss_align = MIN(PAGE_SZ, BIT(__builtin_ctz((uintptr_t)bss_addr)));

		if ((!data_size || (uintptr_t)bss_addr + bss_size == (uintptr_t)va_base_data) &&
		    bss_align >= PAGE_SZ) {
			/*
			 * .bss is properly aligned and either there's no writable data,
			 * or .bss is directly in front of writable data, prepend .bss
			 */
			va_base_data = bss_addr;
			data_size += bss_size;
		} else if ((uintptr_t)bss_addr == (uintptr_t)va_base_data +
			   ROUND_UP(data_size, bss_align)) {
			/* .bss directly behind writable data, append */
			data_size += bss_size;
		} else {
			LOG_ERR(".bss %#x @%p isn't within writable data %#x @%p!",
			       bss_size, (__sparse_force void *)bss_addr,
			       data_size, (__sparse_force void *)va_base_data);
			return -EPROTO;
		}
	}

	mctx->writable_merged.addr = (uintptr_t)va_base_data;
	mctx->writable_merged.size = data_size;

	struct llext_loader *ldr = &mctx->ebl->loader;
	const struct llext *ext = mctx->llext;
	const struct sys_mm_drv_region *virtual_region;

	if (mctx->vma.size) {
		/* relocated to pages, reserved from the virtual page allocator */
		virtual_region = vpage_get_region();
		if (!virtual_region)
			return -EFAULT;
	} else {
		/* find dedicated virtual memory zone */
		const struct sys_mm_drv_region *virtual_memory_regions =
			sys_mm_drv_query_memory_regions();

		if (!virtual_memory_regions)
			return -EFAULT;

		SYS_MM_DRV_MEMORY_REGION_FOREACH(virtual_memory_regions, virtual_region) {
			if (virtual_region->attr == VIRTUAL_REGION_LLEXT_LIBRARIES_ATTR)
				break;
		}

		if (!virtual_region->size)
			return -EFAULT;
	}

	/* Copy Code */
	ret = llext_manager_load_data_from_storage(virtual_region, ldr, ext, LLEXT_MEM_TEXT,
						   va_base_text, text_size, SYS_MM_MEM_PERM_EXEC);
	if (ret < 0)
		return ret;

	/* Copy read-only data */
	ret = llext_manager_load_data_from_storage(virtual_region, ldr, ext, LLEXT_MEM_RODATA,
						   va_base_rodata, rodata_size, 0);
	if (ret < 0)
		goto e_text;

	/* Copy writable data */
	/*
	 * NOTE: va_base_data and data_size refer to an address range that
	 *       spans over the BSS area as well, so the mapping will cover
	 *       both, but only LLEXT_MEM_DATA sections will be copied.
	 */
	ret = llext_manager_load_data_from_storage(virtual_region, ldr, ext, LLEXT_MEM_DATA,
						   va_base_data, data_size, SYS_MM_MEM_PERM_RW);
	if (ret < 0)
		goto e_rodata;

	memset((__sparse_force void *)bss_addr, 0, bss_size);
	mctx->mapped = true;

#ifdef CONFIG_SOF_USERSPACE_LL
	ret = llext_manager_add_mod_domain(mctx, zephyr_ll_mem_domain());
	if (ret < 0) {
		LOG_ERR("failed to add domain: %d", ret);
		goto e_data;
	}
#endif

	return 0;
#ifdef CONFIG_SOF_USERSPACE_LL
e_data:
	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_DATA,
					      va_base_data, data_size);
	if (data_size)
		llext_manager_align_unmap(va_base_data, data_size);
#endif
e_rodata:
	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_RODATA,
					      va_base_rodata, rodata_size);
	if (rodata_size)
		llext_manager_align_unmap(va_base_rodata, rodata_size);
e_text:
	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_TEXT,
					      va_base_text, text_size);
	llext_manager_align_unmap(va_base_text, text_size);

	return ret;
}

__cold static int llext_manager_unload_module(struct lib_manager_module *mctx)
{
	struct llext_loader *ldr = &mctx->ebl->loader;
	const struct llext *ext = mctx->llext;

	/* Executable code (.text) */
	void __sparse_cache *va_base_text = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_TEXT].addr;
	size_t text_size = mctx->segment[LIB_MANAGER_TEXT].size;

	/* Read-only data (.rodata, etc.) */
	void __sparse_cache *va_base_rodata = (void __sparse_cache *)
		mctx->segment[LIB_MANAGER_RODATA].addr;
	size_t rodata_size = mctx->segment[LIB_MANAGER_RODATA].size;

	/* Writable data (.data, .bss, etc.) */
	void __sparse_cache *va_base_data = (void __sparse_cache *)mctx->writable_merged.addr;
	size_t data_size = mctx->writable_merged.size;
	int err = 0, ret;

	assert_can_be_cold();

#ifdef CONFIG_SOF_USERSPACE_LL
	/*
	 * Detach .cold/.coldrodata partitions before mapping shdr: in small
	 * LLEXT ELF buffers, section headers can share a 4 KiB DRAM page with
	 * .cold/.coldrodata, and reset_region() restores boot-time kernel access.
	 * Keep .text/.rodata/.data mapped in the domain until after
	 * llext_manager_align_unmap() so cache writeback does not fault.
	 */
	llext_manager_rm_cold_partitions(mctx, zephyr_ll_mem_domain());
	llext_manager_clear_cold_partitions(mctx);

	unsigned int sect_cnt = llext_section_count(ext);
	size_t total = sect_cnt * sizeof(elf_shdr_t);
	const elf_shdr_t *shdr;

	ret = llext_get_section_info(ldr, ext, 0, &shdr, NULL, NULL);
	if (ret < 0)
		return ret;

	/* Temporarily map ELF section headers */
	llext_manager_add_partition(zephyr_ll_mem_domain(), (uintptr_t)shdr, total,
				    K_MEM_PARTITION_P_RW_U_NA | XTENSA_MMU_CACHED_WB);
#endif
	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_TEXT,
					      va_base_text, text_size);
	ret = llext_manager_align_unmap(va_base_text, text_size);
	if (ret < 0)
		err = ret;

	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_DATA,
					      va_base_data, data_size);
	ret = llext_manager_align_unmap(va_base_data, data_size);
	if (ret < 0 && !err)
		err = ret;

	llext_manager_unmap_detached_sections(ldr, ext, LLEXT_MEM_RODATA,
					      va_base_rodata, rodata_size);
	ret = llext_manager_align_unmap(va_base_rodata, rodata_size);
	if (ret < 0 && !err)
		err = ret;

#ifdef CONFIG_SOF_USERSPACE_LL
	llext_manager_rm_partition(zephyr_ll_mem_domain(), (uintptr_t)shdr, total,
				   K_MEM_PARTITION_P_RW_U_NA | XTENSA_MMU_CACHED_WB);
#endif
	mctx->mapped = false;

#ifdef CONFIG_SOF_USERSPACE_LL
	llext_manager_rm_mod_domain(mctx, zephyr_ll_mem_domain());
#endif
#ifdef CONFIG_USERSPACE
	llext_manager_clear_cold_partitions(mctx);
#endif

	return err;
}

static bool llext_manager_section_detached(const elf_shdr_t *shdr)
{
	return shdr->sh_addr < SOF_MODULE_DRAM_LINK_END;
}

/*
 * Relocatable (ET_REL) modules are linked at placeholder addresses. Reserve
 * virtual pages for all sections, that will be copied to SRAM, and move them
 * there, keeping their relative placement, so that llext_load() relocates the
 * module to run at those addresses. Detached sections stay in DRAM and keep
 * their addresses. Shared object (ET_DYN) modules can only run at addresses,
 * fixed at build time, they stay in the dedicated virtual memory region.
 */
__cold static int llext_manager_place(struct lib_manager_module *mctx)
{
	static const uint8_t elf_magic[] = {0x7f, 'E', 'L', 'F'};
	uint8_t *elf = (uint8_t *)mctx->ebl->buf;
	size_t len = mctx->ebl->len;
	const elf_ehdr_t *ehdr = (const elf_ehdr_t *)elf;
	uintptr_t start = UINTPTR_MAX, end = 0, base;
	size_t align = PAGE_SZ, size;
	unsigned int i, shnum;
	elf_shdr_t *shdr;
	void *vma;

	assert_can_be_cold();

	/* llext_load() validates the image, only check what is used here */
	if (len < sizeof(*ehdr) || memcmp(ehdr->e_ident, elf_magic, sizeof(elf_magic)))
		return -ENOEXEC;

	/*
	 * Fall back to the addresses from the build for shared object modules
	 * and without a virtual page region. Build-time addresses will go away,
	 * all addresses will be assigned when modules are linked.
	 */
	if (ehdr->e_type != ET_REL) {
		LOG_WRN("not a relocatable module, using build-time addresses");
		return 0;
	}

	if (!vpage_get_region()) {
		LOG_WRN("no virtual page region, using build-time addresses");
		return 0;
	}

	/*
	 * The section header table must be within the image and must not
	 * overlap the ELF header: section addresses are rewritten below. Read
	 * the number of sections only once for the same reason.
	 */
	shnum = ehdr->e_shnum;
	if (ehdr->e_shentsize != sizeof(*shdr) || ehdr->e_shoff < sizeof(*ehdr) ||
	    ehdr->e_shoff > len || shnum > (len - ehdr->e_shoff) / sizeof(*shdr) ||
	    !IS_ALIGNED(elf + ehdr->e_shoff, sizeof(uint32_t))) {
		LOG_ERR("invalid section header table");
		return -ENOEXEC;
	}

	shdr = (elf_shdr_t *)(elf + ehdr->e_shoff);

	/* Find the address range and the largest alignment of SRAM sections */
	for (i = 0; i < shnum; i++) {
		if (!(shdr[i].sh_flags & SHF_ALLOC) || !shdr[i].sh_size ||
		    llext_manager_section_detached(shdr + i))
			continue;

		if (shdr[i].sh_addr + shdr[i].sh_size < shdr[i].sh_addr ||
		    !is_power_of_two(shdr[i].sh_addralign ? : 1)) {
			LOG_ERR("invalid section %u", i);
			return -ENOEXEC;
		}

		start = MIN(start, shdr[i].sh_addr);
		end = MAX(end, shdr[i].sh_addr + shdr[i].sh_size);
		align = MAX(align, shdr[i].sh_addralign);
	}

	/* Nothing to copy to SRAM, nothing to move */
	if (!end)
		return 0;

	/*
	 * Moving by a multiple of the largest section alignment, at least a
	 * page, preserves the alignment of all sections. If that alignment is
	 * larger than a page, reserve extra pages to find an aligned start.
	 */
	start = ROUND_DOWN(start, align);
	size = ROUND_UP(end - start, PAGE_SZ) + align - PAGE_SZ;

	vma = vpage_reserve(size / PAGE_SZ);
	if (!vma) {
		LOG_ERR("cannot reserve %#zx bytes of virtual memory", size);
		return -ENOMEM;
	}

	base = ROUND_UP((uintptr_t)vma, align);

	/* Move all SRAM sections by the same offset, llext_load() relocates them */
	for (i = 0; i < shnum; i++) {
		if (!(shdr[i].sh_flags & SHF_ALLOC) || !shdr[i].sh_size ||
		    llext_manager_section_detached(shdr + i))
			continue;

		shdr[i].sh_addr += base - start;
	}

	/* The ELF image is kept in DRAM over DSP power cycles */
	sys_cache_data_flush_range(shdr, shnum * sizeof(*shdr));

	/* Released only if linking fails, restored with the module after D3 */
	mctx->vma.addr = (uintptr_t)vma;
	mctx->vma.size = size;

	LOG_DBG("placed %#lx-%#lx at %#lx", start, end, base);

	return 0;
}

__cold static int llext_manager_link(const char *name,
				     struct lib_manager_module *mctx, const void **buildinfo,
				     const struct sof_man_module_manifest **mod_manifest)
{
	struct llext **llext = &mctx->llext;
	struct llext_loader *ldr = &mctx->ebl->loader;
	const elf_shdr_t *hdr;
	int ret;

	assert_can_be_cold();

	if (*llext && !mctx->mapped) {
		/*
		 * All module instances have been terminated, so we freed SRAM,
		 * but we kept the full Zephyr LLEXT context. Now a new instance
		 * is starting, so we just re-use all the configuration and only
		 * re-allocate SRAM and copy the module into it
		 */
		*mod_manifest = mctx->mod_manifest;

		return 0;
	}

	if (!*llext || mctx->mapped) {
		/*
		 * Either the very first time loading this module, or the module
		 * is already mapped, we just call llext_load() to refcount it
		 */
		struct llext_load_param ldr_parm = {
			.relocate_local = !*llext,
			.pre_located = true,
			.section_detached = llext_manager_section_detached,
			.keep_section_info = true,
		};
		bool placed = false;

		if (!*llext) {
			ret = llext_manager_place(mctx);
			if (ret < 0)
				return ret;

			placed = mctx->vma.size;
		}

		/* a positive value is the use count of an already loaded extension */
		ret = llext_load(ldr, name, llext, &ldr_parm);
		if (ret < 0 && placed) {
			vpage_release((void *)mctx->vma.addr);
			mctx->vma.addr = 0;
			mctx->vma.size = 0;
		}
		if (ret)
			return ret;
	}

	/* All code sections */
	llext_get_region_info(ldr, *llext, LLEXT_MEM_TEXT, &hdr, NULL, NULL);
	mctx->segment[LIB_MANAGER_TEXT].addr = hdr->sh_addr;
	mctx->segment[LIB_MANAGER_TEXT].size = hdr->sh_size;

	LOG_DBG(".text: start: %#lx size %#x",
	       mctx->segment[LIB_MANAGER_TEXT].addr,
	       mctx->segment[LIB_MANAGER_TEXT].size);

	/* All read-only data sections */
	llext_get_region_info(ldr, *llext, LLEXT_MEM_RODATA, &hdr, NULL, NULL);
	mctx->segment[LIB_MANAGER_RODATA].addr = hdr->sh_addr;
	mctx->segment[LIB_MANAGER_RODATA].size = hdr->sh_size;

	LOG_DBG(".rodata: start: %#lx size %#x",
	       mctx->segment[LIB_MANAGER_RODATA].addr,
	       mctx->segment[LIB_MANAGER_RODATA].size);

	/* All writable data sections */
	llext_get_region_info(ldr, *llext, LLEXT_MEM_DATA, &hdr, NULL, NULL);
	mctx->segment[LIB_MANAGER_DATA].addr = hdr->sh_addr;
	mctx->segment[LIB_MANAGER_DATA].size = hdr->sh_size;

	LOG_DBG(".data: start: %#lx size %#x",
	       mctx->segment[LIB_MANAGER_DATA].addr,
	       mctx->segment[LIB_MANAGER_DATA].size);

	/* Writable uninitialized data section */
	llext_get_region_info(ldr, *llext, LLEXT_MEM_BSS, &hdr, NULL, NULL);
	mctx->segment[LIB_MANAGER_BSS].addr = hdr->sh_addr;
	mctx->segment[LIB_MANAGER_BSS].size = hdr->sh_size;

	LOG_DBG(".bss: start: %#lx size %#x",
	       mctx->segment[LIB_MANAGER_BSS].addr,
	       mctx->segment[LIB_MANAGER_BSS].size);

	*buildinfo = NULL;
	ret = llext_section_shndx(ldr, *llext, ".mod_buildinfo");
	if (ret >= 0) {
		llext_get_section_info(ldr, *llext, ret, &hdr, NULL, NULL);
		*buildinfo = llext_peek(ldr, hdr->sh_offset);
	}

	*mod_manifest = NULL;
	ret = llext_section_shndx(ldr, *llext, ".module");
	if (ret >= 0) {
		llext_get_section_info(ldr, *llext, ret, &hdr, NULL, NULL);
		*mod_manifest = llext_peek(ldr, hdr->sh_offset);
	}

	return *buildinfo && *mod_manifest ? 0 : -EPROTO;
}

/* Count "module files" in the library, allocate and initialize memory for their descriptors */
__cold static int llext_manager_mod_init(struct lib_manager_mod_ctx *ctx,
					 const struct sof_man_fw_desc *desc)
{
	struct sof_man_module *mod_array = (struct sof_man_module *)((uint8_t *)desc +
								     SOF_MAN_MODULE_OFFSET(0));
	/* preload_page_count was checked when library was loaded */
	size_t lib_size = desc->header.preload_page_count * PAGE_SZ;
	unsigned int i, n_mod;
	size_t offs;

	/* We'll check overflows below */
	uintptr_t mod_end_addr = (uintptr_t)(mod_array + desc->header.num_module_entries);
	uintptr_t img_end_addr = (uintptr_t)desc - SOF_MAN_ELF_TEXT_OFFSET + lib_size;

	assert_can_be_cold();

	if (mod_end_addr < (uintptr_t)mod_array || img_end_addr < (uintptr_t)desc ||
	    mod_end_addr >= img_end_addr) {
		LOG_ERR("invalid module entry count: %u",
		       desc->header.num_module_entries);
		return -EOVERFLOW;
	}

	/* count modules */
	for (i = 0, n_mod = 0, offs = ~0; i < desc->header.num_module_entries; i++)
		if (mod_array[i].segment[LIB_MANAGER_TEXT].file_offset != offs) {
			offs = mod_array[i].segment[LIB_MANAGER_TEXT].file_offset;
			n_mod++;
		}

	if (!n_mod) {
		LOG_ERR("no module segments in %u entries",
		       desc->header.num_module_entries);
		return -EINVAL;
	}

	/*
	 * Loadable modules are loaded to DRAM once and never unloaded from it.
	 * Context, related to them, is never freed
	 */
	ctx->mod = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
			   n_mod * sizeof(ctx->mod[0]));
	if (!ctx->mod)
		return -ENOMEM;

	ctx->n_mod = n_mod;

	for (i = 0, n_mod = 0, offs = ~0; i < desc->header.num_module_entries; i++)
		if (mod_array[i].segment[LIB_MANAGER_TEXT].file_offset != offs) {
			offs = mod_array[i].segment[LIB_MANAGER_TEXT].file_offset;
			ctx->mod[n_mod].mapped = false;
			ctx->mod[n_mod].domain_dp = false;
			ctx->mod[n_mod].llext = NULL;
			ctx->mod[n_mod].ebl = NULL;
			ctx->mod[n_mod].n_dependent = 0;
			ctx->mod[n_mod].vma.addr = 0;
			ctx->mod[n_mod].vma.size = 0;
			ctx->mod[n_mod].start_idx = i;
			if (n_mod)
				ctx->mod[n_mod - 1].n_mod = i - ctx->mod[n_mod - 1].start_idx;
			n_mod++;
		}

	ctx->mod[n_mod - 1].n_mod = desc->header.num_module_entries - ctx->mod[n_mod - 1].start_idx;

	return 0;
}

/* Find a module context, containing the driver with the supplied index */
static int llext_manager_mod_find(const struct lib_manager_mod_ctx *ctx, unsigned int idx)
{
	unsigned int i;

	/*
	 * n_mod == 0 is reachable for a genuine (non-NULL) library context, e.g.
	 * before its module segments are registered - without this check the
	 * i == 0 case below reads ctx->mod[-1], out of bounds.
	 */
	if (!ctx->n_mod)
		return -ENOENT;

	for (i = 0; i < ctx->n_mod; i++)
		if (ctx->mod[i].start_idx > idx)
			break;

	if (i == ctx->n_mod && ctx->mod[i - 1].start_idx + ctx->mod[i - 1].n_mod <= idx) {
		LOG_ERR("%u beyond %u + %u after %u", idx,
		       ctx->mod[i - 1].start_idx, ctx->mod[i - 1].n_mod, i);
		return -ENOENT;
	}

	return i - 1;
}

__cold static int llext_manager_link_single(uint32_t module_id, const struct sof_man_fw_desc *desc,
					    struct lib_manager_mod_ctx *ctx, const void **buildinfo,
					    const struct sof_man_module_manifest **mod_manifest)
{
	struct sof_man_module *mod_array = (struct sof_man_module *)((uint8_t *)desc +
								     SOF_MAN_MODULE_OFFSET(0));
	uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(module_id);
	size_t mod_offset = mod_array[entry_index].segment[LIB_MANAGER_TEXT].file_offset;
	int ret;

	assert_can_be_cold();

	LOG_DBG("mod_id: %u", module_id);

	if (entry_index >= desc->header.num_module_entries) {
		LOG_ERR("Invalid driver index %u exceeds %d",
		       entry_index, desc->header.num_module_entries - 1);
		return -EINVAL;
	}

	int mod_ctx_idx = llext_manager_mod_find(ctx, entry_index);

	if (mod_ctx_idx < 0)
		return mod_ctx_idx;

	struct lib_manager_module *mctx = ctx->mod + mod_ctx_idx;
	size_t mod_size;
	int i, inst_idx;

	/*
	 * We don't know the number of ELF files that this library is built of.
	 * We know the number of module drivers, but each of those ELF files can
	 * also contain multiple such drivers. Each driver brings two copies of
	 * its manifest with it: one in the ".module" ELF section and one in an
	 * array of manifests at the beginning of the library. This latter array
	 * is created from a TOML configuration file. The order is preserved -
	 * this is guaranteed by rimage.
	 * All module drivers within a single ELF file have equal .file_offset,
	 * this makes it possible to find borders between them.
	 * We know the global index of the requested driver in that array, but
	 * we need to find the matching manifest in ".module" because only it
	 * contains the entry point. For safety we calculate the ELF driver
	 * index and then also check the driver name.
	 * We also need a module size. For this we search the manifest array for
	 * the next ELF file, then the difference between offsets gives us the
	 * module size.
	 */
	for (i = entry_index - 1; i >= 0; i--)
		if (mod_array[i].segment[LIB_MANAGER_TEXT].file_offset != mod_offset)
			break;

	/* Driver index within a single module */
	inst_idx = entry_index - i - 1;

	/* Find the next module or stop at the end */
	for (i = entry_index + 1; i < desc->header.num_module_entries; i++)
		if (mod_array[i].segment[LIB_MANAGER_TEXT].file_offset != mod_offset)
			break;

	if (i == desc->header.num_module_entries)
		mod_size = desc->header.preload_page_count * PAGE_SZ - mod_offset;
	else
		mod_size = ROUND_UP(mod_array[i].segment[LIB_MANAGER_TEXT].file_offset - mod_offset,
				    PAGE_SZ);

	if (!mctx->ebl) {
		/* allocate once, never freed */
		mctx->ebl = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
				    sizeof(struct llext_buf_loader));
		if (!mctx->ebl) {
			LOG_ERR("loader alloc failed");
			return -ENOMEM;
		}

		uint8_t *dram_base = (uint8_t *)desc - SOF_MAN_ELF_TEXT_OFFSET;

		*mctx->ebl = (struct llext_buf_loader)LLEXT_BUF_LOADER(dram_base + mod_offset,
								       mod_size);
	}

	/*
	 * LLEXT linking is only needed once for all the "drivers" in the
	 * module. This calls llext_load(), which also takes references to any
	 * dependencies, sets up sections and retrieves buildinfo and
	 * mod_manifest
	 */
	ret = llext_manager_link(mod_array[entry_index - inst_idx].name, mctx,
				 buildinfo, mod_manifest);
	if (ret < 0) {
		LOG_ERR("linking failed: %d", ret);
		return ret;
	}

	/* if ret > 0, then the "driver" is already loaded */
	if (!ret)
		/* mctx->mod_manifest points to a const array of module manifests */
		mctx->mod_manifest = *mod_manifest;

	/* Return the manifest, related to the specific instance */
	*mod_manifest = mctx->mod_manifest + inst_idx;

	if (strncmp(mod_array[entry_index].name, (*mod_manifest)->module.name,
		    sizeof(mod_array[0].name))) {
		LOG_ERR("Name mismatch %s vs. %s",
		       mod_array[entry_index].name, (*mod_manifest)->module.name);
		return -ENOEXEC;
	}

	return mod_ctx_idx;
}

__cold static int llext_lib_find(const struct llext *llext, struct lib_manager_module **dep_ctx)
{
	struct ext_library *_ext_lib = ext_lib_get();
	unsigned int i, j;

	assert_can_be_cold();

	if (!llext)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(_ext_lib->desc); i++) {
		if (!_ext_lib->desc[i])
			continue;

		for (j = 0; j < _ext_lib->desc[i]->n_mod; j++)
			if (_ext_lib->desc[i]->mod[j].llext == llext) {
				*dep_ctx = _ext_lib->desc[i]->mod + j;
				return i;
			}
	}

	return -ENOENT;
}

/**
 * @brief Deepest chain of auxiliary libraries mapped by one first use, e.g. a
 *	  module depending on aux1_crossover depending on aux2_iir is depth 1.
 *	  Limits the stack use of the mapping recursion. A dependency cycle
 *	  does not recurse endlessly, since an already referenced library is
 *	  not descended into.
 */
#define LLEXT_MANAGER_MAX_DEPEND_DEPTH 4

__cold static void llext_manager_depend_put(struct lib_manager_module *mctx);

/**
 * @brief Drop a reference of dependencies, unmapping each one, and
 *	  recursively its own dependencies, when its last dependent is gone.
 *
 * The teardown has no depth limit: the chain released here can be longer
 * than any chain mapped by a single first use, when a library mapped by one
 * module is released last by another module through a different path.
 * The recursion descends only into a library whose reference count drops
 * to zero, which happens once per library, so it terminates and its depth
 * is bounded by the number of mapped libraries.
 * @param dep_ctx Dependency contexts, NULL entries are skipped with an error.
 * @param n Index of the last entry to drop, -1 for none.
 */
__cold static void llext_manager_depend_unlink_rollback(struct lib_manager_module *dep_ctx[],
							int n)
{
	assert_can_be_cold();

	for (; n >= 0; n--)
		if (!dep_ctx[n]) {
			LOG_ERR("dependency %d NULL", n);
		} else if (!--dep_ctx[n]->n_dependent) {
			llext_manager_depend_put(dep_ctx[n]);
			llext_manager_unload_module(dep_ctx[n]);
		}
}

/**
 * @brief Drop the references that a module holds on its dependencies, when
 *	  the module is unmapped.
 * @param mctx Module whose dependencies are released.
 */
__cold static void llext_manager_depend_put(struct lib_manager_module *mctx)
{
	struct lib_manager_module *dep_ctx[LLEXT_MAX_DEPENDENCIES] = {};
	int i;	/* signed to match llext_manager_depend_unlink_rollback() */

	assert_can_be_cold();

	for (i = 0; i < ARRAY_SIZE(mctx->llext->dependency); i++)
		if (llext_lib_find(mctx->llext->dependency[i], &dep_ctx[i]) < 0)
			break;

	if (i)
		llext_manager_depend_unlink_rollback(dep_ctx, i - 1);
}

/**
 * @brief Take a reference of the dependencies of a module, mapping each one
 *	  into SRAM on its first use. The dependencies of a dependency, e.g.
 *	  aux2_iir of aux1_crossover that a crossover module depends on, are
 *	  mapped before it, recursively.
 * @param mctx Module whose dependencies are mapped.
 * @param depth Depth of the dependencies of @p mctx in the dependency chain.
 * @return 0 on success, a negative error code otherwise. On an error no
 *	   references are held.
 */
__cold static int llext_manager_depend_get(struct lib_manager_module *mctx,
					   unsigned int depth)
{
	/* Pointers to the library contexts of the dependencies, for rollback */
	struct lib_manager_module *dep_ctx[LLEXT_MAX_DEPENDENCIES] = {};
	int i, ret;

	assert_can_be_cold();

	if (depth > LLEXT_MANAGER_MAX_DEPEND_DEPTH) {
		LOG_ERR("%s: dependency chain too deep", mctx->llext->name);
		return -ELOOP;
	}

	for (i = 0; i < ARRAY_SIZE(mctx->llext->dependency); i++) {
		struct lib_manager_module *dep;

		/* Dependencies are filled from the beginning of the array upwards */
		if (!mctx->llext->dependency[i])
			break;

		ret = llext_lib_find(mctx->llext->dependency[i], &dep);
		if (ret < 0) {
			LOG_ERR(
			       "Unmet dependency: cannot find dependency %u", i);
			continue;
		}

		LOG_DBG("%s depending on %s index %u, %u users",
		       mctx->llext->name, mctx->llext->dependency[i]->name,
		       dep->start_idx, dep->n_dependent);

		/*
		 * Protected by the IPC serialization, but maybe we should protect the
		 * dependent-count explicitly too. It is incremented when a new dependent
		 * is identified. If it's non-zero, then some other modules also depend
		 * on it and have already mapped it.
		 */
		if (dep->n_dependent++) {
			dep_ctx[i] = dep;
			continue;
		}

		/* First user of this dependency, map its own dependencies first */
		ret = llext_manager_depend_get(dep, depth + 1);
		if (ret < 0) {
			dep->n_dependent--;
			llext_manager_depend_unlink_rollback(dep_ctx, i - 1);
			return ret;
		}

		/* Then load the dependency into SRAM */
		ret = llext_manager_load_module(dep);
		if (ret < 0) {
			llext_manager_depend_put(dep);
			dep->n_dependent--;
			llext_manager_depend_unlink_rollback(dep_ctx, i - 1);
			return ret;
		}

		dep_ctx[i] = dep;
	}

	return 0;
}

__cold uintptr_t llext_manager_allocate_module(const struct comp_ipc_config *ipc_config,
					       const void *ipc_specific_config)
{
	uint32_t module_id = IPC4_MOD_ID(ipc_config->id);
	/* Library manifest */
	const struct sof_man_fw_desc *desc = (struct sof_man_fw_desc *)
		lib_manager_get_library_manifest(module_id);
	/* Library context */
	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);

	assert_can_be_cold();

	if (!ctx || !desc) {
		LOG_ERR("failed to get module descriptor");
		return 0;
	}

	/* Array of all "module drivers" (manifests) in the library */
	const struct sof_man_module_manifest *mod_manifest;
	const struct sof_module_api_build_info *buildinfo = NULL;

	/* "module file" index in the ctx->mod array */
	int mod_ctx_idx = llext_manager_link_single(module_id, desc, ctx,
						    (const void **)&buildinfo, &mod_manifest);

	if (mod_ctx_idx < 0)
		return 0;

	struct lib_manager_module *mctx = ctx->mod + mod_ctx_idx;

	if (buildinfo) {
		/* First instance: check that the module is native */
		if (buildinfo->format != SOF_MODULE_API_BUILD_INFO_FORMAT ||
		    buildinfo->api_version_number.full != SOF_MODULE_API_CURRENT_VERSION) {
			LOG_ERR("Unsupported module API version");
			return 0;
		}
	}

	if (!mctx->mapped) {
		/* Map the dependencies first, recursively their dependencies too */
		int ret = llext_manager_depend_get(mctx, 0);

		if (ret < 0)
			return 0;

		/* Save module scheduling domain for memory domain management */
		mctx->domain_dp = ipc_config->proc_domain == COMP_PROCESSING_DOMAIN_DP;
		/* Map executable code and data */
		ret = llext_manager_load_module(mctx);
		if (ret < 0) {
			llext_manager_depend_put(mctx);
			return 0;
		}
	}

	return mod_manifest->module.entry_point;
}

#ifdef CONFIG_USERSPACE

static int llext_manager_add_mod_domain(struct lib_manager_module *mctx, struct k_mem_domain *domain)
{
	const struct llext *ext = mctx->llext;
	struct llext_loader *ldr = &mctx->ebl->loader;

	/* Executable code (.text) */
	uintptr_t va_base_text = mctx->segment[LIB_MANAGER_TEXT].addr;
	size_t text_size = mctx->segment[LIB_MANAGER_TEXT].size;

	/* Read-only data (.rodata and others) */
	uintptr_t va_base_rodata = mctx->segment[LIB_MANAGER_RODATA].addr;
	size_t rodata_size = mctx->segment[LIB_MANAGER_RODATA].size;

	/* Writable data (.data, .bss and others) */
	uintptr_t va_base_data = mctx->writable_merged.addr;
	size_t data_size = mctx->writable_merged.size;

	/*
	 * Add to domain on first load: for "normal" modules use_count == 1,
	 * for dependencies use_count == 2 and n_dependent == 1.
	 * This does not apply to DP modules, since they are, for now,
	 * all in their own memory domains.
	 *
	 * NOTE: This approach will make it impossible for a single
	 *       module to have both LL and DP instances within one
	 *       configuration.  This will be fixed in the future.
	 */
	if (!mctx->domain_dp && ext->use_count > 1 && mctx->n_dependent != 1)
		return 0;

	int ret = llext_manager_add_partition(domain, va_base_text, text_size,
					      K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);

	if (ret < 0)
		return ret;

	if (rodata_size) {
		ret = llext_manager_add_partition(domain, va_base_rodata, rodata_size,
						  K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB);
		if (ret < 0)
			goto e_text;
	}

	if (data_size) {
		ret = llext_manager_add_partition(domain, va_base_data, data_size,
						  K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB);
		if (ret < 0)
			goto e_rodata;
	}

	elf_shdr_t shdr_cold, shdr_coldrodata;
	const void *rodata_addr = NULL, *text_addr = NULL;

	shdr_cold.sh_size = 0;
	shdr_coldrodata.sh_size = 0;

	/* .cold and .coldrodata are detached sections, they stay in the ELF buffer */
	ret = llext_get_section_header(ldr, ext, ".cold", &shdr_cold);
	if (ret < 0)
		LOG_WRN("couldn't get .cold header");
	else if (shdr_cold.sh_size)
		text_addr = llext_peek(ldr, shdr_cold.sh_offset);

	ret = llext_get_section_header(ldr, ext, ".coldrodata", &shdr_coldrodata);
	if (ret < 0)
		LOG_WRN("couldn't get .coldrodata header");
	else if (shdr_coldrodata.sh_size)
		rodata_addr = llext_peek(ldr, shdr_coldrodata.sh_offset);

	if (text_addr) {
		LOG_DBG(".cold %#x @ %#lx",
		       shdr_cold.sh_size, (uintptr_t)text_addr);
		ret = llext_manager_add_partition(domain, (uintptr_t)text_addr,
						  shdr_cold.sh_size,
						  K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);
		if (ret < 0)
			goto e_data;
		mctx->segment[LIB_MANAGER_COLD].addr = (uintptr_t)text_addr;
		mctx->segment[LIB_MANAGER_COLD].size = shdr_cold.sh_size;
	} else {
		/*
		 * No .cold section: make sure the descriptor is empty so that
		 * llext_manager_rm_mod_domain() doesn't later try to remove a
		 * partition that was never added. The module context is
		 * allocated with rmalloc() and these fields are otherwise left
		 * uninitialised.
		 */
		mctx->segment[LIB_MANAGER_COLD].addr = 0;
		mctx->segment[LIB_MANAGER_COLD].size = 0;
	}

	if (rodata_addr) {
		LOG_DBG(".coldrodata %#x @ %#lx",
		       shdr_coldrodata.sh_size, (uintptr_t)rodata_addr);
		ret = llext_manager_add_partition(domain, (uintptr_t)rodata_addr,
						  shdr_coldrodata.sh_size,
						  K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB);
		if (ret < 0)
			goto e_cold;
		mctx->segment[LIB_MANAGER_COLDRODATA].addr = (uintptr_t)rodata_addr;
		mctx->segment[LIB_MANAGER_COLDRODATA].size = shdr_coldrodata.sh_size;
	} else {
		/* No .coldrodata section, see the comment above */
		mctx->segment[LIB_MANAGER_COLDRODATA].addr = 0;
		mctx->segment[LIB_MANAGER_COLDRODATA].size = 0;
	}

	return 0;

e_cold:
	llext_manager_rm_partition(domain, (uintptr_t)text_addr, shdr_cold.sh_size,
				   K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);
	mctx->segment[LIB_MANAGER_COLD].addr = 0;
	mctx->segment[LIB_MANAGER_COLD].size = 0;
e_data:
	llext_manager_rm_partition(domain, va_base_data, data_size,
				   K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB);
e_rodata:
	llext_manager_rm_partition(domain, va_base_rodata, rodata_size,
				   K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB);
e_text:
	llext_manager_rm_partition(domain, va_base_text, text_size,
				   K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);
	return ret;
}

int llext_manager_add_domain(const uint32_t component_id, struct k_mem_domain *domain)
{
	const uint32_t module_id = IPC4_MOD_ID(component_id);

	/* Native (base firmware) modules aren't managed by lib_manager, nothing to add */
	if (!LIB_MANAGER_GET_LIB_ID(module_id))
		return 0;

	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);
	const uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(module_id);
	const int mod_idx = llext_manager_mod_find(ctx, entry_index);

	if (mod_idx < 0)
		return mod_idx;

	struct lib_manager_module *mctx = ctx->mod + mod_idx;

	/* FIXME: handle dependencies */
	return llext_manager_add_mod_domain(mctx, domain);
}

static int llext_manager_rm_mod_domain(struct lib_manager_module *mctx, struct k_mem_domain *domain)
{
	/* Executable code (.text) */
	uintptr_t va_base_text = mctx->segment[LIB_MANAGER_TEXT].addr;
	size_t text_size = mctx->segment[LIB_MANAGER_TEXT].size;

	/* Read-only data (.rodata and others) */
	uintptr_t va_base_rodata = mctx->segment[LIB_MANAGER_RODATA].addr;
	size_t rodata_size = mctx->segment[LIB_MANAGER_RODATA].size;

	/* Writable data (.data, .bss and others) */
	uintptr_t va_base_data = mctx->writable_merged.addr;
	size_t data_size = mctx->writable_merged.size;

	int err, ret = llext_manager_rm_partition(domain, va_base_text, text_size,
						  K_MEM_PARTITION_P_RX_U_RX | XTENSA_MMU_CACHED_WB);

	if (ret < 0)
		LOG_ERR("failed to remove .text memory partition: %d", ret);

	if (rodata_size) {
		err = llext_manager_rm_partition(domain, va_base_rodata, rodata_size,
						 K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB);
		if (err < 0) {
			LOG_ERR("failed to remove .rodata memory partition: %d",
			       err);
			if (!ret)
				ret = err;
		}
	}

	if (data_size) {
		err = llext_manager_rm_partition(domain, va_base_data, data_size,
						 K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB);
		if (err < 0) {
			LOG_ERR("failed to remove .data memory partition: %d", err);
			if (!ret)
				ret = err;
		}
	}

	err = llext_manager_rm_cold_partitions(mctx, domain);
	if (err < 0 && !ret)
		ret = err;

	return ret;
}

int llext_manager_rm_domain(const uint32_t component_id, struct k_mem_domain *domain)
{
	const uint32_t module_id = IPC4_MOD_ID(component_id);

	/* Native (base firmware) modules aren't managed by lib_manager, nothing to remove */
	if (!LIB_MANAGER_GET_LIB_ID(module_id))
		return 0;

	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);
	const uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(module_id);
	const int mod_idx = llext_manager_mod_find(ctx, entry_index);

	if (mod_idx < 0)
		return mod_idx;

	struct lib_manager_module *mctx = ctx->mod + mod_idx;

	return llext_manager_rm_mod_domain(mctx, domain);
}
#endif /* CONFIG_USERSPACE */

__cold int llext_manager_free_module(const uint32_t component_id)
{
	const uint32_t module_id = IPC4_MOD_ID(component_id);
	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);
	uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(module_id);

	assert_can_be_cold();

	if (!ctx->mod) {
		LOG_ERR("NULL module array: ID %#x ctx %p", component_id, ctx);
		return -ENOENT;
	}

	int mod_idx = llext_manager_mod_find(ctx, entry_index);

	if (mod_idx < 0)
		return mod_idx;

	struct lib_manager_module *mctx = ctx->mod + mod_idx;

	/* Protected by IPC serialization */
	if (mctx->llext->use_count > 1) {
		/*
		 * At least 2 users: llext_unload() will never actually free
		 * the extension but only reduce the refcount and return its
		 * new value (must be a positive number).
		 * NOTE: if this is modified to allow extension unload, the
		 * inspection data in the loader must be freed as well by
		 * calling the llext_free_inspection_data() function.
		 */
		int ret = llext_unload(&mctx->llext);

		if (ret <= 0) {
			LOG_ERR(
			       "mod_id: %#x: invalid return code from llext_unload(): %d",
			       component_id, ret);
			return ret ? : -EPROTO;
		}

		/* More users are active */
		return 0;
	}

	/* Last user cleaning up, put dependencies, recursively their dependencies too */
	llext_manager_depend_put(mctx);

	/*
	 * The last instance of the module has been destroyed and it can now be
	 * unloaded from SRAM
	 */
	LOG_DBG("mod_id: %#x", component_id);

	/* Since the LLEXT context now is preserved, we have to flush logs ourselves */
	log_flush();

	return llext_manager_unload_module(mctx);
}

/* Locate a named non-empty PROGBITS/data section within an in-memory ELF image. */
__cold static const void *llext_manager_elf_find_section(const uint8_t *elf, size_t elf_size,
						     const char *name, size_t *sec_size)
{
	const elf_ehdr_t *ehdr;
	const elf_shdr_t *shdrs;
	const elf_shdr_t *shstr;
	const char *strtab;
	unsigned int i;

	assert_can_be_cold();

	/* Validate ELF header magic before inspecting section headers. */
	if (!elf || elf_size < sizeof(*ehdr))
		return NULL;

	ehdr = (const elf_ehdr_t *)elf;
	if (ehdr->e_ident[0] != 0x7f || ehdr->e_ident[1] != 'E' ||
	    ehdr->e_ident[2] != 'L' || ehdr->e_ident[3] != 'F')
		return NULL;

	/* Bounds-check the section header table against the module ELF buffer. */
	if (ehdr->e_shentsize != sizeof(*shdrs) || !ehdr->e_shnum)
		return NULL;

	if (ehdr->e_shoff > elf_size ||
	    ehdr->e_shnum > (elf_size - ehdr->e_shoff) / sizeof(*shdrs))
		return NULL;

	if (ehdr->e_shstrndx >= ehdr->e_shnum)
		return NULL;

	/* Bounds-check the section header string table. */
	shdrs = (const elf_shdr_t *)(elf + ehdr->e_shoff);
	shstr = &shdrs[ehdr->e_shstrndx];
	if (shstr->sh_offset > elf_size || shstr->sh_size > elf_size - shstr->sh_offset)
		return NULL;

	strtab = (const char *)(elf + shstr->sh_offset);

	/* Scan section names safely and return the matching section data pointer. */
	for (i = 0; i < ehdr->e_shnum; i++) {
		const char *sec_name;
		size_t max_len;

		if (shdrs[i].sh_name >= shstr->sh_size)
			continue;

		sec_name = strtab + shdrs[i].sh_name;
		max_len = shstr->sh_size - shdrs[i].sh_name;
		if (strnlen(sec_name, max_len) == max_len)
			continue;

		if (strcmp(sec_name, name) != 0)
			continue;

		if (shdrs[i].sh_type == SHT_NOBITS || !shdrs[i].sh_size)
			return NULL;

		if (shdrs[i].sh_offset > elf_size ||
		    shdrs[i].sh_size > elf_size - shdrs[i].sh_offset)
			return NULL;

		*sec_size = shdrs[i].sh_size;
		return elf + shdrs[i].sh_offset;
	}

	return NULL;
}

/* Parse ".sof_codec_info" sections from all modules in a library and register items. */
__cold void llext_manager_register_lib_codecs(const struct lib_manager_mod_ctx *ctx,
					      const struct sof_man_fw_desc *desc)
{
	const struct sof_man_module *mod_array;
	size_t lib_size;
	unsigned int k;

	assert_can_be_cold();

	if (!ctx || !ctx->mod || !desc)
		return;

	/* Compute total manifest image size to guard module ELF offset calculations. */
	mod_array = (const struct sof_man_module *)((const uint8_t *)desc +
						    SOF_MAN_MODULE_OFFSET(0));
	if (size_mul_overflow(desc->header.preload_page_count, PAGE_SZ, &lib_size))
		return;

	/* Extract and register each module's embedded codec capability table. */
	for (k = 0; k < ctx->n_mod; k++) {
		const struct lib_manager_module *mctx = &ctx->mod[k];
		uint32_t entry_index = mctx->start_idx;
		uint32_t next_idx = entry_index + mctx->n_mod;
		size_t mod_offset;
		size_t mod_size;
		const void *sec;
		size_t sec_size = 0;
		int ret;

		if (entry_index >= desc->header.num_module_entries)
			continue;

		/* Compute this module's packed ELF span inside the library image. */
		mod_offset = mod_array[entry_index].segment[LIB_MANAGER_TEXT].file_offset;
		if (mod_offset >= lib_size)
			continue;

		if (next_idx >= desc->header.num_module_entries)
			mod_size = lib_size - mod_offset;
		else
			mod_size = ROUND_UP(mod_array[next_idx].segment[LIB_MANAGER_TEXT].file_offset -
					    mod_offset, PAGE_SZ);

		if (mod_size > lib_size - mod_offset)
			continue;

		/* Look up ".sof_codec_info" inside this module's ELF image. */
		sec = llext_manager_elf_find_section((const uint8_t *)desc -
						     SOF_MAN_ELF_TEXT_OFFSET + mod_offset,
						     mod_size, SOF_CODEC_INFO_SECTION, &sec_size);
		if (!sec || sec_size < sizeof(uint32_t) || (sec_size % sizeof(uint32_t)) != 0)
			continue;

		/* Register encoded 32-bit codec items keyed by the module context pointer. */
		ret = sof_codec_info_add_items(mctx, sec, sec_size / sizeof(uint32_t));
		if (ret < 0)
			LOG_WRN("failed to register codec info for mod %u: %d", k, ret);
	}
}

/* Remove all runtime codec entries belonging to any module in @p ctx. */
__cold void llext_manager_unregister_lib_codecs(const struct lib_manager_mod_ctx *ctx)
{
	unsigned int k;

	assert_can_be_cold();

	if (!ctx || !ctx->mod)
		return;

	for (k = 0; k < ctx->n_mod; k++)
		sof_codec_info_remove(&ctx->mod[k], 0);
}

/* An auxiliary library has been loaded, need to read in its exported symbols */
__cold int llext_manager_add_library(uint32_t module_id)
{
	struct lib_manager_mod_ctx *const ctx = lib_manager_get_mod_ctx(module_id);

	assert_can_be_cold();

	if (ctx->mod) {
		LOG_ERR("module_id: %#x: repeated load!", module_id);
		return -EBUSY;
	}

	const struct sof_man_fw_desc *desc = lib_manager_get_library_manifest(module_id);
	unsigned int i;
	int ret;

	if (!ctx->mod) {
		ret = llext_manager_mod_init(ctx, desc);
		if (ret < 0)
			return ret;
	}

	for (i = 0; i < ctx->n_mod; i++) {
		const struct sof_man_module *mod = lib_manager_get_module_manifest(module_id + i);

		if (mod->type.load_type == SOF_MAN_MOD_TYPE_LLEXT_AUX) {
			const struct sof_man_module_manifest *mod_manifest;
			const struct sof_module_api_build_info *buildinfo;

			ret = llext_manager_link_single(module_id + i, desc, ctx,
							(const void **)&buildinfo, &mod_manifest);
			if (ret < 0)
				return ret;
		}
	}
	ctx->load_type = SOF_MAN_MOD_TYPE_LLEXT;

	llext_manager_register_lib_codecs(ctx, desc);

	return 0;
}

/* Unload all idle LLEXT modules in @p module_id and free their vpages/metadata. */
__cold int llext_manager_remove_library(uint32_t module_id)
{
	struct lib_manager_mod_ctx *const ctx = lib_manager_get_mod_ctx(module_id);
	unsigned int k;

	assert_can_be_cold();

	if (!ctx || !ctx->mod)
		return -ENOENT;

	/* Refuse unloading if any module is still mapped or referenced by dependents. */
	for (k = 0; k < ctx->n_mod; k++) {
		const struct lib_manager_module *mctx = &ctx->mod[k];

		if (mctx->mapped || mctx->n_dependent ||
		    (mctx->llext && mctx->llext->use_count > 1))
			return -EBUSY;
	}

	/* Remove runtime codec capabilities before freeing module descriptors. */
	llext_manager_unregister_lib_codecs(ctx);

	/* Release retained ELF inspection data, LLEXT instances, vpages, and loaders. */
	for (k = 0; k < ctx->n_mod; k++) {
		struct lib_manager_module *mctx = &ctx->mod[k];

		if (mctx->ebl && mctx->llext) {
			int ret = llext_free_inspection_data(&mctx->ebl->loader, mctx->llext);

			if (ret < 0)
				LOG_WRN("llext_free_inspection_data(%u) failed: %d", k, ret);
		}
		if (mctx->llext) {
			int ret = llext_unload(&mctx->llext);

			if (ret < 0)
				LOG_WRN("llext_unload(%u) failed: %d", k, ret);
			mctx->llext = NULL;
		}
		if (mctx->vma.size) {
			vpage_release((void *)mctx->vma.addr);
			mctx->vma.addr = 0;
			mctx->vma.size = 0;
		}
		if (mctx->ebl) {
			rfree(mctx->ebl);
			mctx->ebl = NULL;
		}
	}

	rfree(ctx->mod);
	ctx->mod = NULL;
	ctx->n_mod = 0;

	return 0;
}

bool comp_is_llext(struct comp_dev *comp)
{
	const uint32_t module_id = IPC4_MOD_ID(comp->ipc_config.id);
	const unsigned int base_module_id = LIB_MANAGER_GET_LIB_ID(module_id) <<
		LIB_MANAGER_LIB_ID_SHIFT;
	const struct sof_man_module *mod = lib_manager_get_module_manifest(base_module_id);

	return mod && module_is_llext(mod);
}

static int llext_memory_region_init(void)
{
	int ret;

	/* add a region for loadable libraries */
	ret = adsp_add_virtual_memory_region(CONFIG_LIBRARY_BASE_ADDRESS,
					     CONFIG_LIBRARY_REGION_SIZE,
					     VIRTUAL_REGION_LLEXT_LIBRARIES_ATTR);

	return ret;
}

SYS_INIT(llext_memory_region_init, POST_KERNEL, 1);
