// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2025 Intel Corporation. All rights reserved.
 *
 * Author: Marcin Szkudlinski
 */

#include <rtos/task.h>
#include <sof/kernel/userspace_helper.h>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/component.h>
#include <sof/common.h>
#include <sof/ipc/common.h>
#include <sof/ipc/msg.h>
#include <sof/lib/mailbox.h>
#include <zephyr/sys/dlist.h>
#include <sof/kernel/llext_manager.h>
#include <sof/lib/fast-get.h>
#include <sof/lib/vregion.h>
#include <sof/objpool.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/schedule.h>
#include <sof/schedule/ll_schedule_domain.h>

#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/slist.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <sof/schedule/zephyr_dp_schedule.h>

LOG_MODULE_DECLARE(dp_schedule, CONFIG_SOF_LOG_LEVEL);

/* Kernel part of the application variant of the DP scheduler: the DP thread creation,
 * its memory domain, the kernel-only record of its kernel objects and the
 * scheduler_dp_internal_free() system call. The DP thread function and the IPC
 * forwarding to it are in src/schedule/zephyr_dp_schedule_application.c
 */

static struct objpool_head dp_mdom_head = {.list = SYS_DLIST_STATIC_INIT(&dp_mdom_head.list)};
/*
 * Protects dp_mdom_head. objpool_alloc() and objpool_free() update the pool
 * without locking. DP task creation and the module delete path are serialized
 * by IPC processing, but the DP fault recovery work frees domains outside of
 * it, concurrently with a DP module being created on another core.
 */
static K_MUTEX_DEFINE(dp_mdom_lock);

static struct k_mem_domain *dp_mdom_alloc(void)
{
	struct k_mem_domain *mdom;

	k_mutex_lock(&dp_mdom_lock, K_FOREVER);
	mdom = objpool_alloc(&dp_mdom_head, sizeof(*mdom), SOF_MEM_FLAG_COHERENT);
	k_mutex_unlock(&dp_mdom_lock);

	return mdom;
}

static void dp_mdom_free(struct k_mem_domain *mdom)
{
	k_mutex_lock(&dp_mdom_lock, K_FOREVER);
	objpool_free(&dp_mdom_head, mdom);
	k_mutex_unlock(&dp_mdom_lock);
}

/* Synchronization semaphore for the scheduler thread to wait for DP startup */
#define DP_SYNC_INIT(i, _)	Z_SEM_INITIALIZER(dp_sync[i], 0, 1)
#define DP_SYNC_INIT_LIST	LISTIFY(CONFIG_CORE_COUNT, DP_SYNC_INIT, (,))
STRUCT_SECTION_ITERABLE_ARRAY(k_sem, dp_sync, CONFIG_CORE_COUNT) = { DP_SYNC_INIT_LIST };

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/* State of a DP task record */
enum scheduler_dp_task_kobj_state {
	DP_KOBJ_ALIVE = 0,	/* the DP thread is running, 0 so zeroed records are alive */
	DP_KOBJ_FAULTED,	/* the DP thread faulted, queued for the fault recovery */
	DP_KOBJ_RECOVERED,	/* task freed by the fault recovery, kept for the component page */
};
#endif

/*
 * Kernel-only record of the kernel objects owned by a DP task.
 *
 * struct scheduler_dp_task_memory lives in the module's heap, which is mapped
 * into the DP thread's memory domain, and is also writable by the LL and IPC
 * user threads. Freeing must therefore never use the pointers stored there:
 * scheduler_dp_internal_free() takes them from this record instead. The task
 * and module pointers are only used as lookup keys.
 */
struct scheduler_dp_task_kobj {
	sys_dnode_t list;		/* in dp_task_kobj_list, or dp_task_kobj_recovered */
	struct task *task;
	struct processing_module *mod;
	struct comp_dev *dev;		/* component of mod, before module code ran */
	const struct comp_driver *orig_drv; /* mod->dev->drv before it was pointed at the copy */
	struct k_event *event;
	struct k_thread *thread;
	struct ipc4_flat *flat;		/* IPC parameter area in task memory */
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	struct task_dp_pdata *pdata;	/* in task memory, only written for the fault hint */
#endif
	void *config_data;		/* LARGE_CONFIG_GET reply buffer in task memory */
	struct k_mem_domain *mdom;
	struct vregion *vreg;		/* module region, a reference, or NULL */
	struct k_heap *heap;		/* module heap of the task memory without vreg */
	k_thread_stack_t *stack;	/* the DP thread stack, pdata->p_stack is user-writable */
	sys_slist_t fast_get_refs;	/* struct dp_fast_get_ref of the module */
	sys_slist_t shared_vregs;	/* struct dp_shared_vreg_ref mapped in mdom */
	struct k_mem_partition mpart[SOF_DP_PART_TYPE_COUNT];
	uint32_t comp_id;
	uint16_t core;
	uint32_t gen;			/* unique per record, see dp_task_kobj_take() */
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	enum scheduler_dp_task_kobj_state state;
	sys_dnode_t faulted;		/* in dp_fault_wq::faulted while DP_KOBJ_FAULTED */
#endif
};

/* A fast_get() copy that a DP task holds a reference to */
struct dp_fast_get_ref {
	sys_snode_t node;
	const void *ptr;
	struct k_heap *heap;		/* of the allocation context at fast_get() */
};

/* A shared DP-to-DP buffer vregion mapped into a DP task's memory domain */
struct dp_shared_vreg_ref {
	sys_snode_t node;
	struct vregion *vreg;
	struct k_mem_partition mpart[2]; /* [0] uncached, [1] cached */
};

/**
 * @brief Whether the DP thread of a DP task record is alive.
 *
 * Without CONFIG_ZEPHYR_DP_FAULT_RECOVERY a fault of a DP thread halts the DSP,
 * so every record is alive.
 *
 * @param[in] kobj DP task record.
 * @return false if the DP thread of @p kobj has faulted, true otherwise.
 */
static inline bool dp_task_kobj_alive(const struct scheduler_dp_task_kobj *kobj)
{
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	return kobj->state == DP_KOBJ_ALIVE;
#else
	ARG_UNUSED(kobj);
	return true;
#endif
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/*
 * Per-core DP fault recovery work queue. Allocated from the kernel heap, not
 * defined statically, so that its thread isn't a kernel object and doesn't
 * use one of the few thread permission indices.
 */
struct dp_fault_wq {
	struct k_work_q q;
	struct k_work work;
	struct k_thread thread;		/* runs q, see dp_fault_wq_thread() */
	sys_dlist_t faulted;		/* faulted DP task records, under dp_task_kobj_lock */
	uint16_t core;
};

static struct dp_fault_wq *dp_fault_wq[CONFIG_CORE_COUNT];
static K_KERNEL_STACK_ARRAY_DEFINE(dp_fault_wq_stack, CONFIG_CORE_COUNT,
				   CONFIG_ZEPHYR_DP_FAULT_WQ_STACK_SIZE);
#endif /* CONFIG_ZEPHYR_DP_FAULT_RECOVERY */

static sys_dlist_t dp_task_kobj_list = SYS_DLIST_STATIC_INIT(&dp_task_kobj_list);
static struct k_spinlock dp_task_kobj_lock;
/* serializes shared_vregs map/unmap against kobj unlink/free */
static K_MUTEX_DEFINE(dp_shared_vreg_lock);
/* generation of the last added record, under dp_task_kobj_lock */
static uint32_t dp_task_kobj_gen;

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/*
 * Records of DP tasks that the fault recovery freed while their component is
 * in a page of the DP area: the module still uses its component until the
 * host deletes it, so the record keeps the page, see dp_task_kobj_recovery().
 * Under dp_task_kobj_lock like dp_task_kobj_list, so a record is always on
 * one of the two lists. dp_task_kobj_recovered_free() frees a record and its
 * page with the DP task freeing lock of its core held, which the recovery
 * holds while it frees what the record held.
 */
static sys_dlist_t dp_task_kobj_recovered = SYS_DLIST_STATIC_INIT(&dp_task_kobj_recovered);
#endif

static void dp_task_kobj_add(struct scheduler_dp_task_kobj *kobj)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);

	kobj->gen = ++dp_task_kobj_gen;
	sys_dlist_append(&dp_task_kobj_list, &kobj->list);
	k_spin_unlock(&dp_task_kobj_lock, key);
}

/* Find the record for @task, caller holds dp_task_kobj_lock */
static struct scheduler_dp_task_kobj *dp_task_kobj_find(const struct task *task)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->task == task)
			return kobj;
	}

	return NULL;
}

/* Find the record for @mod, caller holds dp_task_kobj_lock */
static struct scheduler_dp_task_kobj *dp_task_kobj_find_mod(const struct processing_module *mod)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->mod == mod)
			return kobj;
	}

	return NULL;
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/* Find the record of the DP thread @thread, caller holds dp_task_kobj_lock */
static struct scheduler_dp_task_kobj *dp_task_kobj_find_thread(const struct k_thread *thread)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->thread == thread)
			return kobj;
	}

	return NULL;
}
#endif

int scheduler_dp_fast_get_add(const struct processing_module *mod, const void *ptr,
			      struct k_heap *heap)
{
	struct dp_fast_get_ref *ref = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
					      sizeof(*ref));
	struct scheduler_dp_task_kobj *kobj;
	k_spinlock_key_t key;

	if (!ref)
		return -ENOMEM;

	ref->ptr = ptr;
	ref->heap = heap;

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_mod(mod);
	if (kobj)
		sys_slist_append(&kobj->fast_get_refs, &ref->node);
	k_spin_unlock(&dp_task_kobj_lock, key);

	if (!kobj) {
		rfree(ref);
		return -ENOENT;
	}

	return 0;
}

int scheduler_dp_fast_get_del(const struct processing_module *mod, const void *ptr,
			      struct k_mem_domain **mdom, struct vregion **vreg,
			      struct k_heap **heap)
{
	struct scheduler_dp_task_kobj *kobj;
	struct dp_fast_get_ref *ref, *found = NULL;
	sys_snode_t *prev = NULL, *found_prev = NULL;
	bool held = false;
	k_spinlock_key_t key;

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_mod(mod);
	if (kobj) {
		SYS_SLIST_FOR_EACH_CONTAINER(&kobj->fast_get_refs, ref, node) {
			if (ref->ptr == ptr) {
				if (found) {
					held = true;
					break;
				}
				found = ref;
				found_prev = prev;
			}
			prev = &ref->node;
		}
	}
	if (found) {
		sys_slist_remove(&kobj->fast_get_refs, found_prev, &found->node);
		/*
		 * The DP thread is the only thread of the domain. While it
		 * holds another reference, fast_put() must not unmap the copy
		 * from the domain, the thread still uses it, and the last put
		 * frees the pages through the domain.
		 */
		*mdom = held ? NULL : kobj->mdom;
		*vreg = kobj->vreg;
		*heap = found->heap;
	}
	k_spin_unlock(&dp_task_kobj_lock, key);

	if (!kobj)
		return -ENOENT;

	if (!found)
		return -EINVAL;

	rfree(found);

	return 0;
}

/* Release the fast_get() references left in an unlinked record */
static void dp_task_kobj_fast_put_all(struct scheduler_dp_task_kobj *kobj)
{
	struct dp_fast_get_ref *ref;
	sys_snode_t *node;
	unsigned int n = 0;

	while ((node = sys_slist_get(&kobj->fast_get_refs))) {
		ref = CONTAINER_OF(node, struct dp_fast_get_ref, node);

#if CONFIG_FAST_GET
		struct mod_alloc_ctx kctx = {
			.heap = ref->heap,
			.vreg = kobj->vreg,
		};

		fast_put(&kctx, kobj->mdom, ref->ptr);
#endif
		rfree(ref);
		n++;
	}

	if (n)
		LOG_INF("released %u fast_get references of %#x", n, kobj->comp_id);
}

/* Unmap and release shared DP-to-DP vregions left in an unlinked record */
static void dp_task_kobj_shared_vreg_put_all(struct scheduler_dp_task_kobj *kobj)
{
	struct dp_shared_vreg_ref *ref;
	sys_snode_t *node;

	while ((node = sys_slist_get(&kobj->shared_vregs))) {
		ref = CONTAINER_OF(node, struct dp_shared_vreg_ref, node);
		k_mem_domain_remove_partition(kobj->mdom, &ref->mpart[1]);
		k_mem_domain_remove_partition(kobj->mdom, &ref->mpart[0]);
		vregion_put(ref->vreg);
		rfree(ref);
	}
}

static int scheduler_dp_vregion_map_internal(struct processing_module *mod,
					     struct vregion *vreg, bool pinned)
{
	struct dp_shared_vreg_ref *ref, *it;
	struct scheduler_dp_task_kobj *kobj;
	k_spinlock_key_t key;
	uintptr_t start;
	size_t size;
	int ret;

	if (!mod || !vreg)
		return -EINVAL;

	ref = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT, sizeof(*ref));
	if (!ref)
		return -ENOMEM;

	vregion_mem_info(vreg, &size, &start);
	if (!size) {
		rfree(ref);
		return -EINVAL;
	}

	ref->vreg = vreg;
	ref->mpart[0] = (struct k_mem_partition){
		.start = (uintptr_t)sys_cache_uncached_ptr_get((void *)start),
		.size = size,
		.attr = K_MEM_PARTITION_P_RW_U_RW,
	};
	ref->mpart[1] = (struct k_mem_partition){
		.start = start,
		.size = size,
		.attr = K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB,
	};

	k_mutex_lock(&dp_shared_vreg_lock, K_FOREVER);

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_mod(mod);
	k_spin_unlock(&dp_task_kobj_lock, key);

	/*
	 * dp_shared_vreg_lock prevents scheduler_dp_internal_free_kobj() from
	 * unlinking or freeing kobj and kobj->mdom until we unlock.
	 */
	if (!kobj || !kobj->mdom) {
		k_mutex_unlock(&dp_shared_vreg_lock);
		rfree(ref);
		return -ENOENT;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&kobj->shared_vregs, it, node) {
		if (it->vreg == vreg) {
			k_mutex_unlock(&dp_shared_vreg_lock);
			rfree(ref);
			return -EALREADY;
		}
	}

	if (pinned) {
		if (!vregion_pinned_get(vreg)) {
			k_mutex_unlock(&dp_shared_vreg_lock);
			rfree(ref);
			return -EINVAL;
		}
	} else {
		vregion_get(vreg);
	}

	ret = k_mem_domain_add_partition(kobj->mdom, &ref->mpart[0]);
	if (ret < 0)
		goto e_put;

	ret = k_mem_domain_add_partition(kobj->mdom, &ref->mpart[1]);
	if (ret < 0)
		goto e_rm0;

	sys_slist_append(&kobj->shared_vregs, &ref->node);
	k_mutex_unlock(&dp_shared_vreg_lock);

	return 0;

e_rm0:
	k_mem_domain_remove_partition(kobj->mdom, &ref->mpart[0]);
e_put:
	k_mutex_unlock(&dp_shared_vreg_lock);
	vregion_put(vreg);
	rfree(ref);
	return ret;
}

int z_impl_scheduler_dp_vregion_map(struct processing_module *mod, struct vregion *vreg)
{
	return scheduler_dp_vregion_map_internal(mod, vreg, false);
}

void z_impl_scheduler_dp_vregion_unmap(struct processing_module *mod, struct vregion *vreg)
{
	struct dp_shared_vreg_ref *ref, *found = NULL;
	sys_snode_t *prev = NULL;
	struct scheduler_dp_task_kobj *kobj;
	k_spinlock_key_t key;

	if (!mod || !vreg)
		return;

	k_mutex_lock(&dp_shared_vreg_lock, K_FOREVER);

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_mod(mod);
	k_spin_unlock(&dp_task_kobj_lock, key);

	if (kobj) {
		SYS_SLIST_FOR_EACH_CONTAINER(&kobj->shared_vregs, ref, node) {
			if (ref->vreg == vreg) {
				sys_slist_remove(&kobj->shared_vregs, prev, &ref->node);
				found = ref;
				break;
			}
			prev = &ref->node;
		}
	}

	if (found) {
		k_mem_domain_remove_partition(kobj->mdom, &found->mpart[1]);
		k_mem_domain_remove_partition(kobj->mdom, &found->mpart[0]);
	}

	k_mutex_unlock(&dp_shared_vreg_lock);

	if (found) {
		vregion_put(found->vreg);
		rfree(found);
	}
}

#if CONFIG_FAST_GET && CONFIG_SOF_VREGION_OWNER_HEAP && FAST_GET_STAGED
static bool dp_task_kobj_peek_mod(const struct processing_module *mod,
				  struct scheduler_dp_task_kobj *copy);

const void *z_impl_fast_get_dp(struct processing_module *mod, const void *dram_ptr, size_t size)
{
	struct scheduler_dp_task_kobj copy;
	struct mod_alloc_ctx kctx = { 0 };
	const void *ptr;

	/* the DP thread makes small copies itself */
	if (size <= FAST_GET_MAX_COPY_SIZE || !dp_task_kobj_peek_mod(mod, &copy))
		return NULL;

	/* not the allocation context in module memory */
	kctx.vreg = copy.vreg;

	ptr = fast_get(&kctx, dram_ptr, size);
	if (ptr && scheduler_dp_fast_get_add(mod, ptr, NULL) < 0) {
		fast_put(&kctx, copy.mdom, ptr);
		ptr = NULL;
	}

	return ptr;
}

int z_impl_fast_put_dp(struct processing_module *mod, const void *sram_ptr)
{
	struct mod_alloc_ctx kctx = { 0 };
	struct k_mem_domain *mdom;
	int ret;

	ret = scheduler_dp_fast_get_del(mod, sram_ptr, &mdom, &kctx.vreg, &kctx.heap);
	if (!ret)
		fast_put(&kctx, mdom, sram_ptr);

	return ret;
}
#endif

/* Copy the record for @mod to @copy */
static bool dp_task_kobj_peek_mod(const struct processing_module *mod,
				  struct scheduler_dp_task_kobj *copy)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;
	bool found = false;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->mod == mod) {
			*copy = *kobj;
			found = true;
			break;
		}
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	return found;
}

bool scheduler_dp_task_of(const struct processing_module *mod)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;
	bool found = false;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->mod == mod) {
			found = true;
			break;
		}
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	return found;
}

/* Copy the record for @task to @copy without unlinking it */
static bool dp_task_kobj_peek(const struct task *task, struct scheduler_dp_task_kobj *copy)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_find(task);

	if (kobj)
		*copy = *kobj;

	k_spin_unlock(&dp_task_kobj_lock, key);

	return kobj != NULL;
}

/*
 * Find the record for @task and unlink it from dp_task_kobj_list, caller holds
 * dp_task_kobj_lock. If @expected is given, only the record it was copied
 * from, see dp_task_kobj_take().
 */
static struct scheduler_dp_task_kobj *
dp_task_kobj_unlink(const struct task *task, const struct scheduler_dp_task_kobj *expected)
{
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_find(task);

	/*
	 * Compare the generation, not the object addresses: the task could
	 * have been freed and recreated at the same addresses meanwhile.
	 */
	if (kobj && expected && kobj->gen != expected->gen)
		kobj = NULL;

	if (kobj) {
		sys_dlist_remove(&kobj->list);
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
		/*
		 * A faulted record still queued for the fault recovery, the
		 * recovery work must not find it after it is freed. Removing a
		 * node that isn't linked would follow NULL links.
		 */
		if (sys_dnode_is_linked(&kobj->faulted))
			sys_dlist_remove(&kobj->faulted);
#endif
	}

	return kobj;
}

/*
 * Find the record for @task and unlink it, so it can only be freed once.
 * If @expected is given, only take the record it was copied from, so a
 * record replaced since @expected was peeked is left alone.
 */
static struct scheduler_dp_task_kobj *
dp_task_kobj_take(const struct task *task, const struct scheduler_dp_task_kobj *expected)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_unlink(task, expected);

	k_spin_unlock(&dp_task_kobj_lock, key);

	return kobj;
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/*
 * dp_task_kobj_take() for the fault recovery. If the component of the module
 * is in a page of the DP area, the record moves to dp_task_kobj_recovered in
 * the same critical section as the unlink, so it is always on one of the two
 * lists: the module still uses its component until the host deletes it, and
 * the record keeps the page until then. @kept tells the caller.
 */
static struct scheduler_dp_task_kobj *
dp_task_kobj_recovery(const struct task *task, const struct scheduler_dp_task_kobj *expected,
		      bool *kept)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_unlink(task, expected);

	*kept = kobj && zephyr_ll_dp_page_contains(kobj->dev);
	if (*kept) {
		kobj->state = DP_KOBJ_RECOVERED;
		sys_dlist_append(&dp_task_kobj_recovered, &kobj->list);
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	return kobj;
}
#endif

/*
 * Memory of the DP task, in the module region if it has one, otherwise in the
 * module heap. Never from the resource pool: the kernel would walk it in
 * kernel mode while the DP thread can write it, and the DP thread releases
 * the pool when the module is deleted, while the task still uses the memory.
 * The memory in a region goes with the region.
 */
static void *dp_task_alloc(struct vregion *vreg, struct k_heap *heap, uint32_t flags, size_t size)
{
	if (vreg)
		return vregion_lifetime_alloc_align(vreg, size, 0, flags & SOF_MEM_FLAG_COHERENT);

	return sof_heap_alloc(heap, flags, size, 0);
}

static void dp_task_free(struct vregion *vreg, struct k_heap *heap, void *ptr)
{
	if (!vreg && ptr)
		sof_heap_free(heap, ptr);
}

/*
 * Safe to call with partial successful initialisation,
 * k_mem_domain_remove_partition() then just returns -ENOENT
 */
static void scheduler_dp_domain_free(struct processing_module *pmod, struct k_mem_domain *mdom,
				     struct k_mem_partition *mpart, uint32_t comp_id)
{
	llext_manager_rm_domain(comp_id, mdom);

	k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_HEAP);
	k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_HEAP_CACHE);
	k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_CFG);
	k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_CFG_CACHE);
#ifdef CONFIG_COLD_STORE_EXECUTE_DRAM
	/* not added if the section is empty */
	if (mpart[SOF_DP_PART_COLDRODATA].size)
		k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_COLDRODATA);
#endif
#if CONFIG_SOF_USERSPACE_LL
	if (mpart[SOF_DP_PART_DEV].size)
		k_mem_domain_remove_partition(mdom, mpart + SOF_DP_PART_DEV);
#endif

	if (mdom->num_partitions) {
		/* Violation: all partitions should be freed by now */
		unsigned int n = mdom->num_partitions;

		LOG_WRN("%u domain partition(s) not freed, force-freeing them all", n);

		for (unsigned int i = 0; i < arch_mem_domain_max_partitions_get() && n; i++) {
			struct k_mem_partition *dpart = &mdom->partitions[i];

			if (dpart->size) {
				k_mem_domain_remove_partition(mdom, dpart);
				n--;
			}
		}
	}

	/* drop messages still queued by the module, before the domain is reused */
	ipc_user_msg_purge(mdom);

	/* All partitions removed, the domain can be freed now */
	pmod->mdom = NULL;
	k_mem_domain_deinit(mdom);
	dp_mdom_free(mdom);
}

/*
 * Free the kernel objects of @task, using only the kernel-only record. For the
 * fault recovery, @recovery keeps the record and the component page, see
 * dp_task_kobj_recovery().
 *
 * @return false if @task has no record (unknown task or already freed)
 */
static bool scheduler_dp_internal_free_kobj(struct task *task,
					    const struct scheduler_dp_task_kobj *expected,
					    bool recovery)
{
	struct scheduler_dp_task_kobj *kobj;
	bool kept = false;

	k_mutex_lock(&dp_shared_vreg_lock, K_FOREVER);
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	if (recovery)
		kobj = dp_task_kobj_recovery(task, expected, &kept);
	else
#endif
		kobj = dp_task_kobj_take(task, expected);
	k_mutex_unlock(&dp_shared_vreg_lock);

	if (!kobj)
		return false;

	/* normally already terminated by scheduler_dp_task_free(), no-op then */
	k_thread_abort(kobj->thread);
	user_stack_free(kobj->stack);
	/*
	 * While the domain still maps the copies, and before the owner is
	 * cleared: the kernel then refuses to free a copy in the interim heap
	 * of the region, which goes with the region.
	 */
	dp_task_kobj_fast_put_all(kobj);
	dp_task_kobj_shared_vreg_put_all(kobj);
	vregion_owner_set(kobj->vreg, NULL);
	k_object_free(kobj->event);
	k_object_free(kobj->thread);
	scheduler_dp_domain_free(kobj->mod, kobj->mdom, kobj->mpart, kobj->comp_id);
	/*
	 * mod->dev->drv points to the driver copy in the task memory, which is
	 * freed below, or with the module region. Before the component page is
	 * freed.
	 */
	kobj->dev->drv = kobj->orig_drv;
#if CONFIG_SOF_USERSPACE_LL
	/*
	 * Unmapped from the domain above, see scheduler_dp_task_init(). A record
	 * kept by the fault recovery keeps the page, see dp_task_kobj_recovery().
	 */
	if (!kept && zephyr_ll_dp_page_contains(kobj->dev))
		zephyr_ll_dp_page_free((void *)kobj->dev);
#endif

	dp_task_free(kobj->vreg, kobj->heap, kobj->config_data);
	dp_task_free(kobj->vreg, kobj->heap,
		     container_of(task, struct scheduler_dp_task_memory, task));
	vregion_put(kobj->vreg);

	if (kept) {
		/*
		 * The fault recovery keeps the record on dp_task_kobj_recovered
		 * for the component page. Only dev, comp_id, core and gen are
		 * still valid: clear what was freed or released above.
		 */
		kobj->task = NULL;
		kobj->mod = NULL;
		kobj->orig_drv = NULL;
		kobj->event = NULL;
		kobj->thread = NULL;
		kobj->flat = NULL;
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
		kobj->pdata = NULL;
#endif
		kobj->config_data = NULL;
		kobj->mdom = NULL;
		kobj->vreg = NULL;
		kobj->heap = NULL;
		kobj->stack = NULL;
	} else {
		rfree(kobj);
	}

	return true;
}

void z_impl_scheduler_dp_internal_free(struct task *task)
{
	if (!scheduler_dp_internal_free_kobj(task, NULL, false))
		LOG_ERR("unknown DP task %p", task);
}

/* Find the record for the component @dev, caller holds dp_task_kobj_lock */
static struct scheduler_dp_task_kobj *dp_task_kobj_find_dev(const struct comp_dev *dev)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->dev == dev)
			return kobj;
	}

	return NULL;
}

/* Copy the record for the component @dev to @copy */
static bool dp_task_kobj_peek_dev(const struct comp_dev *dev,
				  struct scheduler_dp_task_kobj *copy)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_find_dev(dev);

	if (kobj)
		*copy = *kobj;

	k_spin_unlock(&dp_task_kobj_lock, key);

	return kobj != NULL;
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/*
 * Find the record that the fault recovery kept for the component @dev, caller
 * holds dp_task_kobj_lock
 */
static struct scheduler_dp_task_kobj *dp_task_kobj_find_recovered(const struct comp_dev *dev)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_recovered, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->dev == dev)
			return kobj;
	}

	return NULL;
}

/*
 * Free the record that the fault recovery kept for the component @dev, and the
 * component page: the module is deleted, or its creation failed. The recovery
 * unmapped the page from the DP domain. It may still be freeing what the
 * record held, with the DP task freeing lock of the core held, so take that
 * lock and look the record up again with it held.
 *
 * @return true if @dev had a record kept by the recovery
 */
static bool dp_task_kobj_recovered_free(const struct comp_dev *dev)
{
	struct scheduler_dp_task_kobj *kobj;
	k_spinlock_key_t key;
	bool found;
	int core;

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_recovered(dev);
	core = kobj ? kobj->core : -ENOENT;
	k_spin_unlock(&dp_task_kobj_lock, key);

	if (core < 0)
		return false;

	scheduler_dp_free_lock(core);

	key = k_spin_lock(&dp_task_kobj_lock);
	kobj = dp_task_kobj_find_recovered(dev);
	if (kobj)
		sys_dlist_remove(&kobj->list);
	k_spin_unlock(&dp_task_kobj_lock, key);

	found = kobj != NULL;
	if (found) {
		uint32_t comp_id = kobj->comp_id;

		zephyr_ll_dp_page_free((void *)kobj->dev);
		rfree(kobj);
		LOG_INF("comp %#x: component page of the faulted DP task freed", comp_id);
	}

	scheduler_dp_free_unlock(core);

	return found;
}
#endif

int scheduler_dp_task_abort(const struct comp_dev *dev, bool free_module, struct vregion **vreg)
{
	struct scheduler_dp_task_kobj copy;

	if (!dp_task_kobj_peek_dev(dev, &copy)) {
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
		/*
		 * The DP fault recovery may have freed the task already and kept
		 * the record for the component page: free both, so the caller
		 * doesn't free the page.
		 */
		if (dp_task_kobj_recovered_free(dev))
			return 0;
#endif
		return -ENOENT;
	}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	const uint32_t gen = copy.gen;
	const uint16_t core = copy.core;

	/*
	 * The DP fault recovery frees the task of a DP thread that faulted, also
	 * in the module's .init(), with this lock held, see dp_fault_work_fn().
	 * It runs below the IPC thread priority, so it may have freed the task
	 * meanwhile, or be preempted half-way: copy the record again with the
	 * lock held. Without it, the recovery has freed the thread in the first
	 * copy, and the caller can free the module memory.
	 */
	scheduler_dp_free_lock(core);
	if (!dp_task_kobj_peek_dev(dev, &copy) || copy.gen != gen) {
		/* freed by the recovery meanwhile, which may have kept the record */
		int ret = dp_task_kobj_recovered_free(dev) ? 0 : -ENOENT;

		scheduler_dp_free_unlock(core);
		return ret;
	}
#endif

	/* let the DP thread run the module's .free() and release its resources */
	if (free_module)
		scheduler_dp_thread_ipc(copy.mod, SOF_IPC4_MOD_DELETE_INSTANCE, NULL);

	/* the task was never scheduled, stop the thread */
	k_thread_abort(copy.thread);
	if (vreg)
		*vreg = copy.vreg;

	/* only the record copied above, this drops its reference to the region */
	scheduler_dp_internal_free_kobj(copy.task, &copy, false);

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	scheduler_dp_free_unlock(core);
#endif

	return 0;
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
int z_impl_scheduler_dp_task_core(const struct comp_dev *dev)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_find_dev(dev);
	int core;

	/* both lists in one critical section, the recovery moves records between them */
	if (!kobj)
		kobj = dp_task_kobj_find_recovered(dev);
	core = kobj ? kobj->core : -ENOENT;

	k_spin_unlock(&dp_task_kobj_lock, key);

	return core;
}

void z_impl_scheduler_dp_recovered_free(const struct comp_dev *dev)
{
	dp_task_kobj_recovered_free(dev);
}
#endif

#ifdef CONFIG_THREAD_NAME
static void scheduler_dp_thread_name_set(k_tid_t thread_id, uint32_t comp_id)
{
	char name[CONFIG_THREAD_MAX_NAME_LEN];

	snprintf(name, sizeof(name), "DP:%#x", comp_id);

	k_thread_name_set(thread_id, name);
}
#else
/* k_thread_name_set() is a no-op so skip constructing a thread name */
#define scheduler_dp_thread_name_set(x, y)
#endif

/* Called only in IPC context in kernel mode (this can change) */
int scheduler_dp_task_init(struct task **task, const struct sof_uuid_entry *uid,
			   const struct task_ops *ops, const struct scheduler_dp_module *dpm,
			   size_t stack_size, uint32_t options)
{
	/*
	 * The module, its component and its region are writable by user
	 * threads from here on, so use the objects of the caller and never
	 * read them back from module memory.
	 */
	struct processing_module *mod = dpm->mod;
	struct comp_dev *dev = dpm->dev;
	const struct comp_driver *drv = dpm->drv;
	struct vregion *vreg = dpm->vreg;
	uint32_t comp_id = dpm->comp_id;
	uint16_t core = dpm->core;
	k_thread_stack_t *p_stack;
	struct scheduler_dp_task_memory *task_memory;
	uint8_t *ipc_config_data = NULL;
	k_tid_t thread_id;

	int ret;

	/* the core indexes the DP semaphores */
	if (core >= CONFIG_CORE_COUNT)
		return -EINVAL;

	/* must be called on the same core the task will be bound to */
	__ASSERT_NO_MSG(cpu_get_id() == core);
	__ASSERT_NO_MSG(!k_is_user_context());

	/*
	 * allocate memory
	 * to avoid multiple malloc operations allocate all required memory as a single structure
	 * and return pointer to task_memory->task
	 * As the structure contains zephyr kernel specific data, it must be located in
	 * shared, non cached memory
	 */
	/* before the DP thread exists, which can then write the module */
	struct k_heap *heap = vreg ? NULL : mod->priv.resources.alloc->heap;

	task_memory = dp_task_alloc(vreg, heap, SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
				    sizeof(*task_memory));
	if (!task_memory) {
		LOG_ERR("memory alloc failed");
		return -ENOMEM;
	}

	memset(task_memory, 0, sizeof(*task_memory));

	task_memory->drv = *drv;
	dev->drv = &task_memory->drv;

	/* allocate stack - must be aligned and cached so a separate alloc */
	p_stack = user_stack_allocate(stack_size, options);
	if (!p_stack) {
		LOG_ERR("stack alloc failed");
		ret = -ENOMEM;
		goto e_tmem;
	}

	struct task *ptask = &task_memory->task;

	/* internal SOF task init */
	ret = schedule_task_init(ptask, uid, SOF_SCHEDULE_DP, 0, ops->run, mod, core, options);
	if (ret < 0) {
		LOG_ERR("schedule_task_init failed");
		goto e_stack;
	}

	/*
	 * task_memory, including pdata, is in the module heap, which user
	 * threads can write while this function runs. Keep everything the
	 * kernel uses here or at teardown in kobj and locals, and only mirror
	 * it into pdata for the DP thread.
	 */
	struct task_dp_pdata *pdata = &task_memory->pdata;
	/*
	 * zeroed: fields added later start as 0 or NULL, and with the DP fault
	 * recovery a new record is DP_KOBJ_ALIVE
	 */
	struct scheduler_dp_task_kobj *kobj = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
						      sizeof(*kobj));

	if (!kobj) {
		LOG_ERR("task record alloc failed");
		ret = -ENOMEM;
		goto e_stack;
	}

	kobj->task = ptask;
	kobj->mod = mod;
	/* the DP thread has not run module code yet */
	kobj->dev = dev;
	/* mod->dev->drv is restored from here before task_memory is freed */
	kobj->orig_drv = drv;
	kobj->stack = p_stack;
	kobj->vreg = vregion_get(vreg);
	kobj->heap = heap;
	sys_slist_init(&kobj->fast_get_refs);
	sys_slist_init(&kobj->shared_vregs);
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	sys_dnode_init(&kobj->faulted);
#endif
	kobj->core = core;
	kobj->comp_id = comp_id;

	if (drv->adapter_ops->get_configuration) {
		ipc_config_data = dp_task_alloc(vreg, heap, SOF_MEM_FLAG_USER,
						SOF_IPC_MSG_MAX_SIZE);
		if (!ipc_config_data) {
			LOG_ERR("Failed to allocate memory for get-config");
			ret = -ENOMEM;
			goto e_kobj;
		}
	}
	pdata->ipc_config_data = ipc_config_data;
	kobj->config_data = ipc_config_data;

	kobj->flat = &task_memory->flat;
	pdata->flat = kobj->flat;
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	kobj->pdata = pdata;
#endif

	kobj->event = k_object_alloc(K_OBJ_EVENT);
	if (!kobj->event) {
		LOG_ERR("Event object allocation failed");
		ret = -ENOMEM;
		goto e_config;
	}

	pdata->event = kobj->event;

	kobj->thread = k_object_alloc(K_OBJ_THREAD);
	if (!kobj->thread) {
		LOG_ERR("Thread object allocation failed");
		ret = -ENOMEM;
		goto e_event;
	}
	memset(&kobj->thread->arch, 0, sizeof(kobj->thread->arch));
	pdata->thread = kobj->thread;

	/* success, fill the structures */
	pdata->mod = mod;

	/* initialize other task structures */
	ptask->ops.complete = ops->complete;
	ptask->ops.get_deadline = ops->get_deadline;
	ptask->priv_data = pdata;
	sys_dnode_init(&ptask->list);

	/*
	 * Create a zephyr thread for the task, with the options of the caller:
	 * ptask->flags is in task memory, which user threads can write, and
	 * without K_USER the module code would run in supervisor mode.
	 */
	thread_id = k_thread_create(kobj->thread, p_stack,
				    stack_size, dp_thread_fn, ptask, NULL, NULL,
				    CONFIG_DP_THREAD_PRIORITY, options, K_FOREVER);
	pdata->thread_id = thread_id;
	scheduler_dp_thread_name_set(thread_id, comp_id);

	unsigned int pidx;
	size_t size;
	uintptr_t start;
	bool on_pool = false;

#ifdef CONFIG_SCHED_CPU_MASK
	/* pin the thread to specific core */
	ret = k_thread_cpu_pin(thread_id, core);
	if (ret < 0) {
		LOG_ERR("zephyr task pin to core failed");
		goto e_thread;
	}
#endif

	k_thread_access_grant(thread_id, kobj->event, &dp_sync[core]);
	scheduler_dp_grant(thread_id, core);
#if CONFIG_SOF_USERSPACE_LL
	struct k_thread *thread_ipc = ipc_thread_user(core);

	k_thread_access_grant(thread_ipc, kobj->event, thread_id, &dp_sync[core]);
	scheduler_dp_grant(thread_ipc, core);
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	/* the IPC user thread frees DP tasks, see pipeline_comp_dp_task_free() */
	scheduler_dp_free_lock_grant(thread_ipc, core);
#endif
	/* the LL thread from the kernel-only table, the domain is user-writable */
	scheduler_dp_grant(zephyr_domain_thread_tid_for_core(core), core);
#endif

	struct k_mem_domain *mdom = dp_mdom_alloc();

	if (!mdom) {
		LOG_ERR("objpool allocation failed");
		ret = -ENOMEM;
		goto e_thread;
	}

	on_pool = true;

	mod->mdom = mdom;
	kobj->mdom = mdom;

	if (!mdom->arch.ptables) {
		ret = k_mem_domain_init(mdom, 0, NULL);
		if (ret < 0)
			goto e_thread;
	}

	/*
	 * Module heap partition. Take the region bounds from the kernel-only
	 * struct vregion, not through the allocation context in module memory.
	 */
	if (kobj->vreg)
		vregion_mem_info(kobj->vreg, &size, &start);
	else
		mod_heap_info(mod, &size, &start);
	kobj->mpart[SOF_DP_PART_HEAP] = (struct k_mem_partition){
		.start = (uintptr_t)sys_cache_uncached_ptr_get((void *)start),
		.size = size,
		.attr = K_MEM_PARTITION_P_RW_U_RW,
	};
	kobj->mpart[SOF_DP_PART_HEAP_CACHE] = (struct k_mem_partition){
		.start = start,
		.size = size,
		.attr = K_MEM_PARTITION_P_RW_U_RW | XTENSA_MMU_CACHED_WB,
	};
	/* Host mailbox partition for additional IPC parameters: read-only */
	kobj->mpart[SOF_DP_PART_CFG] = (struct k_mem_partition){
		.start = (uintptr_t)sys_cache_uncached_ptr_get((void *)MAILBOX_HOSTBOX_BASE),
		.size = MAILBOX_HOSTBOX_SIZE,
		.attr = K_MEM_PARTITION_P_RO_U_RO,
	};
	kobj->mpart[SOF_DP_PART_CFG_CACHE] = (struct k_mem_partition){
		.start = (uintptr_t)MAILBOX_HOSTBOX_BASE,
		.size = MAILBOX_HOSTBOX_SIZE,
		.attr = K_MEM_PARTITION_P_RO_U_RO | XTENSA_MMU_CACHED_WB,
	};
#ifdef CONFIG_COLD_STORE_EXECUTE_DRAM
	/*
	 * The __cold_rodata data of the base firmware, read-only, as for the
	 * LL user threads: the module reads its tables there, also in its
	 * fast_get() calls. LLEXT modules get their own from
	 * llext_manager_add_domain().
	 */
	extern char __coldrodata_start[];
	extern char _imr_end[];

	kobj->mpart[SOF_DP_PART_COLDRODATA] = (struct k_mem_partition){
		.start = (uintptr_t)__coldrodata_start,
		.size = ROUND_UP((uintptr_t)_imr_end - (uintptr_t)__coldrodata_start,
				 CONFIG_MMU_PAGE_SIZE),
		.attr = K_MEM_PARTITION_P_RO_U_RO,
	};
#endif

#if CONFIG_SOF_USERSPACE_LL
	/*
	 * The component of the module, in a page of the DP area of the LL
	 * region: read-only, so module code cannot change what the LL and IPC
	 * threads and the kernel read from it. Only the uncached alias, which
	 * the component pointer is. The page goes with this record, see
	 * scheduler_dp_internal_free_kobj().
	 */
	if (zephyr_ll_dp_page_contains(dev))
		kobj->mpart[SOF_DP_PART_DEV] = (struct k_mem_partition){
			.start = (uintptr_t)dev,
			.size = zephyr_ll_dp_page_size(),
			.attr = K_MEM_PARTITION_P_RO_U_RO,
		};
#endif

	for (pidx = 0; pidx < SOF_DP_PART_TYPE_COUNT; pidx++) {
		/* an empty section has no partition */
		if (!kobj->mpart[pidx].size)
			continue;
		ret = k_mem_domain_add_partition(mdom, kobj->mpart + pidx);
		if (ret < 0)
			goto e_dom;
	}

	memcpy(pdata->mpart, kobj->mpart, sizeof(pdata->mpart));

	ret = llext_manager_add_domain(comp_id, mdom);
	if (ret < 0) {
		LOG_ERR("failed to add LLEXT to domain %d", ret);
		goto e_dom;
	}

	/*
	 * Keep this call last, able to fail, otherwise domain will be removed
	 * before its thread
	 */
	ret = k_mem_domain_add_thread(mdom, thread_id);
	if (ret < 0) {
		LOG_ERR("failed to add thread to domain %d", ret);
		goto e_dom;
	}

	/* the DP thread may use its region through the vregion system calls */
	vregion_owner_set(kobj->vreg, thread_id);

	/* publish the record before the thread can run */
	dp_task_kobj_add(kobj);

	/* start the thread, it should immediately stop at the semaphore */
	k_event_init(kobj->event);
	k_thread_start(thread_id);

	/* ptask points into task_memory, so only publish it once it cannot be freed */
	*task = ptask;

	return 0;

e_dom:
	scheduler_dp_domain_free(mod, mdom, kobj->mpart, comp_id);
	on_pool = false;
e_thread:
	if (on_pool)
		dp_mdom_free(mdom);
	k_thread_abort(thread_id);
	k_object_free(kobj->thread);
e_event:
	k_object_free(kobj->event);
e_config:
	dp_task_free(vreg, heap, ipc_config_data);
e_kobj:
	vregion_put(kobj->vreg);
	rfree(kobj);
e_stack:
	user_stack_free(p_stack);
e_tmem:
	/* the copy lives in task_memory, so stop pointing at it before freeing */
	dev->drv = drv;
	dp_task_free(vreg, heap, task_memory);
	return ret;
}

/*
 * Get the objects needed to send an IPC to the DP thread of @mod from the
 * kernel-only record. Returns -EINVAL if @mod has no DP task, -ENODEV if its
 * DP thread has faulted, which only happens with CONFIG_ZEPHYR_DP_FAULT_RECOVERY.
 */
int scheduler_dp_task_ipc_params(const struct processing_module *mod, struct k_event **event,
				 struct ipc4_flat **flat, const void **config_data,
				 unsigned int *core)
{
	struct scheduler_dp_task_kobj kobj;

	if (!dp_task_kobj_peek_mod(mod, &kobj))
		return -EINVAL;

	if (!dp_task_kobj_alive(&kobj))
		return -ENODEV;

	*event = kobj.event;
	*flat = kobj.flat;
	*config_data = kobj.config_data;
	*core = kobj.core;

	return 0;
}

void z_impl_scheduler_dp_tel_sample(void)
{
	struct scheduler_dp_task_kobj *kobj;
	struct vregion *vreg = NULL;
	sys_dnode_t *item;
	k_spinlock_key_t key;

	if (!SCHEDULER_DP_TEL_SAMPLE)
		return;

	key = k_spin_lock(&dp_task_kobj_lock);
	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->thread == k_current_get()) {
			vreg = kobj->vreg;
			break;
		}
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	/* the record and its region outlive the calling DP thread */
	vregion_tel_sample(vreg);
}

int z_impl_scheduler_dp_kick(const struct scheduler_dp_kick *kicks, uint32_t count)
{
	struct scheduler_dp_task_kobj *kobj;
	unsigned int core = cpu_get_id();
	uint32_t now = k_cycle_get_32();
	k_spinlock_key_t key;
	int skipped = 0;
	uint32_t i;

	/* the record cannot be freed while dp_task_kobj_lock is held */
	key = k_spin_lock(&dp_task_kobj_lock);

	for (i = 0; i < count; i++) {
		kobj = dp_task_kobj_find(kicks[i].task);
		/* a faulted DP thread is dead, its objects are about to be freed */
		if (!kobj || kobj->core != core || !dp_task_kobj_alive(kobj)) {
			skipped++;
			continue;
		}

		/*
		 * Overflows are OK. The deadline may be in the past, Zephyr
		 * still schedules the thread with the earliest deadline first.
		 */
		if (kicks[i].flags & SCHEDULER_DP_KICK_DEADLINE)
			k_thread_absolute_deadline_set(kobj->thread, now + kicks[i].deadline);

		if (kicks[i].flags & SCHEDULER_DP_KICK_PROCESS)
			k_event_post(kobj->event, DP_TASK_EVENT_PROCESS);
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	return skipped;
}

unsigned int scheduler_dp_task_count(unsigned int core)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;
	unsigned int count = 0;

	/*
	 * Task memory is only freed after its record is unlinked, so it can be
	 * read here. Only the state value is used, no pointers from it: a
	 * forged state only changes whether that task is counted.
	 */
	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj->core == core && dp_task_kobj_alive(kobj) &&
		    task_is_active(kobj->task))
			count++;
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	return count;
}

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/*
 * DP fault recovery
 *
 * When a DP thread faults, k_sys_fatal_error_handler() calls
 * scheduler_dp_thread_faulted() and z_fatal_error() then aborts the thread.
 * scheduler_dp_thread_faulted() only marks the record of the thread faulted and
 * queues it on the recovery work queue of its core. The work then runs the task
 * part of the module delete path, see scheduler_dp_task_free(), on the dead
 * thread: it removes the task from the DP scheduler, joins the thread and
 * frees the record like the module delete path, see
 * scheduler_dp_internal_free_kobj().
 * With a module region the task memory stays with the module until the host
 * deletes it. The module's IPCs then don't reach a DP thread any more, see
 * scheduler_dp_thread_ipc().
 */

/* A faulted DP thread is aborted before the fatal error handler returns */
#define DP_FAULT_JOIN_TIMEOUT_MS	10

/* DP scheduler data of the calling core, kernel context */
static struct scheduler_dp_data *dp_fault_sch_get(void)
{
#if CONFIG_SOF_USERSPACE_LL
	/* the kernel-only copy, user threads can write the published one */
	struct schedulers **schedulers = arch_user_schedulers_get();

	return schedulers ? scheduler_list_get_data(*schedulers, SOF_SCHEDULE_DP) : NULL;
#else
	return scheduler_get_data(SOF_SCHEDULE_DP);
#endif
}

/*
 * Whether @node can be a neighbour of the task of the @faulted record in the
 * DP task list of @dp_sch: the list head, or the list item of another DP task
 * of the same core. The list items are in task memory, which user threads can
 * write, so they are checked before the kernel writes through them. Caller
 * holds dp_task_kobj_lock.
 */
static bool dp_fault_list_node_valid(struct scheduler_dp_data *dp_sch,
				     const struct scheduler_dp_task_kobj *faulted,
				     const sys_dnode_t *node)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_dnode_t *item;

	if (node == &dp_sch->tasks)
		return true;

	SYS_DLIST_FOR_EACH_NODE(&dp_task_kobj_list, item) {
		kobj = container_of(item, struct scheduler_dp_task_kobj, list);
		if (kobj != faulted && kobj->core == faulted->core &&
		    node == &kobj->task->list)
			return true;
	}

	return false;
}

/*
 * Remove the faulted task from the DP scheduler, like scheduler_dp_task_stop(),
 * and leave the module without a DP task.
 *
 * Unlike scheduler_dp_task_stop(), this doesn't cancel the DP tick source when
 * the last DP task of the core is removed. That takes the LL scheduler lock,
 * while the LL thread takes dp_lock with the LL scheduler lock held when it
 * starts a DP task from a pipeline trigger: taking both here, asynchronously
 * to IPC processing, could deadlock. The module delete path cancels it later,
 * see scheduler_dp_tick_cancel_idle(), until then it keeps running a dummy LL
 * task. Scheduling it again for a new DP task meanwhile is harmless.
 *
 * @return false if the task can't be removed safely: no DP scheduler, or list
 *	   links that don't check out. Then nothing is changed.
 */
static bool dp_fault_task_unlink(struct scheduler_dp_task_kobj *kobj)
{
	struct scheduler_dp_data *dp_sch = dp_fault_sch_get();
	sys_dnode_t *tlist = &kobj->task->list;
	sys_dnode_t *next, *prev;
	unsigned int lock_key;
	k_spinlock_key_t key;
	bool unlinked = true;

	if (!dp_sch) {
		LOG_ERR("comp %#x: no DP scheduler on core %u", kobj->comp_id, kobj->core);
		return false;
	}

	lock_key = scheduler_dp_lock(kobj->core);

	key = k_spin_lock(&dp_task_kobj_lock);

	next = tlist->next;
	prev = tlist->prev;

	/* both NULL if not scheduled, see sys_dnode_init() and sys_dlist_remove() */
	if (next || prev) {
		if (dp_fault_list_node_valid(dp_sch, kobj, next) &&
		    dp_fault_list_node_valid(dp_sch, kobj, prev) &&
		    next->prev == tlist && prev->next == tlist)
			sys_dlist_remove(tlist);
		else
			unlinked = false;
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	if (unlinked) {
		/*
		 * With dp_lock held, which scheduler_dp_task_shedule() also takes:
		 * a pipeline START in the LL thread can't schedule the task again,
		 * it rejects the FREE state, and after this finds no task for the
		 * module. From here on the IPCs to the module return without using
		 * the task too, and the module delete path skips it, see
		 * scheduler_dp_thread_ipc() and pipeline_comp_dp_task_free(). The
		 * IPC thread can preempt this work, so this happens before
		 * anything it could still use is freed.
		 */
		kobj->task->state = SOF_TASK_STATE_FREE;
		kobj->dev->task = NULL;
	}

	scheduler_dp_unlock(lock_key);

	if (!unlinked)
		LOG_ERR("comp %#x: DP task list corrupted, task not removed", kobj->comp_id);

	return unlinked;
}

/*
 * Free the DP task of a faulted DP thread. Called with the DP task freeing
 * lock of its core held, after the record was taken off the faulted list.
 */
static void dp_fault_task_free(struct scheduler_dp_task_kobj *kobj)
{
	struct task *task = kobj->task;
	uint32_t comp_id = kobj->comp_id;
	int ret;

	/*
	 * 1. stop scheduling the task and leave the module without it. If that
	 * can't be done safely, free nothing: the record stays faulted, and the
	 * module delete path frees the task, with the checks it makes for a
	 * live DP thread.
	 */
	if (!dp_fault_task_unlink(kobj)) {
		LOG_ERR("comp %#x: faulted DP task left for the module delete path", comp_id);
		return;
	}

	/*
	 * 2. scheduler_dp_task_stop() sets DP_TASK_EVENT_CANCEL here to make a
	 * live DP thread exit, a dead one doesn't need it.
	 *
	 * 3. the thread was aborted before the fatal error handler returned, so
	 * this returns at once. Required before freeing the thread and its stack.
	 * The record stays valid until it is freed below: the module delete path
	 * and scheduler_dp_task_abort() only take it with the DP task freeing
	 * lock, which this work holds.
	 */
	ret = k_thread_join(kobj->thread, K_MSEC(DP_FAULT_JOIN_TIMEOUT_MS));
	if (ret < 0) {
		LOG_ERR("comp %#x: faulted DP thread still alive (%d), aborting", comp_id, ret);
		k_thread_abort(kobj->thread);
	}

	/*
	 * 4. the record and everything it holds, the same way as the module
	 * delete path, and all from the record, not from the memory of the
	 * faulted module. The record is taken with dp_shared_vreg_lock held, so
	 * no shared region can be mapped into the domain while it is freed. With
	 * a module region the task memory goes with the region when the module
	 * is deleted. Except the component page: the module still uses its
	 * component until the host deletes it, so the record stays, on
	 * dp_task_kobj_recovered, and keeps the page, see dp_task_kobj_recovery().
	 */
	if (!scheduler_dp_internal_free_kobj(task, kobj, true)) {
		LOG_ERR("comp %#x: faulted DP task record not found", comp_id);
		return;
	}

	LOG_INF("comp %#x: faulted DP task freed", comp_id);
}

static void dp_fault_work_fn(struct k_work *work)
{
	struct dp_fault_wq *wq = CONTAINER_OF(work, struct dp_fault_wq, work);
	struct scheduler_dp_task_kobj *kobj;
	k_spinlock_key_t key;

	do {
		/*
		 * Serialized with the module delete path, see
		 * pipeline_comp_dp_task_free(): whichever frees the task first,
		 * the other one doesn't find it any more. Take the record off
		 * the faulted list only with the lock held, so it can't be
		 * freed by the delete path meanwhile.
		 */
		scheduler_dp_free_lock(wq->core);

		key = k_spin_lock(&dp_task_kobj_lock);
		kobj = SYS_DLIST_PEEK_HEAD_CONTAINER(&wq->faulted, kobj, faulted);
		if (kobj)
			sys_dlist_remove(&kobj->faulted);
		k_spin_unlock(&dp_task_kobj_lock, key);

		if (kobj)
			dp_fault_task_free(kobj);

		scheduler_dp_free_unlock(wq->core);
	} while (kobj);
}

/* Thread of the recovery work queue of a core, runs the queue forever */
static void dp_fault_wq_thread(void *p1, void *p2, void *p3)
{
	const struct k_work_queue_config cfg = {
		.name = "dp_fault",
	};
	struct dp_fault_wq *wq = p1;
	k_spinlock_key_t key;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/*
	 * Publish the queue for scheduler_dp_thread_faulted() just before it
	 * runs. No DP thread of this core can fault in between: they have a
	 * lower priority, and this thread only blocks in k_work_queue_run().
	 */
	key = k_spin_lock(&dp_task_kobj_lock);
	dp_fault_wq[wq->core] = wq;
	k_spin_unlock(&dp_task_kobj_lock, key);

	k_work_queue_run(&wq->q, &cfg);
}

int scheduler_dp_fault_wq_init(void)
{
	unsigned int core = cpu_get_id();
	struct dp_fault_wq *wq;
	k_tid_t thread;

	if (dp_fault_wq[core])
		return 0;

	wq = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT, sizeof(*wq));
	if (!wq)
		return -ENOMEM;

	wq->core = core;
	sys_dlist_init(&wq->faulted);
	k_work_init(&wq->work, dp_fault_work_fn);
	k_work_queue_init(&wq->q);

	/*
	 * Above the DP threads, below LL, IPC and IDC. The work must run on
	 * the faulting core, see dp_fault_sch_get(). Pin the thread before it
	 * starts: this runs when a secondary core is brought up, where a thread
	 * that already runs on another core can't be safely suspended to pin it.
	 */
	thread = k_thread_create(&wq->thread, dp_fault_wq_stack[core],
				 K_KERNEL_STACK_SIZEOF(dp_fault_wq_stack[core]),
				 dp_fault_wq_thread, wq, NULL, NULL,
				 CONFIG_DP_THREAD_PRIORITY - 1, 0, K_FOREVER);
#ifdef CONFIG_SCHED_CPU_MASK
	int ret = k_thread_cpu_pin(thread, core);

	if (ret < 0) {
		/* DP faults on this core won't be recovered */
		LOG_ERR("DP fault work queue pin to core %u failed %d", core, ret);
		k_thread_abort(thread);
		rfree(wq);
		return ret;
	}
#endif

	k_thread_start(thread);

	return 0;
}

bool scheduler_dp_thread_faulted(k_tid_t thread)
{
	struct scheduler_dp_task_kobj *kobj;
	struct dp_fault_wq *wq = NULL;
	bool first_fault = false;
	k_spinlock_key_t key;
	uint32_t comp_id = 0;
	bool dp_thread;

	/*
	 * Exception context on the faulting core. Other cores keep creating,
	 * deleting and kicking DP tasks, so the record list is only walked
	 * with dp_task_kobj_lock held. This core can't already hold it: the
	 * fault came from user mode, and the kernel only holds the lock with
	 * interrupts locked, outside of user code. Nothing is freed here, the
	 * thread and its stack are still in use until z_fatal_error() aborts it.
	 */
	key = k_spin_lock(&dp_task_kobj_lock);

	kobj = dp_task_kobj_find_thread(thread);
	dp_thread = kobj != NULL;
	if (kobj && kobj->state == DP_KOBJ_ALIVE) {
		first_fault = true;
		comp_id = kobj->comp_id;
		/*
		 * So that the IPCs to the module don't wait for the dead thread,
		 * see scheduler_dp_thread_ipc(). Through the pointer kept in the
		 * record: task->priv_data is user-writable. NULL for test records.
		 */
		if (kobj->pdata)
			kobj->pdata->faulted = true;
		wq = dp_fault_wq[kobj->core];
		if (wq) {
			kobj->state = DP_KOBJ_FAULTED;
			sys_dlist_append(&wq->faulted, &kobj->faulted);
		}
	}

	k_spin_unlock(&dp_task_kobj_lock, key);

	if (!first_fault)
		return dp_thread;

	if (wq) {
		/*
		 * Interrupts are locked here, so this doesn't reschedule. The
		 * queue is pinned to this core: the work only runs after the
		 * exception has returned, when the thread has been aborted.
		 */
		k_work_submit_to_queue(&wq->q, &wq->work);
		LOG_ERR("DP thread %p of comp %#x faulted, freeing its DP task", thread, comp_id);
	} else {
		/* the module delete path still frees it */
		LOG_ERR("DP thread %p of comp %#x faulted, no recovery work queue",
			thread, comp_id);
	}

	return true;
}
#endif /* CONFIG_ZEPHYR_DP_FAULT_RECOVERY */

#if CONFIG_SOF_BOOT_TEST_STANDALONE
/* Add a DP task record for zephyr/test/userspace/test_dp_kick.c */
int scheduler_dp_test_record_add(struct task *task, struct k_event *event,
				 struct k_thread *thread, uint16_t core,
				 struct processing_module *mod)
{
	struct scheduler_dp_task_kobj *kobj = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
						      sizeof(*kobj));

	if (!kobj)
		return -ENOMEM;

	kobj->task = task;
	kobj->event = event;
	kobj->thread = thread;
	kobj->core = core;
	kobj->mod = mod;
	sys_slist_init(&kobj->fast_get_refs);
	sys_slist_init(&kobj->shared_vregs);
#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
	sys_dnode_init(&kobj->faulted);
#endif
	dp_task_kobj_add(kobj);

	return 0;
}

/* The memory domain of the DP thread, fast_put() unmaps the copies from it */
void scheduler_dp_test_record_mdom(struct task *task, struct k_mem_domain *mdom)
{
	k_spinlock_key_t key = k_spin_lock(&dp_task_kobj_lock);
	struct scheduler_dp_task_kobj *kobj = dp_task_kobj_find(task);

	if (kobj)
		kobj->mdom = mdom;

	k_spin_unlock(&dp_task_kobj_lock, key);
}

void scheduler_dp_test_record_del(struct task *task)
{
	struct scheduler_dp_task_kobj *kobj;
	sys_snode_t *node;

	k_mutex_lock(&dp_shared_vreg_lock, K_FOREVER);
	kobj = dp_task_kobj_take(task, NULL);
	k_mutex_unlock(&dp_shared_vreg_lock);

	if (!kobj)
		return;

	/* the test references are not real copies */
	while ((node = sys_slist_get(&kobj->fast_get_refs)))
		rfree(CONTAINER_OF(node, struct dp_fast_get_ref, node));

	while ((node = sys_slist_get(&kobj->shared_vregs)))
		rfree(CONTAINER_OF(node, struct dp_shared_vreg_ref, node));

	rfree(kobj);
}
#endif

#ifdef CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

/*
 * mod_free() follows the module's resource and allocator pointers in
 * supervisor mode. They are user-writable, so at least check that they
 * point to memory the caller can access.
 */
static void scheduler_dp_mod_vrfy(struct processing_module *mod, struct vregion *vreg)
{
	K_OOPS(K_SYSCALL_MEMORY_WRITE(mod, sizeof(*mod)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(mod->dev, sizeof(*mod->dev)));
	K_OOPS(K_SYSCALL_MEMORY_READ(mod->dev->drv, sizeof(*mod->dev->drv)));

	struct mod_alloc_ctx *alloc = mod->priv.resources.alloc;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(alloc, sizeof(*alloc)));
	if (alloc->heap && !vreg) {
		size_t h_size = 0;
		uintptr_t h_start;

		mod_heap_info(mod, &h_size, &h_start);
		if (h_size)
			K_OOPS(K_SYSCALL_MEMORY_WRITE(h_start, h_size));
	}
	if (vreg) {
		size_t vr_size = 0;
		uintptr_t vr_start;

		vregion_mem_info(vreg, &vr_size, &vr_start);
		K_OOPS(K_SYSCALL_MEMORY_WRITE(vr_start, vr_size));
	}
}

void z_vrfy_scheduler_dp_internal_free(struct task *task)
{
	struct scheduler_dp_task_kobj kobj;

	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	/*
	 * Do not read task->priv_data: the kernel objects come from the
	 * kernel-only record, and an unknown task pointer is rejected.
	 */
	K_OOPS(!dp_task_kobj_peek(task, &kobj));

	/*
	 * A DP thread holds its own thread and event objects, so it would pass
	 * the checks below for its own task. Freeing would then abort the
	 * caller after the record is unlinked, leaking everything it holds.
	 */
	K_OOPS(kobj.thread == k_current_get());

	/*
	 * The caller must have been granted the task's objects. Check before
	 * unlinking the record, so an unauthorized call leaves it intact.
	 */
	K_OOPS(K_SYSCALL_OBJ(kobj.event, K_OBJ_EVENT));
	K_OOPS(K_SYSCALL_OBJ_INIT(kobj.thread, K_OBJ_THREAD));
	scheduler_dp_mod_vrfy(kobj.mod, kobj.vreg);

	K_OOPS(!scheduler_dp_internal_free_kobj(task, &kobj, false));
}
#include <zephyr/syscalls/scheduler_dp_internal_free_mrsh.c>

/* no arguments, a caller without a DP task record samples nothing */
void z_vrfy_scheduler_dp_tel_sample(void)
{
	z_impl_scheduler_dp_tel_sample();
}
#include <zephyr/syscalls/scheduler_dp_tel_sample_mrsh.c>

int z_vrfy_scheduler_dp_kick(const struct scheduler_dp_kick *kicks, uint32_t count)
{
	struct scheduler_dp_kick kkicks[SCHEDULER_DP_KICK_MAX];

	/* without user-space LL, only the kernel LL scheduler kicks DP tasks */
	K_OOPS(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL));
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_LL);

	K_OOPS(K_SYSCALL_VERIFY(count <= ARRAY_SIZE(kkicks)));
	K_OOPS(k_usermode_from_copy(kkicks, kicks, count * sizeof(kkicks[0])));

	return z_impl_scheduler_dp_kick(kkicks, count);
}
#include <zephyr/syscalls/scheduler_dp_kick_mrsh.c>

int z_vrfy_scheduler_dp_vregion_map(struct processing_module *mod, struct vregion *vreg)
{
	int ret;

	/* without user-space LL, only kernel IPC code maps shared DP vregions */
	K_OOPS(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL));
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	if (!vregion_verify_pin(vreg))
		return -EINVAL;

	ret = scheduler_dp_vregion_map_internal(mod, vreg, true);
	vregion_unpin(vreg);

	return ret;
}
#include <zephyr/syscalls/scheduler_dp_vregion_map_mrsh.c>

void z_vrfy_scheduler_dp_vregion_unmap(struct processing_module *mod, struct vregion *vreg)
{
	K_OOPS(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL));
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	if (!vregion_verify_pin(vreg))
		return;

	z_impl_scheduler_dp_vregion_unmap(mod, vreg);
	vregion_unpin(vreg);
}
#include <zephyr/syscalls/scheduler_dp_vregion_unmap_mrsh.c>

#if CONFIG_ZEPHYR_DP_FAULT_RECOVERY
/* @dev is only compared with the record keys, never dereferenced */
int z_vrfy_scheduler_dp_task_core(const struct comp_dev *dev)
{
	/* the IPC user thread frees DP tasks, see pipeline_comp_dp_task_free() */
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	return z_impl_scheduler_dp_task_core(dev);
}
#include <zephyr/syscalls/scheduler_dp_task_core_mrsh.c>

/* @dev is only compared with the record keys, never dereferenced */
void z_vrfy_scheduler_dp_recovered_free(const struct comp_dev *dev)
{
	/* the IPC user thread deletes modules, see pipeline_comp_dp_task_free() */
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);

	z_impl_scheduler_dp_recovered_free(dev);
}
#include <zephyr/syscalls/scheduler_dp_recovered_free_mrsh.c>
#endif

#if CONFIG_FAST_GET && CONFIG_SOF_VREGION_OWNER_HEAP && FAST_GET_STAGED
/* Kill the caller unless it is the DP thread of @mod, by the kernel-only record */
static void fast_get_dp_caller_check(struct processing_module *mod)
{
	struct scheduler_dp_task_kobj copy;

	K_OOPS(!dp_task_kobj_peek_mod(mod, &copy) || copy.thread != k_current_get());
}

const void *z_vrfy_fast_get_dp(struct processing_module *mod, const void *dram_ptr, size_t size)
{
	fast_get_dp_caller_check(mod);
	K_OOPS(K_SYSCALL_MEMORY_READ(dram_ptr, size));

	return z_impl_fast_get_dp(mod, dram_ptr, size);
}
#include <zephyr/syscalls/fast_get_dp_mrsh.c>

int z_vrfy_fast_put_dp(struct processing_module *mod, const void *sram_ptr)
{
	fast_get_dp_caller_check(mod);

	return z_impl_fast_put_dp(mod, sram_ptr);
}
#include <zephyr/syscalls/fast_put_dp_mrsh.c>
#endif
#endif /* CONFIG_USERSPACE */
