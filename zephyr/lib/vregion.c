// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2025 Intel Corporation.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#include <errno.h>
#include <limits.h>
#include <sys/types.h>
#include <zephyr/init.h>
#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/logging/log.h>
#if CONFIG_SOF_VREGION_USER_HEAP || CONFIG_SOF_VREGION_OWNER_HEAP
#include <zephyr/internal/syscall_handler.h>
#endif
#include <sof/kernel/lib/vpage.h>
#include <sof/lib/vregion.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/lib/alloc.h>
#include <sof/common.h>
#include <sof/lib/cold.h>
#include <sof/schedule/ll_schedule_domain.h>

LOG_MODULE_REGISTER(vregion, CONFIG_SOF_LOG_LEVEL);

/*
 * Pre Allocated Contiguous Virtual Memory Region Allocator
 *
 * This allocator manages a pre-allocated virtual memory region that uses the
 * virtual page allocator to allocate and free memory pages.
 *
 * It is designed for use cases where a contiguous virtual memory region
 * is required, such as for batched allocation of audio pipelines and modules.
 *
 * New pipelines will create a new virtual region and will specify the size of the region
 * which can be divided into multiple areas for different allocation lifetimes, permissions
 * and sharing requirements.
 *
 * Advantages:
 *
 * 1) Contiguous virtual memory region for easier management and tracking of
 *    pipeline & DP module memory. i.e. we just need to track the vregion pointer.
 * 2) Reduced fragmentation and better cache utilization by using a simple linear
 *    allocator for lifetime objects.
 *
 * Note: Software must pass in the size of the region areas at pipeline creation time.
 */

/**
 * @brief virtual region memory structure.
 *
 * This structure represents a virtual memory region, which includes
 * information about the base address, size, and allocation status
 * of the region.
 *
 * Currently the virtual region memory can be partitioned into two areas on
 * page-aligned boundaries:
 *
 * 1. Interim Heap: An interim memory area used for multiple temporary
 *    allocations and frees over the lifetime of the audio processing pipeline.
 *    E.g. for module kcontrol derived allocations.
 *
 * 2. Lifetime Allocator: A simple incrementing allocator used for long-term
 *    static allocations that persist for the lifetime of the audio processing
 *    pipeline. This allocator compresses allocations for better cache
 *    utilization.
 *
 * More types can be added in the future.
 *
 * The kernel should run the interim heap only if the region memory is
 * kernel-only or mapped into one user domain, such as the domain of a DP
 * module. With VREGION_FLAG_USER_HEAP, used for the pipeline regions that the
 * LL and IPC user threads share, and VREGION_FLAG_OWNER_HEAP, used for the
 * region of a DP module, the kernel only reserves the interim range and keeps
 * its bounds here. The users, or the DP thread of the module, run their own
 * allocator on it, see vregion_user.c, and the kernel neither parses nor uses
 * the range.
 *
 * With user-space LL, vregion_create_map() maps every region into the LL
 * memory domain, so the system call refuses to create a region without one
 * of the flags.
 *
 *  * TODO: Pipeline/module reset() could reset the dynamic heap.
 */

 /* linear heap used for lifetime allocations */
struct vlinear_heap {
	uint8_t *base;		/* base address of linear allocator */
	uint8_t *ptr;		/* current alloc pointer */
	size_t size;		/* size of linear allocator in bytes */
	size_t used;		/* used bytes in linear allocator */
	int free_count;		/* number of frees - tuning only */
};

/* zephyr k_heap for interim allocations. TODO: make lockless for improved performance */
struct interim_heap {
	struct k_heap heap;
};

/* Main vregion context, see above intro for more details.
 * TODO: Add support to flag which heaps should have their contexts saved and restored.
 */
struct vregion {
	sys_dnode_t node;		/* entry in vregion_list */

	/* region context */
	uint8_t *base;			/* base address of entire region */
	size_t size;			/* size of whole region in bytes */
	unsigned int pages;		/* size of whole region in pages */
	struct k_mutex lock;		/* protect vregion heaps, use-count and pins */
	unsigned int use_count;		/* references held by kernel and user code */
	unsigned int pins;		/* system calls in progress, see vregion_verify_pin() */
	struct k_mem_domain *domain;
	struct k_thread *owner;		/* DP thread of the module, see vregion_owner_set() */

	/* current allocation mode */
	enum vregion_mem_type type;	/* LIFETIME at creation, switch to INTERIM */
	bool interim_pending;		/* vregion_set_interim() called, heap not yet created */
	uint32_t flags;			/* VREGION_FLAG_* */

	/* interim range, set when switching to INTERIM */
	uint8_t *interim_base;
	size_t interim_size;

	/* interim heap, not used with VREGION_FLAG_USER_HEAP */
	struct interim_heap interim;	/* interim heap */

	/* lifetime heap */
	struct vlinear_heap lifetime;	/* lifetime linear heap */
};

/*
 * The flags of the regions whose interim heap the users run, see
 * vregion_user.c. The kernel only reserves their interim range.
 */
#define VREGION_USER_RUN	(VREGION_FLAG_USER_HEAP | VREGION_FLAG_OWNER_HEAP)

/*
 * Kernel-only list of live vregions. System call validators look up the
 * vregion pointers passed by user threads here, so that a forged pointer
 * to some other kernel-only memory is never treated as a vregion.
 * Lock order: vregion_list_lock, then vr->lock.
 */
static sys_dlist_t vregion_list = SYS_DLIST_STATIC_INIT(&vregion_list);
static K_MUTEX_DEFINE(vregion_list_lock);

#ifdef CONFIG_SOF_TELEMETRY_VREGION
static struct vregion *tel_vregions[SOF_TEL_MAX_VREGIONS];
static struct sof_tel_vregion_info tel_vregion_snap[SOF_TEL_MAX_VREGIONS];
static uint16_t tel_vregions_created;

/*
 * The counters of a user-mode heap are in the region memory, which kernel
 * threads such as the telemetry work must not access: that leaves kernel-ring
 * DTLB entries, on which the user threads of the same core then fault. So
 * read them only in the system calls of the user threads, which map the
 * region, and keep the last values otherwise.
 */
static bool vregion_tel_user_readable(void)
{
#if CONFIG_SOF_VREGION_USER_HEAP || CONFIG_SOF_VREGION_OWNER_HEAP
	return k_is_in_user_syscall();
#else
	return false;
#endif
}

/* @prev: the last info of vr, for the values that can not be read now, or NULL */
static void vregion_tel_fill_info(struct vregion *vr, struct sof_tel_vregion_info *info,
				  const struct sof_tel_vregion_info *prev)
{
	memset(info, 0, sizeof(*info));
	info->base_va = (uint32_t)POINTER_TO_UINT(vr->base);
	info->total_pages = (uint16_t)vr->pages;
	info->use_count = (uint8_t)MIN(vr->use_count, UINT8_MAX);
	info->type_and_flags = (uint8_t)vr->type;
	info->lifetime_size_bytes = (uint32_t)vr->lifetime.size;
	info->lifetime_used_bytes = (uint32_t)MIN(vr->lifetime.used, vr->lifetime.size);
	info->lifetime_free_count = (uint16_t)MIN(vr->lifetime.free_count, UINT16_MAX);
	if (vr->type == VREGION_MEM_TYPE_INTERIM && vr->flags & VREGION_USER_RUN &&
	    vregion_tel_user_readable()) {
		/* user-writable counters at the start of the range, only copied as numbers */
		const volatile struct vregion_user_heap_stats *stats =
			sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)
						   vr->interim_base);
		size_t allocated = MIN(stats->allocated_bytes, vr->interim_size);

		info->interim_alloc_bytes = (uint32_t)allocated;
		info->interim_free_kb = (uint16_t)((vr->interim_size - allocated) >> 10);
	} else if (vr->type == VREGION_MEM_TYPE_INTERIM && vr->flags & VREGION_USER_RUN && prev) {
		info->interim_alloc_bytes = prev->interim_alloc_bytes;
		info->interim_free_kb = prev->interim_free_kb;
	}
#if CONFIG_SYS_HEAP_RUNTIME_STATS
	if (vr->type == VREGION_MEM_TYPE_INTERIM && !(vr->flags & VREGION_USER_RUN) &&
	    vr->interim.heap.heap.heap) {
		struct sys_memory_stats stats = { 0 };
		int ret = sys_heap_runtime_stats_get(&vr->interim.heap.heap, &stats);

		if (ret == 0) {
			info->interim_alloc_bytes = (uint32_t)stats.allocated_bytes;
			info->interim_free_kb = (uint16_t)(stats.free_bytes >> 10);
		}
	}
#endif
}

/* Must be called while vr->lock is held (or during creation before vr is published) */
static void vregion_tel_sync_locked(struct vregion *vr)
{
	struct sof_tel_vregion_info info;

	for (int i = 0; i < SOF_TEL_MAX_VREGIONS; i++) {
		if (tel_vregions[i] == vr) {
			vregion_tel_fill_info(vr, &info, &tel_vregion_snap[i]);
			tel_vregion_snap[i] = info;
			break;
		}
	}
}

static void vregion_tel_register(struct vregion *vr)
{
	struct sof_tel_vregion_info info;

	vregion_tel_fill_info(vr, &info, NULL);
	tel_vregions_created++;
	for (int i = 0; i < SOF_TEL_MAX_VREGIONS; i++) {
		if (!tel_vregions[i]) {
			tel_vregions[i] = vr;
			tel_vregion_snap[i] = info;
			break;
		}
	}
	telemetry_notify_vregion_change();
}

static void vregion_tel_unregister(struct vregion *vr)
{
	for (int i = 0; i < SOF_TEL_MAX_VREGIONS; i++) {
		if (tel_vregions[i] == vr) {
			tel_vregions[i] = NULL;
			memset(&tel_vregion_snap[i], 0, sizeof(tel_vregion_snap[i]));
			break;
		}
	}
	telemetry_notify_vregion_change();
}
#else
static inline void vregion_tel_sync_locked(struct vregion *vr) { (void)vr; }
static inline void vregion_tel_register(struct vregion *vr) { (void)vr; }
static inline void vregion_tel_unregister(struct vregion *vr) { (void)vr; }
#endif

/**
 * @brief Create a new virtual region instance.
 *
 * Create a new VIRTUAL REGION instance with specified memory size.
 * Allocations start in LIFETIME mode.
 *
 * @param[in] memsize Total size of the virtual region memory.
 * @return struct vregion* Pointer to the new virtual region instance, or NULL on failure.
 */
__cold struct vregion *vregion_create(size_t memsize)
{
	struct vregion *vr;
	unsigned int pages;
	size_t total_size;
	uint8_t *vregion_base;

	assert_can_be_cold();

	if (!memsize) {
		LOG_ERR("error: invalid vregion memsize %zu", memsize);
		return NULL;
	}

	/*
	 * Align up the memory size to nearest page. Lifetime
	 * allocations growing upward from the base. The interim
	 * k_heap is created lazily from the remaining space when
	 * initialization phase is ready.
	 */
	total_size = ROUND_UP(memsize, CONFIG_MM_DRV_PAGE_SIZE);

	/*
	 * allocate vregion metadata separately to keep it inaccessible to the
	 * user. The vregion is created on the DP module's own core but is
	 * later read/written from other cores too (e.g. buffer_new() on the
	 * IPC core routes through it for buffers connecting to this module),
	 * so it must be coherent - plain cached memory left writes from the
	 * creating core invisible to other cores without an explicit flush.
	 */
	vr = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT, sizeof(*vr));
	if (!vr)
		return NULL;

	/* allocate pages for vregion */
	pages = total_size / CONFIG_MM_DRV_PAGE_SIZE;
	vregion_base = vpage_alloc(pages);
	if (!vregion_base) {
		rfree(vr);
		return NULL;
	}

	/* init vregion */
	vr->base = vregion_base;
	vr->size = total_size;
	vr->pages = pages;
	vr->domain = NULL;
	vr->owner = NULL;

	/* lifetime linear allocator starts at the beginning of the vregion memory */
	vr->lifetime.base = vregion_base;
	vr->lifetime.size = total_size;
	vr->lifetime.ptr = vregion_base;
	vr->lifetime.used = 0;
	vr->lifetime.free_count = 0;

	/* start in lifetime allocation mode */
	vr->type = VREGION_MEM_TYPE_LIFETIME;
	vr->flags = 0;
	vr->interim_pending = false;
	vr->interim_base = NULL;
	vr->interim_size = 0;

	k_mutex_init(&vr->lock);
	/* The creator is the first user */
	vr->use_count = 1;
	vr->pins = 0;

	k_mutex_lock(&vregion_list_lock, K_FOREVER);
	sys_dlist_append(&vregion_list, &vr->node);
	k_mutex_unlock(&vregion_list_lock);

	/* log the new vregion */
	LOG_INF("new at base %p size %#zx pages %u metadata at %p",
		(void *)vregion_base, total_size, pages, (void *)vr);

	vregion_tel_register(vr);

	return vr;
}

struct vregion *z_impl_vregion_get(struct vregion *vr)
{
	if (!vr)
		return NULL;

	k_mutex_lock(&vr->lock, K_FOREVER);
	vr->use_count++;
	vregion_tel_sync_locked(vr);
	k_mutex_unlock(&vr->lock);

	return vr;
}

struct vregion *z_impl_vregion_create_map(uintptr_t *vreg_start, size_t *vreg_size,
					  uint32_t flags)
{
	if (!vreg_start || !vreg_size)
		return NULL;

	uint32_t valid = (IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP) ? VREGION_FLAG_USER_HEAP : 0) |
			 (IS_ENABLED(CONFIG_SOF_VREGION_OWNER_HEAP) ? VREGION_FLAG_OWNER_HEAP : 0);

	if (flags & ~valid || (flags & VREGION_USER_RUN) == VREGION_USER_RUN)
		return NULL;

	/*
	 * Called as a system call, both pointers refer to user memory that
	 * another thread can modify at any time. Read the size once and only
	 * write the results back at the end, never read them back.
	 */
	size_t size = *vreg_size;

	if (!size)
		return NULL;

	struct vregion *vr = vregion_create(size);
	uintptr_t start;

	if (!vr)
		return NULL;

	/* vr is not returned yet, so no other thread uses it */
	vr->flags = flags;

	vregion_mem_info(vr, &size, &start);

#if CONFIG_USERSPACE && CONFIG_SOF_USERSPACE_LL
	/*
	 * In the userspace LL case allocations are also performed by the
	 * userspace IPC thread, which is also the one, executing this syscall
	 */
	struct k_mem_domain *domain = zephyr_ll_mem_domain();
	struct k_mem_partition part = {
		.start = start,
		.size = size,
		.attr = K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB,
	};
	int ret = k_mem_domain_add_partition(domain, &part);

	if (ret < 0) {
		vregion_put(vr);
		return NULL;
	}

	/* from here on vregion_unmap() must remove what was added */
	vr->domain = domain;

	part.start = (uintptr_t)sys_cache_uncached_ptr_get((void *)part.start);
	part.attr = K_MEM_PARTITION_P_RW_U_RW;

	ret = k_mem_domain_add_partition(domain, &part);
	if (ret < 0) {
		vregion_put(vr);
		return NULL;
	}
#endif

	*vreg_start = start;
	*vreg_size = size;

	return vr;
}

static void vregion_unmap(struct vregion *vr)
{
#if CONFIG_USERSPACE && CONFIG_SOF_USERSPACE_LL
	if (!vr->domain)
		return;

	struct k_mem_partition part = {
		.attr = K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB,
		.start = (uintptr_t)vr->base,
		.size = vr->size,
	};

	k_mem_domain_remove_partition(vr->domain, &part);

	part.start = (uintptr_t)sys_cache_uncached_ptr_get((void *)part.start);
	part.attr = K_MEM_PARTITION_P_RW_U_RW;

	k_mem_domain_remove_partition(vr->domain, &part);
#endif
}

/* Free vr, once it has no references and no system call pins left */
static void vregion_destroy(struct vregion *vr)
{
	/* log the vregion being destroyed */
	LOG_DBG("destroy %p size %#zx pages %u", (void *)vr->base, vr->size, vr->pages);
	LOG_DBG(" lifetime used %zu free count %d", vr->lifetime.used, vr->lifetime.free_count);
	vregion_tel_unregister(vr);
	vpage_free(vr->base);

	vregion_unmap(vr);
	rfree(vr);
}

/*
 * Drop one reference. Caller holds vregion_list_lock and vr->lock, taken in
 * that order, so that vregion_verify_pin() can not find the instance after
 * its last reference has been dropped.
 *
 * @return remaining references, or -EINVAL if there was none to drop
 */
static int vregion_put_locked(struct vregion *vr)
{
	if (!vr->use_count)
		return -EINVAL;

	if (!--vr->use_count)
		sys_dlist_remove(&vr->node);
	else
		vregion_tel_sync_locked(vr);

	return vr->use_count;
}

/**
 * @brief Decrement virtual region's user count or destroy it.
 *
 * @param[in] vr Pointer to the virtual region instance to release.
 * @return struct vregion* Pointer to the virtual region instance or NULL if it has been destroyed.
 */
struct vregion *z_impl_vregion_put(struct vregion *vr)
{
	bool destroy;
	int ret;

	if (!vr)
		return NULL;

	k_mutex_lock(&vregion_list_lock, K_FOREVER);
	k_mutex_lock(&vr->lock, K_FOREVER);
	ret = vregion_put_locked(vr);
	/* a system call in progress destroys it in vregion_unpin() instead */
	destroy = !ret && !vr->pins;
	k_mutex_unlock(&vr->lock);
	k_mutex_unlock(&vregion_list_lock);

	if (ret < 0) {
		LOG_ERR("put %p without a reference", (void *)vr);
		return NULL;
	}

	if (destroy)
		vregion_destroy(vr);

	return ret ? vr : NULL;
}

/**
 * @brief Initialize the interim heap from remaining vregion space.
 *
 * Called on first interim allocation. Creates the k_heap from all buffer
 * space not yet consumed by lifetime allocations. With
 * VREGION_FLAG_USER_HEAP or VREGION_FLAG_OWNER_HEAP only reserves that
 * space, already in vregion_set_interim().
 *
 * @param[in] vr Pointer to the virtual region instance.
 */
static void interim_heap_init(struct vregion *vr)
{
	uint8_t *interim_base;
	ssize_t interim_size;

	if (vr->type == VREGION_MEM_TYPE_INTERIM) {
		LOG_WRN("vregion %p already in interim mode", (void *)vr);
		return;
	}

	/* interim heap starts right after current lifetime pointer, page-aligned */
	interim_base = UINT_TO_POINTER(ROUND_UP(POINTER_TO_UINT(vr->lifetime.ptr),
						CONFIG_DCACHE_LINE_SIZE));
	interim_size = (vr->base + vr->size) - interim_base;
	/*
	 * Calling k_heap_init() with too small size causes an assert
	 * failure. Exact limit is hard to deduce from sys_heap_init()
	 * code, but 1024 seems to be enough.
	 */
	if (interim_size < 1024) {
		LOG_WRN("Too little memory, %zd bytes, left for interim heap", interim_size);
		vr->type = VREGION_MEM_TYPE_INVALID;
		return;
	}

	LOG_INF("creating interim heap: lifetime used %zu, interim available %zu at %p",
		vr->lifetime.used, interim_size, (void *)interim_base);

	/* cap lifetime so no more lifetime allocs can grow into interim */
	vr->lifetime.size = interim_base - vr->base;

	vr->interim_base = interim_base;
	vr->interim_size = interim_size;

	if (!(vr->flags & VREGION_USER_RUN)) {
		vr->interim.heap.heap.init_mem = interim_base;
		vr->interim.heap.heap.init_bytes = interim_size;

		k_heap_init(&vr->interim.heap, interim_base, interim_size);
		/*
		 * Ensure the heap metadata written into interim_base on the IPC core
		 * is visible to DP worker cores running on other CPUs without L1 cache coherency.
		 */
		sys_cache_data_flush_range(interim_base, interim_size);
	}
	vr->type = VREGION_MEM_TYPE_INTERIM;

	/* Update lifetime heap with the interim heap usage. */
	vr->lifetime.ptr = (void *)(interim_base + interim_size);
	vr->lifetime.used = (uint8_t *)vr->lifetime.ptr - (uint8_t *)vr->lifetime.base;
}

void vregion_owner_set(struct vregion *vr, struct k_thread *thread)
{
	if (!vr)
		return;

	k_mutex_lock(&vr->lock, K_FOREVER);
	vr->owner = thread;
	k_mutex_unlock(&vr->lock);
}

void z_impl_vregion_set_interim(struct vregion *vr)
{
	if (!vr)
		return;

	k_mutex_lock(&vr->lock, K_FOREVER);

	/*
	 * Only mark the switch here, the interim heap is created on the
	 * next allocation. The heap metadata is in cached memory, so it
	 * must be initialized on the core that allocates from it, but this
	 * is called on the pipeline core, which can differ from the core of
	 * a DP module in the pipeline.
	 */
	if (vr->type != VREGION_MEM_TYPE_LIFETIME || vr->interim_pending) {
		LOG_WRN("vregion %p already in interim mode", (void *)vr);
	} else if (vr->flags & VREGION_USER_RUN) {
		/*
		 * The kernel writes no heap metadata, and the users or the
		 * owner thread set up their heap through the uncached alias,
		 * on any core, so reserve the range now for
		 * vregion_interim_get().
		 */
		interim_heap_init(vr);
		vregion_tel_sync_locked(vr);
	} else {
		vr->interim_pending = true;
	}

	k_mutex_unlock(&vr->lock);
}

int vregion_interim_get_caller(struct vregion *vr, uintptr_t *start, size_t *size,
			       enum vregion_caller caller)
{
	uintptr_t base = 0;
	size_t bytes = 0;
	int ret = 0;

	if (!vr || !start || !size)
		return -EINVAL;

	k_mutex_lock(&vr->lock, K_FOREVER);

	/* the LL and IPC user threads run the heap of a pipeline, the owner its own */
	if (!(vr->flags & VREGION_FLAG_USER_HEAP && caller != VREGION_CALLER_OWNER) &&
	    !(vr->flags & VREGION_FLAG_OWNER_HEAP && caller != VREGION_CALLER_INFRA)) {
		ret = -EPERM;
	} else if (vr->type == VREGION_MEM_TYPE_LIFETIME) {
		ret = -EAGAIN;
	} else if (vr->type != VREGION_MEM_TYPE_INTERIM) {
		ret = -ENOMEM;
	} else {
		base = POINTER_TO_UINT(vr->interim_base);
		bytes = vr->interim_size;
	}

	k_mutex_unlock(&vr->lock);

	/* user memory in a system call, write it outside of the lock */
	if (!ret) {
		*start = base;
		*size = bytes;
	}

	return ret;
}

int z_impl_vregion_interim_get(struct vregion *vr, uintptr_t *start, size_t *size)
{
	return vregion_interim_get_caller(vr, start, size, VREGION_CALLER_KERNEL);
}

/* in the interim range, for either alias of ptr */
static bool vregion_in_interim(struct vregion *vr, void *ptr)
{
	return vr->type == VREGION_MEM_TYPE_INTERIM &&
	       ptr >= (void *)vr->interim_base &&
	       ptr < (void *)(vr->interim_base + vr->interim_size);
}

/**
 * @brief Allocate memory with alignment from the virtual region dynamic heap.
 *
 * @param[in] heap Pointer to the heap to use.
 * @param[in] size Size of the allocation.
 * @param[in] align Alignment of the allocation.
 * @return void* Pointer to the allocated memory, or NULL on failure.
 */
static void *interim_alloc(struct interim_heap *heap, size_t size, size_t align)
{
	void *ptr;

	ptr = k_heap_aligned_alloc(&heap->heap, align, size, K_NO_WAIT);
	if (!ptr)
		LOG_WRN("interim alloc failed for %d bytes align %d",
			size, align);

	return ptr;
}

/**
 * @brief Free memory from the virtual region interim heap.
 *
 * @param[in] heap Pointer to the heap to use.
 * @param[in] ptr Pointer to the memory to free.
 */
static void interim_free(struct interim_heap *heap, void *ptr)
{
	k_heap_free(&heap->heap, ptr);
}

/**
 * @brief Allocate memory from the virtual region lifetime allocator.
 *
 * If the interim heap has already been created (i.e., an interim allocation
 * was made), log a warning and fall back to interim allocation.
 *
 * @param[in] heap Pointer to the linear heap to use.
 * @param[in] size Size of the allocation.
 * @param[in] align Alignment of the allocation.
 *
 * @return void* Pointer to the allocated memory, or NULL on failure.
 */
static void *lifetime_alloc(struct vlinear_heap *heap, size_t size, size_t align)
{
	void *ptr;
	uint8_t *aligned_ptr;
	size_t heap_obj_size;

	/* align heap pointer to alignment requested */
	aligned_ptr = UINT_TO_POINTER(ROUND_UP(POINTER_TO_UINT(heap->ptr), align));

	/* also align up size to D$ bytes if asked - allocation head and tail aligned */
	if (align == CONFIG_DCACHE_LINE_SIZE) {
		if (size > SIZE_MAX - CONFIG_DCACHE_LINE_SIZE)
			return NULL;
		size = ROUND_UP(size, CONFIG_DCACHE_LINE_SIZE);
	}

	/* calculate new heap object size for object and alignment */
	heap_obj_size = aligned_ptr - heap->ptr + size;

	/* size comes from vregion_alloc_align(), so refuse one that wraps the sum */
	if (heap_obj_size < size)
		return NULL;

	/* check we have enough lifetime space left */
	if (heap_obj_size > heap->size - heap->used) {
		LOG_WRN("lifetime alloc failed for object %d heap %d bytes free %d",
			size, heap_obj_size, heap->size - heap->used);
		return NULL;
	}

	/* allocate memory */
	ptr = aligned_ptr;
	heap->ptr += heap_obj_size;
	heap->used += heap_obj_size;

	return ptr;
}

/**
 * @brief Free memory from the virtual region lifetime allocator.
 *
 * @param[in] heap Pointer to the linear heap to use.
 * @param[in] ptr Pointer to the memory to free.
 */
static void lifetime_free(struct vlinear_heap *heap, void *ptr)
{
	/* simple free, just increment free count, this is for tuning only */
	heap->free_count++;

	LOG_DBG("lifetime free %p count %d", ptr, heap->free_count);
}

/**
 * @brief Free memory from the virtual region.
 *
 * @param vr Pointer to the virtual region instance.
 * @param ptr Pointer to the memory to free.
 */
/*
 * The interim heap of a region with an owner, the DP thread of a module, is
 * only for the owner. Refuse and log the other users, for which the kernel
 * would run the heap on the owner's memory. Call with vr->lock held.
 */
static bool vregion_interim_user_ok(struct vregion *vr, const char *op, const void *ptr)
{
	if (!vr->owner || vr->owner == k_current_get())
		return true;

	LOG_ERR("error: interim %s %p in %p of DP thread %p by another thread refused",
		op, ptr, (void *)vr, (void *)vr->owner);
	return false;
}

/* With @lifetime_only, refuse to free to the interim heap */
static void vregion_free_mode(struct vregion *vr, void *ptr, bool lifetime_only)
{
	if (!vr || !ptr)
		return;

	k_mutex_lock(&vr->lock, K_FOREVER);

	if (sys_cache_is_ptr_uncached(ptr))
		ptr = sys_cache_cached_ptr_get(ptr);

	/* Check if pointer is in interim heap (if initialized) */
	if (vregion_in_interim(vr, ptr) && lifetime_only)
		LOG_ERR("error: interim free %p from %p by its owner refused", ptr, (void *)vr);
	else if (vregion_in_interim(vr, ptr) && vr->flags & VREGION_USER_RUN)
		/* the users run this heap, see vregion_user_free() */
		LOG_ERR("error: interim free %p from user heap of %p refused",
			ptr, (void *)vr);
	else if (vregion_in_interim(vr, ptr)) {
		if (vregion_interim_user_ok(vr, "free", ptr))
			interim_free(&vr->interim, ptr);
	}
	else if (ptr >= (void *)vr->lifetime.base &&
		   ptr < (void *)(vr->lifetime.base + vr->lifetime.size))
		/* pointer is in lifetime area - no-op free */
		lifetime_free(&vr->lifetime, ptr);
	else
		LOG_ERR("error: vregion free invalid pointer %p", ptr);

	vregion_tel_sync_locked(vr);
	k_mutex_unlock(&vr->lock);
}

void z_impl_vregion_free(struct vregion *vr, void *ptr)
{
	vregion_free_mode(vr, ptr, false);
}
EXPORT_SYMBOL(z_impl_vregion_free);

void vregion_lifetime_free(struct vregion *vr, void *ptr)
{
	vregion_free_mode(vr, ptr, true);
}

/**
 * @brief Allocate memory from the virtual region.
 *
 * @param[in] vr Pointer to the virtual region instance.
 * @param[in] size Size of the allocation.
 * @param[in] alignment Alignment of the allocation.
 * @param[in] lifetime_only Refuse to allocate from the interim heap.
 *
 * @return void* Pointer to the allocated memory, or NULL on failure.
 */
static void *vregion_alloc_mode(struct vregion *vr, size_t size, size_t alignment,
				bool lifetime_only)
{
	void *p;

	if (!vr || !size)
		return NULL;

	if (alignment < PLATFORM_DCACHE_ALIGN)
		alignment = PLATFORM_DCACHE_ALIGN;

	k_mutex_lock(&vr->lock, K_FOREVER);

	/*
	 * The kernel does not run a heap for the owner thread: once the region
	 * switches to interim allocations, refuse before the heap is set up or
	 * its statistics are read.
	 */
	if (lifetime_only && (vr->interim_pending || vr->type != VREGION_MEM_TYPE_LIFETIME)) {
		k_mutex_unlock(&vr->lock);
		LOG_ERR("error: interim alloc of %zu from %p by its owner refused",
			size, (void *)vr);
		return NULL;
	}

	/* and the threads other than the owner, see vregion_interim_user_ok() */
	if ((vr->interim_pending || vr->type == VREGION_MEM_TYPE_INTERIM) &&
	    !vregion_interim_user_ok(vr, "alloc", NULL)) {
		k_mutex_unlock(&vr->lock);
		return NULL;
	}

	if (vr->interim_pending) {
		vr->interim_pending = false;
		interim_heap_init(vr);
	}

	switch (vr->type) {
	case VREGION_MEM_TYPE_INTERIM:
		if (vr->flags & VREGION_USER_RUN) {
			/* the users run this heap, see vregion_user_alloc() */
			LOG_ERR("error: interim alloc of %zu from user heap of %p refused",
				size, (void *)vr);
			p = NULL;
			break;
		}
		p = interim_alloc(&vr->interim, size, alignment);
		break;
	case VREGION_MEM_TYPE_LIFETIME:
		p = lifetime_alloc(&vr->lifetime, size, alignment);
		break;
	default:
		LOG_ERR("error: invalid memory type %d", vr->type);
		p = NULL;
	}

	vregion_tel_sync_locked(vr);
	k_mutex_unlock(&vr->lock);

#if CONFIG_SYS_HEAP_RUNTIME_STATS
	if (vr->type == VREGION_MEM_TYPE_LIFETIME) {
		LOG_DBG("lifetime alloc of %zu, used %zu, free %zu",
			size, vr->lifetime.used,
			vr->lifetime.size - vr->lifetime.used);
	} else if (vr->type == VREGION_MEM_TYPE_INTERIM && !(vr->flags & VREGION_USER_RUN)) {
		struct sys_memory_stats stats = {0};

		sys_heap_runtime_stats_get(&vr->interim.heap.heap, &stats);

		LOG_DBG("interim alloc of %zu, used %u, free %u, max %u",
			size, stats.allocated_bytes, stats.free_bytes, stats.max_allocated_bytes);

	}
#endif

	return p;
}

void *z_impl_vregion_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	return vregion_alloc_mode(vr, size, alignment, false);
}
EXPORT_SYMBOL(z_impl_vregion_alloc_align);

static void *vregion_alloc_coherent_mode(struct vregion *vr, size_t size, size_t alignment,
					 bool lifetime_only)
{
	if (alignment < CONFIG_DCACHE_LINE_SIZE)
		alignment = CONFIG_DCACHE_LINE_SIZE;
	if (size > SIZE_MAX - CONFIG_DCACHE_LINE_SIZE)
		return NULL;
	size = ROUND_UP(size, CONFIG_DCACHE_LINE_SIZE);

	void *p = vregion_alloc_mode(vr, size, alignment, lifetime_only);

	if (!p)
		return NULL;

	sys_cache_data_invd_range(p, size);

	return sys_cache_uncached_ptr_get(p);
}

void *z_impl_vregion_alloc_coherent_align(struct vregion *vr, size_t size, size_t alignment)
{
	return vregion_alloc_coherent_mode(vr, size, alignment, false);
}
EXPORT_SYMBOL(z_impl_vregion_alloc_coherent_align);

void *vregion_lifetime_alloc_align(struct vregion *vr, size_t size, size_t alignment,
				   bool coherent)
{
	if (coherent)
		return vregion_alloc_coherent_mode(vr, size, alignment, true);

	return vregion_alloc_mode(vr, size, alignment, true);
}

/**
 * @brief Log virtual region memory usage.
 *
 * @param[in] vr Pointer to the virtual region instance.
 */
void vregion_info(struct vregion *vr)
{
	if (!vr)
		return;

	LOG_INF("base %p size %#zx pages %u",
		(void *)vr->base, vr->size, vr->pages);
	LOG_INF("lifetime used %#zx free count %d",
		vr->lifetime.used, vr->lifetime.free_count);
}

void vregion_mem_info(struct vregion *vr, size_t *size, uintptr_t *start)
{
	if (size)
		*size = vr->size;

	if (start)
		*start = (uintptr_t)vr->base;
}

#if CONFIG_SOF_VREGIONS && CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

bool vregion_verify_pin(struct vregion *vr)
{
	struct vregion *it;
	bool found = false;

	if (!vr)
		return false;

	k_mutex_lock(&vregion_list_lock, K_FOREVER);
	SYS_DLIST_FOR_EACH_CONTAINER(&vregion_list, it, node) {
		if (it == vr) {
			found = true;
			break;
		}
	}

	if (found) {
		/*
		 * The list lock keeps vregion_put() from freeing vr meanwhile.
		 * Count the pin separately from references: a pin must not be
		 * consumed by a vregion_put() call of another user thread.
		 */
		k_mutex_lock(&vr->lock, K_FOREVER);
		vr->pins++;
		k_mutex_unlock(&vr->lock);
	}
	k_mutex_unlock(&vregion_list_lock);

	/* not a live vregion: a forged pointer */
	K_OOPS(!found);

	/*
	 * The caller must have the region memory mapped. vr->base and
	 * vr->size are kernel-only and constant over the vregion lifetime.
	 */
	if (K_SYSCALL_MEMORY_WRITE(vr->base, vr->size)) {
		vregion_unpin(vr);
		K_OOPS(true);
	}

	return true;
}

bool vregion_owner_check(struct vregion *vr)
{
	bool owner;

	k_mutex_lock(&vr->lock, K_FOREVER);
	owner = vr->owner && vr->owner == k_current_get();
	k_mutex_unlock(&vr->lock);

#ifdef CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK
	if (sof_syscall_caller_allowed(SOF_SYSUSER_INFRA))
		return true;
#elif CONFIG_SOF_USERSPACE_LL
	/* no registry of the infrastructure threads, trust all but the owner */
	return !owner;
#endif
	/* without user-space LL there are no LL and IPC user threads */

	if (!owner) {
		/* another DP thread, or a thread that is no SOF infrastructure */
		vregion_unpin(vr);
		K_OOPS(true);
	}

	return false;
}

void vregion_unpin(struct vregion *vr)
{
	bool destroy;

	k_mutex_lock(&vr->lock, K_FOREVER);
	destroy = !--vr->pins && !vr->use_count;
	k_mutex_unlock(&vr->lock);

	/* the last reference was dropped while pinned, and it is off the list */
	if (destroy)
		vregion_destroy(vr);
}

bool vregion_pinned_get(struct vregion *vr)
{
	bool ok;

	k_mutex_lock(&vr->lock, K_FOREVER);
	/* do not revive a vregion whose last reference is already gone */
	ok = vr->use_count && vr->use_count < UINT_MAX;
	if (ok) {
		vr->use_count++;
		vregion_tel_sync_locked(vr);
	}
	k_mutex_unlock(&vr->lock);

	return ok;
}

int vregion_pinned_put(struct vregion *vr)
{
	int ret;

	k_mutex_lock(&vregion_list_lock, K_FOREVER);
	k_mutex_lock(&vr->lock, K_FOREVER);
	ret = vregion_put_locked(vr);
	k_mutex_unlock(&vr->lock);
	k_mutex_unlock(&vregion_list_lock);

	/* destroying is left to vregion_unpin(), the caller still holds a pin */
	return ret;
}
#endif

#ifdef CONFIG_SOF_TELEMETRY_VREGION
#ifdef CONFIG_SOF_VREGION_USER_HEAP
/*
 * The user threads run the user-mode heaps without system calls, so their
 * system calls sample the counters from time to time, see
 * vregion_tel_user_readable(). The list lock keeps the listed regions, and so
 * their memory, from being freed meanwhile. A busy lock skips the sample, so
 * that the LL thread is not held up.
 */
void telemetry_sample_vregion_user_heaps(void)
{
	struct vregion *vr;

	if (k_mutex_lock(&vregion_list_lock, K_NO_WAIT))
		return;

	SYS_DLIST_FOR_EACH_CONTAINER(&vregion_list, vr, node) {
		if (k_mutex_lock(&vr->lock, K_NO_WAIT))
			continue;
		if (vr->type == VREGION_MEM_TYPE_INTERIM && vr->flags & VREGION_USER_RUN)
			vregion_tel_sync_locked(vr);
		k_mutex_unlock(&vr->lock);
	}
	k_mutex_unlock(&vregion_list_lock);
}
#endif

void vregion_tel_sample(struct vregion *vr)
{
	if (!vr || k_mutex_lock(&vr->lock, K_NO_WAIT))
		return;

	vregion_tel_sync_locked(vr);
	k_mutex_unlock(&vr->lock);
}

void telemetry_collect_vregion_stats(struct sof_tel_vregion_section *vsec)
{
	uint16_t active_cnt = 0;

	if (!vsec)
		return;

	for (int i = 0; i < SOF_TEL_MAX_VREGIONS; i++) {
		if (!tel_vregions[i]) {
			memset(&vsec->vregions[i], 0, sizeof(vsec->vregions[i]));
			continue;
		}
		active_cnt++;
		vsec->vregions[i] = tel_vregion_snap[i];
	}

	vsec->active_vregion_count = active_cnt;
	vsec->total_vregions_created = tel_vregions_created;
}
#endif
