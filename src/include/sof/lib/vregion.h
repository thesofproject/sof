// SPDX-License-Identifier: BSD-3-Clause
// Copyright(c) 2025 Intel Corporation.

/**
 * @file sof/lib/vregion.h
 * @brief Pre-allocated contiguous virtual memory region allocator (lifetime vs interim).
 * @ingroup memory_api
 */

#ifndef __SOF_LIB_VREGION_H__
#define __SOF_LIB_VREGION_H__

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sof/compiler_attributes.h>

#ifdef __cplusplus
extern "C" {
#endif

/** \addtogroup memory_api
 *  @{
 */

/**
 * @brief Virtual region descriptor managing lifetime and interim heap partitions.
 */
struct vregion;
struct k_thread;

/**
 * @brief Memory allocation modes within a virtual memory region.
 *
 * Distinguishes lifetime allocations (bound to pipeline topology, cannot be freed until teardown)
 * from interim allocations (dynamically created and released during runtime operations).
 */
enum vregion_mem_type {
	/** @brief Interim allocation that can be freed dynamically (e.g. large config set/get, controls). */
	VREGION_MEM_TYPE_INTERIM,
	/** @brief Lifetime allocation that persists until region destruction (e.g. topology, module instances). */
	VREGION_MEM_TYPE_LIFETIME,
	/** @brief Invalid memory type indicating initialization error or exhaustion. */
	VREGION_MEM_TYPE_INVALID,
};

/**
 * @brief The interim heap of the region is run by the user threads that use it.
 *
 * vregion_set_interim() then only reserves the interim range, and the kernel
 * neither allocates from nor frees to that range. The users get the range
 * with vregion_interim_get() and run their own allocator on it, see
 * vregion_user_heap_add(). Only with CONFIG_SOF_VREGION_USER_HEAP.
 */
#define VREGION_FLAG_USER_HEAP	(1U << 0)

/**
 * @brief The interim heap of the region is run by its owner thread.
 *
 * Like VREGION_FLAG_USER_HEAP, but the heap is only for the owner of the
 * region, the DP thread of its module, see vregion_owner_set(), which gets
 * the range with vregion_interim_get(). Only with
 * CONFIG_SOF_VREGION_OWNER_HEAP.
 */
#define VREGION_FLAG_OWNER_HEAP	(1U << 1)

/** @brief Caller classes for vregion_interim_get_caller(). */
enum vregion_caller {
	VREGION_CALLER_KERNEL,	/**< kernel code */
	VREGION_CALLER_INFRA,	/**< the LL and IPC user threads */
	VREGION_CALLER_OWNER,	/**< the owner thread of the region */
};

/**
 * @brief Usage counters of a user-mode interim heap.
 *
 * At the start of the interim range of a region with VREGION_FLAG_USER_HEAP
 * or VREGION_FLAG_OWNER_HEAP.
 * Maintained by the user threads, so the kernel only copies them as numbers.
 */
struct vregion_user_heap_stats {
	size_t allocated_bytes;		/**< usable bytes allocated now */
	size_t max_allocated_bytes;	/**< peak of allocated_bytes */
	unsigned int fail_count;	/**< failed allocations */
};

#if CONFIG_SOF_VREGIONS

/**
 * @brief Create a new virtual region instance.
 *
 * Create a new virtual region instance with specified memory size.
 * Allocations start in LIFETIME mode.
 *
 * @param[in] memsize Total size of the virtual region memory in bytes.
 * @return Pointer to the new virtual region instance, or NULL on failure.
 */
struct vregion *vregion_create(size_t memsize);

/**
 * @brief Create and map a new virtual region instance accessible by user-space domains.
 *
 * Allocates contiguous virtual memory and configures memory protection domain permissions.
 *
 * @param[out] vreg_start Output pointer receiving the virtual start address of the region.
 * @param[in,out] vreg_size Input pointer specifying the requested size in bytes (must be non-zero);
 *                          updated on return with the actual mapped size in bytes.
 * @param[in] flags VREGION_FLAG_* flags.
 * @return Pointer to the allocated virtual region instance, or NULL on failure.
 */
__syscall struct vregion *vregion_create_map(uintptr_t *vreg_start, size_t *vreg_size,
					     uint32_t flags);

/**
 * @brief Switch virtual region allocations to interim mode.
 *
 * After this call, all allocations from this vregion will use the interim
 * heap. The interim heap is created lazily from remaining lifetime space.
 * Multiple calls are allowed but log a warning.
 *
 * @param[in] vr Pointer to the virtual region instance.
 */
__syscall void vregion_set_interim(struct vregion *vr);

/**
 * @brief Record the user thread that owns a virtual region.
 *
 * Kernel code only. The owner is the DP thread of the module that the region
 * belongs to. It may use the region through the vregion system calls, see
 * vregion_owner_check(). The owner is kept in the kernel-only struct vregion.
 *
 * @param[in] vr Pointer to the virtual region instance, may be NULL.
 * @param[in] thread The owner thread, or NULL to clear the owner.
 */
void vregion_owner_set(struct vregion *vr, struct k_thread *thread);

/**
 * @brief Copy the telemetry counters of the user-mode interim heap of a region.
 *
 * Only in a system call of a user thread that maps the region, as kernel
 * threads must not access the region memory. Skipped if the region is busy.
 *
 * @param[in] vr Pointer to the virtual region instance, may be NULL.
 */
#if CONFIG_SOF_TELEMETRY_VREGION
void vregion_tel_sample(struct vregion *vr);
#else
static inline void vregion_tel_sample(struct vregion *vr) {}
#endif

/**
 * @brief Get the interim range of a virtual region with VREGION_FLAG_USER_HEAP
 *	  or VREGION_FLAG_OWNER_HEAP.
 *
 * Only the LL and IPC user threads get the range of a VREGION_FLAG_USER_HEAP
 * region, and only the owner thread that of a VREGION_FLAG_OWNER_HEAP region.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[out] start Start address of the interim range (cached alias).
 * @param[out] size Size of the interim range in bytes.
 * @return 0 on success, -EAGAIN before vregion_set_interim(), -ENOMEM if no
 *	   interim range was left, -EPERM if the interim heap of vr is run by
 *	   the kernel.
 */
__syscall int vregion_interim_get(struct vregion *vr, uintptr_t *start, size_t *size);

/**
 * @brief vregion_interim_get() for a given class of caller.
 *
 * Kernel code only, for the system call validator.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[out] start Start address of the interim range (cached alias).
 * @param[out] size Size of the interim range in bytes.
 * @param[in] caller Class of the caller.
 * @return As vregion_interim_get(), -EPERM if @p caller may not run the heap.
 */
int vregion_interim_get_caller(struct vregion *vr, uintptr_t *start, size_t *size,
			       enum vregion_caller caller);

/**
 * @brief Increment virtual region's user count.
 *
 * The creator of the virtual region is its first user, for any additional users
 * increment the region's use-count.
 *
 * @param[in] vr Pointer to the virtual region instance to release.
 * @return struct vregion* Pointer to the virtual region instance.
 */
__syscall struct vregion *vregion_get(struct vregion *vr);

/**
 * @brief Decrement virtual region's user count or destroy it.
 *
 * Decrement virtual region's user count, when it reaches 0 free all associated
 * resources.
 *
 * @param[in] vr Pointer to the virtual region instance to release.
 * @return struct vregion* Pointer to the virtual region instance or NULL if it has been destroyed.
 */
__syscall struct vregion *vregion_put(struct vregion *vr);

/**
 * @brief Allocate aligned memory from the specified virtual region.
 *
 * Allocate aligned memory from the specified virtual region using the
 * current allocation mode (lifetime or interim).
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @param[in] alignment Alignment of memory to allocate in bytes.
 * @return void* Pointer to the allocated memory, or NULL on failure.
 */
__syscall void *vregion_alloc_align(struct vregion *vr, size_t size, size_t alignment);

/**
 * @brief Allocate aligned coherent (uncached) memory from the specified virtual region.
 * @param[in,out] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @param[in] alignment Alignment of memory to allocate in bytes.
 * @return Pointer to the allocated coherent memory, or NULL on failure.
 */
__syscall void *vregion_alloc_coherent_align(struct vregion *vr, size_t size, size_t alignment);

/**
 * @brief Allocate memory from the specified virtual region.
 *
 * @param[in,out] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @return Pointer to the allocated memory, or NULL on failure.
 */
static inline void *vregion_alloc(struct vregion *vr, size_t size)
{
	return vregion_alloc_align(vr, size, 0);
}

/**
 * @brief Allocate naturally aligned coherent (uncached) memory from the specified virtual region.
 * @param[in,out] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @return Pointer to the allocated coherent memory, or NULL on failure.
 */
static inline void *vregion_alloc_coherent(struct vregion *vr, size_t size)
{
	return vregion_alloc_coherent_align(vr, size, 0);
}

/**
 * @brief Free memory allocated from the specified virtual region.
 *
 * Free memory previously allocated from the specified virtual region.
 *
 * @param[in,out] vr Pointer to the virtual region instance.
 * @param[in,out] ptr Pointer to the memory to free.
 */
__syscall void vregion_free(struct vregion *vr, void *ptr);

/**
 * @brief Log virtual region memory usage.
 *
 * @param[in] vr Pointer to the virtual region instance.
 */
void vregion_info(struct vregion *vr);

/**
 * @brief Retrieve virtual region memory base address and size.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[out] size Output pointer receiving total region size in bytes.
 * @param[out] start Output pointer receiving starting virtual address.
 */
void vregion_mem_info(struct vregion *vr, size_t *size, uintptr_t *start);

/**
 * @brief Validate a virtual region handle passed by a user thread and pin it.
 *
 * For system call validators only. Kills the calling thread if vr is not a
 * live vregion, or if the caller has no access to the region memory. On
 * success vr stays allocated until vregion_unpin(), even if all its
 * references are dropped meanwhile. A pin is not a reference: it is counted
 * separately, so vregion_put() calls of other threads can not consume it.
 *
 * @param[in] vr Pointer to virtual region instance to verify.
 * @return True if vr was pinned, false if vr is NULL.
 */
bool vregion_verify_pin(struct vregion *vr);

/**
 * @brief Check the caller of a vregion system call.
 *
 * For system call validators, on a vregion pinned with vregion_verify_pin().
 * Passes for the LL and IPC user threads and for the owner thread of vr, see
 * vregion_owner_set(). Unpins vr and kills any other caller.
 *
 * @param[in] vr Pinned virtual region instance.
 * @return True for the LL and IPC user threads, false for the owner, which
 *	   may only use the lifetime allocator.
 */
bool vregion_owner_check(struct vregion *vr);

/**
 * @brief Allocate from the lifetime allocator of a virtual region only.
 *
 * Kernel code only, for the owner thread of the region. Never allocates from
 * the interim heap, which the kernel may run on the region memory.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @param[in] alignment Alignment of memory to allocate in bytes.
 * @param[in] coherent Return the uncached alias, as vregion_alloc_coherent_align().
 * @return Pointer to the allocated memory, or NULL on failure.
 */
void *vregion_lifetime_alloc_align(struct vregion *vr, size_t size, size_t alignment,
				   bool coherent);

/**
 * @brief Free to the lifetime allocator of a virtual region only.
 *
 * Kernel code only, for the owner thread of the region. Refuses pointers in
 * the interim range.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] ptr Pointer to the memory to free.
 */
void vregion_lifetime_free(struct vregion *vr, void *ptr);

/**
 * @brief Release a pin taken with vregion_verify_pin().
 *
 * Frees vr if this was the last pin and no references are left.
 *
 * @param[in] vr Pinned virtual region instance.
 */
void vregion_unpin(struct vregion *vr);

/**
 * @brief Take a reference to a pinned virtual region.
 *
 * @param[in] vr Pinned virtual region instance.
 * @return False if vr has no references left, so it can not be revived.
 */
bool vregion_pinned_get(struct vregion *vr);

/**
 * @brief Drop a reference to a pinned virtual region.
 *
 * Never frees vr: that is left to vregion_unpin().
 *
 * @param[in] vr Pinned virtual region instance.
 * @return References left, or -EINVAL if vr had none to drop.
 */
int vregion_pinned_put(struct vregion *vr);

#if CONFIG_SOF_VREGION_USER_HEAP

/**
 * @brief Set up the user-mode interim heap of a region.
 *
 * For a region with VREGION_FLAG_USER_HEAP, after vregion_set_interim(). In
 * the LL or IPC user thread only: initialises the heap in the interim range
 * and makes vregion_user_alloc_align() and the other vregion_user_*()
 * functions use it in user mode.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @return 0 on success or a negative error code.
 */
int vregion_user_heap_add(struct vregion *vr);

/**
 * @brief Stop using the user-mode interim heap of a region.
 *
 * Call before dropping the last reference that allocates from the region.
 * Later frees of its interim memory go to the kernel, which refuses them.
 *
 * @param[in] vr Pointer to the virtual region instance.
 */
void vregion_user_heap_remove(struct vregion *vr);

/**
 * @brief Get the usage counters of the user-mode interim heap of a region.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[out] stats Usage counters.
 * @return 0 on success, -ENOENT if vr has no user-mode heap.
 */
int vregion_user_heap_stats_get(struct vregion *vr, struct vregion_user_heap_stats *stats);

/**
 * @brief Allocate aligned memory from a region.
 *
 * In user mode, from the user-mode interim heap of vr, if it has one. Else
 * the same as vregion_alloc_align().
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @param[in] alignment Alignment of memory to allocate in bytes.
 * @return Pointer to the allocated memory, or NULL on failure.
 */
void *vregion_user_alloc_align(struct vregion *vr, size_t size, size_t alignment);

/**
 * @brief Allocate aligned coherent (uncached) memory from a region.
 *
 * In user mode, from the user-mode interim heap of vr, if it has one. Else
 * the same as vregion_alloc_coherent_align().
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] size Size of memory to allocate in bytes.
 * @param[in] alignment Alignment of memory to allocate in bytes.
 * @return Pointer to the allocated coherent memory, or NULL on failure.
 */
void *vregion_user_alloc_coherent_align(struct vregion *vr, size_t size, size_t alignment);

/**
 * @brief Free memory allocated from a region.
 *
 * In user mode, to the user-mode interim heap of vr, if ptr is in it. Else
 * the same as vregion_free().
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] ptr Pointer to the memory to free.
 */
void vregion_user_free(struct vregion *vr, void *ptr);

#if CONFIG_SOF_BOOT_TEST_STANDALONE
struct sys_heap;
struct sys_mutex;

/**
 * @brief Get the allocator state of the user-mode heap of a region, for tests.
 * @param[in] vr Pointer to the virtual region instance.
 * @param[out] heap The heap, in the region memory, or NULL if vr has no heap.
 * @param[out] lock The lock of all user-mode region heaps, in LL memory.
 */
void vregion_user_heap_test_get(struct vregion *vr, struct sys_heap **heap,
				struct sys_mutex **lock);
#endif

#else

static inline int vregion_user_heap_add(struct vregion *vr)
{
	return 0;
}
static inline void vregion_user_heap_remove(struct vregion *vr) {}
static inline int vregion_user_heap_stats_get(struct vregion *vr,
					      struct vregion_user_heap_stats *stats)
{
	return -ENOENT;
}
static inline void *vregion_user_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	return vregion_alloc_align(vr, size, alignment);
}
static inline void *vregion_user_alloc_coherent_align(struct vregion *vr, size_t size,
						      size_t alignment)
{
	return vregion_alloc_coherent_align(vr, size, alignment);
}
static inline void vregion_user_free(struct vregion *vr, void *ptr)
{
	vregion_free(vr, ptr);
}

#endif /* CONFIG_SOF_VREGION_USER_HEAP */

#include <zephyr/syscalls/vregion.h>

#else

struct vregion {
	unsigned int use_count;
};

static inline struct vregion *vregion_create(size_t memsize)
{
	return NULL;
}
static inline struct vregion *vregion_create_map(uintptr_t *vreg_start, size_t *vreg_size,
						 uint32_t flags)
{
	return NULL;
}
static inline void vregion_set_interim(struct vregion *vr) {}
static inline void vregion_owner_set(struct vregion *vr, struct k_thread *thread) {}
static inline void vregion_tel_sample(struct vregion *vr) {}
static inline int vregion_interim_get(struct vregion *vr, uintptr_t *start, size_t *size)
{
	return -EPERM;
}
static inline struct vregion *vregion_get(struct vregion *vr)
{
	return vr;
}
static inline struct vregion *vregion_put(struct vregion *vr)
{
	return vr;
}
static inline void *vregion_alloc(struct vregion *vr, size_t size)
{
	return NULL;
}
static inline void *vregion_alloc_coherent(struct vregion *vr, size_t size)
{
	return NULL;
}
static inline void *vregion_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	return NULL;
}
static inline void *vregion_alloc_coherent_align(struct vregion *vr, size_t size,
						 size_t alignment)
{
	return NULL;
}
static inline void vregion_free(struct vregion *vr, void *ptr) {}
static inline void vregion_info(struct vregion *vr) {}
static inline void vregion_mem_info(struct vregion *vr, size_t *size, uintptr_t *start)
{
	if (size)
		*size = 0;
}
static inline int vregion_user_heap_add(struct vregion *vr)
{
	return 0;
}
static inline void vregion_user_heap_remove(struct vregion *vr) {}
static inline int vregion_user_heap_stats_get(struct vregion *vr,
					      struct vregion_user_heap_stats *stats)
{
	return -ENOENT;
}
static inline void *vregion_user_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	return NULL;
}
static inline void *vregion_user_alloc_coherent_align(struct vregion *vr, size_t size,
						      size_t alignment)
{
	return NULL;
}
static inline void vregion_user_free(struct vregion *vr, void *ptr) {}
static inline bool vregion_verify_pin(struct vregion *vr) { return false; }
static inline bool vregion_owner_check(struct vregion *vr) { return false; }
static inline void *vregion_lifetime_alloc_align(struct vregion *vr, size_t size,
						 size_t alignment, bool coherent)
{
	return NULL;
}
static inline void vregion_lifetime_free(struct vregion *vr, void *ptr) {}
static inline void vregion_unpin(struct vregion *vr) {}
static inline bool vregion_pinned_get(struct vregion *vr) { return false; }
static inline int vregion_pinned_put(struct vregion *vr) { return -EINVAL; }

#endif /* CONFIG_SOF_VREGIONS */

/** @}*/

#ifdef __cplusplus
}
#endif

#endif /* __SOF_LIB_VREGION_H__ */
