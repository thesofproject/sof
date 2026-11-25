/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2024 Intel Corporation. All rights reserved.
 *
 * Author: Jyri Sarha <jyri.sarha@linux.intel.com>
 */

/**
 * @file sof/lib/fast-get.h
 * @brief Dynamic SRAM staging and cache mechanisms for cold DRAM-resident modules.
 * @ingroup memory_api
 */

#ifndef __SOF_LIB_FAST_GET_H__
#define __SOF_LIB_FAST_GET_H__

#include <stddef.h>

/** \addtogroup memory_api
 *  @{
 */

struct k_mem_domain;
struct mod_alloc_ctx;
struct processing_module;

#if CONFIG_MM_DRV
/**
 * With user space, copies up to this size are private to each user, larger
 * ones are page aligned and shared.
 */
#define FAST_GET_MAX_COPY_SIZE (CONFIG_MM_DRV_PAGE_SIZE / 2)
#endif

/*
 * When built for SOF, fast_get() and fast_put() are only needed when DRAM
 * storage and execution is enabled (CONFIG_COLD_STORE_EXECUTE_DRAM=y), but not
 * when building LLEXT extensions (!defined(LL_EXTENSION_BUILD)), using Zephyr
 * SDK (CONFIG_LLEXT_TYPE_ELF_RELOCATABLE=n while
 * CONFIG_LLEXT_TYPE_ELF_SHAREDLIB=y).
 * For unit-testing full versions of fast_get() and fast_put() are checked by
 * test/ztest/unit/fast-get/
 */
#if (CONFIG_COLD_STORE_EXECUTE_DRAM &&					\
	(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE || !defined(LL_EXTENSION_BUILD))) || \
	!CONFIG_SOF_FULL_ZEPHYR_APPLICATION
/* fast_get() stages copies, and the user-thread variants are system calls */
#define FAST_GET_STAGED 1

/**
 * @brief Stage DRAM-resident code or data into fast SRAM for execution.
 * @param[in,out] alloc Pointer to allocation context.
 * @param[in] dram_ptr Pointer to source data resident in DRAM.
 * @param[in] size Size in bytes to stage.
 * @return Pointer to staged SRAM memory, or NULL on allocation failure.
 */
const void *fast_get(struct mod_alloc_ctx *alloc, const void * const dram_ptr, size_t size);

/**
 * @brief Release fast SRAM memory previously allocated by fast_get().
 * @param[in,out] alloc Pointer to allocation context.
 * @param[in,out] mdom Pointer to memory domain. Can be NULL for kernel threads or small allocations
 *                     (<= FAST_GET_MAX_COPY_SIZE); required for large userspace staging buffers to
 *                     remove the partition and prevent memory domain partition leaks.
 * @param[in,out] sram_ptr Pointer to staged SRAM memory to release.
 */
void fast_put(struct mod_alloc_ctx *alloc, struct k_mem_domain *mdom, const void *sram_ptr);

#if CONFIG_SOF_USERSPACE_LL
/**
 * @brief Get a read-only copy of DRAM data for an LL user thread.
 *
 * The copy is in the fast_get area of the LL memory region and shared by
 * all users of the same data. Only threads in the LL memory domain may
 * call this.
 * @param[in] dram_ptr Pointer to source data resident in DRAM.
 * @param[in] size Size in bytes to copy.
 * @return Pointer to the cached alias of the copy, or NULL on failure,
 *	   for example when the area is full.
 */
__syscall const void *fast_get_ll(const void *dram_ptr, size_t size);

/**
 * @brief Release a copy from fast_get_ll().
 * @param[in] sram_ptr Pointer returned by fast_get_ll().
 */
__syscall void fast_put_ll(const void *sram_ptr);
#endif

#if CONFIG_SOF_VREGION_OWNER_HEAP
/**
 * @brief Get a shared read-only copy of DRAM data for the DP thread of a module.
 *
 * For copies larger than FAST_GET_MAX_COPY_SIZE, which are page aligned and
 * shared by all users. Smaller copies are private, the DP thread makes them
 * in its own memory. Only the DP thread of @p mod may call this. The
 * reference is kept in the kernel record of the DP task, and the task free
 * releases it if the DP thread does not.
 *
 * @param[in] mod Module of the calling DP thread.
 * @param[in] dram_ptr Pointer to source data resident in DRAM.
 * @param[in] size Size in bytes to copy.
 * @return Pointer to the copy, mapped read-only for the DP thread, or NULL.
 */
__syscall const void *fast_get_dp(struct processing_module *mod, const void *dram_ptr,
				  size_t size);

/**
 * @brief Release a copy from fast_get_dp().
 * @param[in] mod Module of the calling DP thread.
 * @param[in] sram_ptr Pointer returned by fast_get_dp().
 * @return 0 on success, -EINVAL if the DP task holds no reference to it.
 */
__syscall int fast_put_dp(struct processing_module *mod, const void *sram_ptr);
#endif

#if CONFIG_SOF_USERSPACE_LL || CONFIG_SOF_VREGION_OWNER_HEAP
#include <zephyr/syscalls/fast-get.h>
#endif
#else
/* the data is used in place */
#define FAST_GET_STAGED 0

static inline const void *fast_get(struct mod_alloc_ctx *alloc, const void * const dram_ptr,
				   size_t size)
{
	return dram_ptr;
}
static inline void fast_put(struct mod_alloc_ctx *alloc, struct k_mem_domain *mdom,
			    const void *sram_ptr) {}
static inline const void *fast_get_ll(const void *dram_ptr, size_t size)
{
	return dram_ptr;
}
static inline void fast_put_ll(const void *sram_ptr) {}
static inline const void *fast_get_dp(struct processing_module *mod, const void *dram_ptr,
				      size_t size)
{
	return dram_ptr;
}
static inline int fast_put_dp(struct processing_module *mod, const void *sram_ptr)
{
	return 0;
}
#endif

/** @}*/

#endif /* __SOF_LIB_FAST_GET_H__ */
