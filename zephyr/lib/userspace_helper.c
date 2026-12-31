// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2025 Intel Corporation. All rights reserved.
//
// Author: Jaroslaw Stelter <jaroslaw.stelter@intel.com>
//	   Adrian Warecki <adrian.warecki@intel.com>

/**
 * \file
 * \brief Zephyr userspace helper functions
 * \authors Jaroslaw Stelter <jaroslaw.stelter@intel.com>
 * \authors Adrian Warecki <adrian.warecki@intel.com>
 */

#include <stdint.h>

#include <rtos/alloc.h>
#include <rtos/sof.h>
#include <sof/kernel/userspace_helper.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/module_adapter/library/userspace_proxy.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/dai.h>
#include <sof/lib/dma.h>

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/app_memory/app_memdomain.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(userspace_helper, CONFIG_SOF_LOG_LEVEL);

#if CONFIG_USERSPACE

K_APPMEM_PARTITION_DEFINE(common_partition);

#ifdef CONFIG_SOF_USERSPACE_LL
K_APPMEM_PARTITION_DEFINE(sysuser_partition);
#endif

struct k_heap *module_driver_heap_init(void)
{
	struct k_heap *mod_drv_heap = rballoc(SOF_MEM_FLAG_USER, sizeof(*mod_drv_heap));

	if (!mod_drv_heap)
		return NULL;

	void *mem = rballoc_align(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, USER_MOD_HEAP_SIZE,
				  CONFIG_MM_DRV_PAGE_SIZE);
	if (!mem) {
		rfree(mod_drv_heap);
		return NULL;
	}

	k_heap_init(mod_drv_heap, mem, USER_MOD_HEAP_SIZE);
	mod_drv_heap->heap.init_mem = mem;
	mod_drv_heap->heap.init_bytes = USER_MOD_HEAP_SIZE;

	return mod_drv_heap;
}

void module_driver_heap_remove(struct k_heap *mod_drv_heap)
{
	if (mod_drv_heap) {
		rfree(mod_drv_heap->heap.init_mem);
		rfree(mod_drv_heap);
	}
}

void *user_stack_allocate(size_t stack_size, uint32_t options)
{
	return k_thread_stack_alloc(stack_size, options & K_USER);
}

int user_stack_free(void *p_stack)
{
	if (!p_stack)
		return 0;
	return k_thread_stack_free(p_stack);
}

int user_memory_attach_common_partition(struct k_mem_domain *dom)
{
	return k_mem_domain_add_partition(dom, &common_partition);
}

#ifdef CONFIG_SOF_USERSPACE_LL
int user_memory_attach_system_user_partition(struct k_mem_domain *dom)
{
	return k_mem_domain_add_partition(dom, &sysuser_partition);
}

int user_access_to_mailbox(struct k_mem_domain *domain, k_tid_t thread_id)
{
	struct k_mem_partition mem_partition;
	int ret;

	/*
	 * Start with mailbox_swregs. This is aligned with mailbox.h
	 * implementation with uncached addressed used for register I/O.
	 */
	mem_partition.start =
		(uintptr_t)sys_cache_uncached_ptr_get((void __sparse_cache *)MAILBOX_SW_REG_BASE);

	BUILD_ASSERT(MAILBOX_SW_REG_SIZE == CONFIG_MMU_PAGE_SIZE);
	mem_partition.size = CONFIG_MMU_PAGE_SIZE;
	mem_partition.attr = K_MEM_PARTITION_P_RW_U_RW;

	ret = k_mem_domain_add_partition(domain, &mem_partition);
	if (ret < 0)
		return ret;

#ifdef CONFIG_IPC_MAJOR_4
	/* HOSTBOX partitions for IPC4 module init parameter block reads.
	 * comp_new_ipc4() accesses MAILBOX_HOSTBOX_BASE directly to get
	 * the module configuration data sent by the host.
	 */
	struct k_mem_partition hostbox_partition;

	/* Uncached HOSTBOX partition */
	hostbox_partition.start =
		(uintptr_t)sys_cache_uncached_ptr_get((void __sparse_cache *)MAILBOX_HOSTBOX_BASE);
	hostbox_partition.size = ROUND_UP(MAILBOX_HOSTBOX_SIZE,
					  CONFIG_MMU_PAGE_SIZE);
	hostbox_partition.attr = K_MEM_PARTITION_P_RO_U_RO;

	ret = k_mem_domain_add_partition(domain, &hostbox_partition);
	if (ret < 0)
		return ret;

	/* Cached HOSTBOX partition, read-only as well: kernel code parses
	 * host payloads in place, so user threads must not be able to change
	 * them. Mapped cached, as in the DP domains, so user threads invalidate
	 * it with ipc4_hostbox_invalidate() before reading a payload.
	 */
	hostbox_partition.start =
		(uintptr_t)sys_cache_cached_ptr_get((void *)MAILBOX_HOSTBOX_BASE);
	hostbox_partition.size = ROUND_UP(MAILBOX_HOSTBOX_SIZE,
					  CONFIG_MMU_PAGE_SIZE);
	hostbox_partition.attr = K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB;

	ret = k_mem_domain_add_partition(domain, &hostbox_partition);
	if (ret < 0)
		return ret;
#else /* CONFIG_IPC_MAJOR_4 */
	/*
	 * Next mailbox_stream (not available in IPC4). Stream access is cached,
	 * so different mapping this time.
	 */
	mem_partition.start =
		(uintptr_t)sys_cache_cached_ptr_get((void *)MAILBOX_STREAM_BASE);
	BUILD_ASSERT(MAILBOX_STREAM_SIZE == CONFIG_MMU_PAGE_SIZE);
	/* size and attr the same as for mailbox_swregs */

	ret = k_mem_domain_add_partition(domain, &mem_partition);
	if (ret < 0)
		return ret;
#endif

	k_mem_domain_add_thread(domain, thread_id);

	return 0;
}

void user_grant_dai_access_all(struct k_thread *thread)
{
	const struct device **devices;
	size_t count;
	size_t i;

	devices = dai_get_device_list(&count);

	for (i = 0; i < count; i++)
		k_thread_access_grant(thread, devices[i]);

	LOG_DBG("Granted DAI access to thread %p for %zu devices", thread, count);
}

void user_grant_dma_access_all(struct k_thread *thread)
{
	const struct dma_info *info = dma_info_get();
	struct sof_dma *d;

	for (d = info->dma_array; d < info->dma_array + info->num_dmas; d++) {
		/* user threads can write dma[], grant the kernel-only device */
		const struct device *dev = sof_dma_kdev(d);

		k_thread_access_grant(thread, dev);
		LOG_DBG("Granted DMA device access: %s to thread %p", dev->name, thread);
	}
}

void pipeline_posn_grant_access(struct k_thread *thread)
{
	/* the kernel-only copy, the user threads can write their pointer */
	k_thread_access_grant(thread, sof_get()->pipeline_posn_mutex);
}

void user_grant_uaol_access_all(struct k_thread *thread)
{
#ifdef CONFIG_UAOL_INTEL_ADSP
#define UAOL_GRANT(node) k_object_access_grant(DEVICE_DT_GET(node), thread);
	DT_FOREACH_STATUS_OKAY(intel_adsp_uaol, UAOL_GRANT)
#undef UAOL_GRANT
	LOG_DBG("Granted UAOL access to thread %p", thread);
#endif
}

#endif /* CONFIG_SOF_USERSPACE_LL */

#else /* CONFIG_USERSPACE */

void *user_stack_allocate(size_t stack_size, uint32_t options)
{
	/* allocate stack - must be aligned and cached so a separate alloc */
	stack_size = K_KERNEL_STACK_LEN(stack_size);
	void *p_stack = rballoc_align(SOF_MEM_FLAG_USER, stack_size, Z_KERNEL_STACK_OBJ_ALIGN);

	return p_stack;
}

int user_stack_free(void *p_stack)
{
	rfree(p_stack);
	return 0;
}

void module_driver_heap_remove(struct k_heap *mod_drv_heap)
{ }

#endif /* CONFIG_USERSPACE */
