// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <sof/lib/vregion.h>
#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

/*
 * Every validator pins the vregion with vregion_verify_pin() for the
 * duration of the call, so a concurrent vregion_put() from another thread
 * cannot free the vregion while the implementation uses it. The pin is
 * counted separately from references, so such a vregion_put() can not
 * consume it either.
 *
 * The allocation calls are also open to the owner DP thread of a region,
 * for its lifetime allocator only. The other calls are for the LL and IPC
 * user threads only.
 */

/*
 * For the calls of the LL and IPC user threads. SOF_SYSCALL_CALLER_CHECK()
 * uses the caller registry of user-space LL. Without user-space LL there are
 * no such user threads, but the owner heap of the DP regions enables these
 * system calls for the DP threads, so no user thread may make them.
 */
#if CONFIG_SOF_USERSPACE_LL
#define VREGION_CALLER_INFRA_CHECK() SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA)
#else
#define VREGION_CALLER_INFRA_CHECK() K_OOPS(true)
#endif

static inline void *z_vrfy_vregion_alloc_align(struct vregion *vr, size_t size, size_t alignment)
{
	void *ptr;

	if (!vregion_verify_pin(vr)) {
		VREGION_CALLER_INFRA_CHECK();
		return NULL;
	}

	if (vregion_owner_check(vr))
		ptr = z_impl_vregion_alloc_align(vr, size, alignment);
	else
		ptr = vregion_lifetime_alloc_align(vr, size, alignment, false);

	vregion_unpin(vr);

	return ptr;
}
#include <zephyr/syscalls/vregion_alloc_align_mrsh.c>

static inline void *z_vrfy_vregion_alloc_coherent_align(struct vregion *vr,
							size_t size, size_t alignment)
{
	void *ptr;

	if (!vregion_verify_pin(vr)) {
		VREGION_CALLER_INFRA_CHECK();
		return NULL;
	}

	if (vregion_owner_check(vr))
		ptr = z_impl_vregion_alloc_coherent_align(vr, size, alignment);
	else
		ptr = vregion_lifetime_alloc_align(vr, size, alignment, true);

	vregion_unpin(vr);

	return ptr;
}
#include <zephyr/syscalls/vregion_alloc_coherent_align_mrsh.c>

static inline void z_vrfy_vregion_free(struct vregion *vr, void *ptr)
{
	if (!vregion_verify_pin(vr)) {
		VREGION_CALLER_INFRA_CHECK();
		return;
	}

	if (vregion_owner_check(vr))
		z_impl_vregion_free(vr, ptr);
	else
		vregion_lifetime_free(vr, ptr);

	vregion_unpin(vr);
}
#include <zephyr/syscalls/vregion_free_mrsh.c>

struct vregion *z_vrfy_vregion_get(struct vregion *vr)
{
	bool ok;

	VREGION_CALLER_INFRA_CHECK();

	if (!vregion_verify_pin(vr))
		return NULL;

	ok = vregion_pinned_get(vr);
	vregion_unpin(vr);

	return ok ? vr : NULL;
}
#include <zephyr/syscalls/vregion_get_mrsh.c>

struct vregion *z_vrfy_vregion_put(struct vregion *vr)
{
	int ret;

	VREGION_CALLER_INFRA_CHECK();

	if (!vregion_verify_pin(vr))
		return NULL;

	/* drop the caller's reference, freeing is left to the unpin */
	ret = vregion_pinned_put(vr);
	vregion_unpin(vr);

	/* releasing a reference the caller does not hold */
	K_OOPS(ret < 0);

	return ret ? vr : NULL;
}
#include <zephyr/syscalls/vregion_put_mrsh.c>

struct vregion *z_vrfy_vregion_create_map(uintptr_t *vreg_start, size_t *vreg_size,
					  uint32_t flags)
{
	VREGION_CALLER_INFRA_CHECK();

	K_OOPS(K_SYSCALL_MEMORY_WRITE(vreg_start, sizeof(*vreg_start)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(vreg_size, sizeof(*vreg_size)));

	/*
	 * The region memory is mapped into the LL memory domain, so the
	 * kernel must not run its interim heap. The DP module regions have
	 * an owner heap, so no user thread needs a kernel-run one.
	 */
	BUILD_ASSERT(!IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP) ||
		     !IS_ENABLED(CONFIG_ZEPHYR_DP_SCHEDULER) ||
		     IS_ENABLED(CONFIG_SOF_VREGION_OWNER_HEAP),
		     "DP module regions need the owner heap with user-space LL");
	if (IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP))
		K_OOPS(!(flags & (VREGION_FLAG_USER_HEAP | VREGION_FLAG_OWNER_HEAP)));

	return z_impl_vregion_create_map(vreg_start, vreg_size, flags);
}
#include <zephyr/syscalls/vregion_create_map_mrsh.c>

void z_vrfy_vregion_set_interim(struct vregion *vr)
{
	VREGION_CALLER_INFRA_CHECK();

	if (vregion_verify_pin(vr)) {
		z_impl_vregion_set_interim(vr);
		vregion_unpin(vr);
	}
}
#include <zephyr/syscalls/vregion_set_interim_mrsh.c>

int z_vrfy_vregion_interim_get(struct vregion *vr, uintptr_t *start, size_t *size)
{
	int ret;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(start, sizeof(*start)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(size, sizeof(*size)));

	if (!vregion_verify_pin(vr)) {
		VREGION_CALLER_INFRA_CHECK();
		return -EINVAL;
	}

	ret = vregion_interim_get_caller(vr, start, size,
					 vregion_owner_check(vr) ? VREGION_CALLER_INFRA :
								   VREGION_CALLER_OWNER);
	vregion_unpin(vr);

	return ret;
}
#include <zephyr/syscalls/vregion_interim_get_mrsh.c>
