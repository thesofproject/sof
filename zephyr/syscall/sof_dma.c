// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2025 Intel Corporation.

#include <sof/lib/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>
#include <zephyr/sys/math_extras.h>

#ifdef CONFIG_SOF_USERSPACE_INTERFACE_DMA

/*
 * Note: struct sof_dma (the dma[] array) is writable by user threads. The
 * validators below must not read any of its fields. They use the kernel-only
 * struct sof_dma_kinfo state, and call the Zephyr DMA API directly on the
 * device found there, instead of the z_impl_sof_dma_*() wrappers, which
 * would read dma->z_dev again.
 */

/* @return true if the calling thread was granted access to the DMA device */
static inline bool sof_dma_dev_has_access(const struct device *z_dev)
{
	return z_dev && k_object_is_valid(z_dev, K_OBJ_DRIVER_DMA);
}

/* Check that @dma is a dma[] element the caller may use, return its kernel state */
static const struct sof_dma_kinfo *sof_dma_vrfy(struct sof_dma *dma)
{
	const struct sof_dma_kinfo *kinfo = sof_dma_kinfo_get(dma);

	K_OOPS(!kinfo);
	K_OOPS(!sof_dma_dev_has_access(kinfo->z_dev));

	return kinfo;
}

/*
 * Check @channel against the channel count in the driver's kernel-only
 * context. Zephyr DMA drivers only assert on the channel number, and
 * asserts are compiled out in production builds.
 */
static const struct device *sof_dma_chan_vrfy(struct sof_dma *dma, uint32_t channel)
{
	const struct device *z_dev = sof_dma_vrfy(dma)->z_dev;
	const struct dma_context *ctx = z_dev->data;

	K_OOPS(!ctx || ctx->magic != DMA_MAGIC);
	K_OOPS(ctx->dma_channels < 0 || channel >= (uint32_t)ctx->dma_channels);

	return z_dev;
}

static inline struct sof_dma *z_vrfy_sof_dma_get(uint32_t dir, uint32_t cap,
						 uint32_t dev, uint32_t flags)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	struct sof_dma *dma = z_impl_sof_dma_get(dir, cap, dev, flags);

	/*
	 * note: Usually validation is done first, but here
	 * z_impl_sof_dma_get() is first called with unvalidated input
	 * arguments on purpose. This is done to reuse the existing SOF
	 * code to track DMA kernel objects. When called from
	 * user-space, we use existing functionality to look up the
	 * kernel object, but add an extra layer to check for access
	 * permission.
	 */
	if (dma) {
		const struct sof_dma_kinfo *kinfo = sof_dma_kinfo_get(dma);

		if (kinfo && sof_dma_dev_has_access(kinfo->z_dev))
			return dma;

		/* no access, release reference on error */
		z_impl_sof_dma_put(dma);
	}

	return NULL;
}
#include <zephyr/syscalls/sof_dma_get_mrsh.c>

static inline void z_vrfy_sof_dma_put(struct sof_dma *dma)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	sof_dma_vrfy(dma);

	z_impl_sof_dma_put(dma);
}
#include <zephyr/syscalls/sof_dma_put_mrsh.c>

static inline int z_vrfy_sof_dma_get_attribute(struct sof_dma *dma, uint32_t type, uint32_t *value)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_vrfy(dma)->z_dev;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(value, sizeof(*value)));

	return dma_get_attribute(z_dev, type, value);
}
#include <zephyr/syscalls/sof_dma_get_attribute_mrsh.c>

static inline int z_vrfy_sof_dma_request_channel(struct sof_dma *dma, uint32_t stream_tag)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_vrfy(dma)->z_dev;

	return dma_request_channel(z_dev, &stream_tag);
}
#include <zephyr/syscalls/sof_dma_request_channel_mrsh.c>

static inline void z_vrfy_sof_dma_release_channel(struct sof_dma *dma,
				    uint32_t channel)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	dma_release_channel(z_dev, channel);
}
#include <zephyr/syscalls/sof_dma_release_channel_mrsh.c>

/**
 * Creates a deep copy of the DMA transfer blocks in kernel address space,
 * based on the DMA config description given as argument.
 *
 * All pointers in 'cfg' are validated for access permission, and if
 * ok, contents is copied to a kernel side object.
 *
 * @arg cfg kernel object for DMA configuration that contains
 *      user-space pointers to DMA transfer objects
 * @return array of kernel DMA block/transfer config objects
 */
static inline struct dma_block_config *deep_copy_dma_blk_cfg_list(struct dma_config *cfg)
{
	struct dma_block_config *kern_cfg;
	struct dma_block_config *kern_next, *user_next;
	size_t alloc_size;
	uint32_t i;

	if (!cfg->block_count)
		return NULL;

	/*
	 * block_count is user-controlled, so compute the allocation size
	 * with an overflow check. Without it, a large block_count would
	 * wrap the product on 32-bit size_t, yield an undersized buffer,
	 * and let the copy loop below overflow the kernel heap.
	 */
	if (size_mul_overflow(sizeof(*kern_cfg), cfg->block_count, &alloc_size))
		return NULL;

	kern_cfg = rmalloc(0, alloc_size);
	if (!kern_cfg)
		return NULL;

	user_next = cfg->head_block;
	for (i = 0, kern_next = kern_cfg; i < cfg->block_count; i++, kern_next++) {
		/*
		 * The user list must contain exactly block_count entries.
		 * A list that terminates early (NULL before the count is
		 * reached) is rejected so the kernel copy and block_count
		 * stay consistent and the driver never walks past the copy.
		 */
		if (!user_next)
			goto err;

		if (k_usermode_from_copy(kern_next, user_next, sizeof(*kern_next)))
			goto err;

		/* check access permissions for DMA src/dest memory */
		switch (cfg->channel_direction) {
		case MEMORY_TO_MEMORY:
			if (K_SYSCALL_MEMORY_WRITE((void *)kern_next->dest_address,
						   kern_next->block_size))
				goto err;
			COMPILER_FALLTHROUGH;
		case MEMORY_TO_PERIPHERAL:
		case MEMORY_TO_HOST:
			if (K_SYSCALL_MEMORY_READ((void *)kern_next->source_address,
						  kern_next->block_size))
				goto err;
			break;
		case PERIPHERAL_TO_MEMORY:
		case HOST_TO_MEMORY:
			if (K_SYSCALL_MEMORY_WRITE((void *)kern_next->dest_address,
						   kern_next->block_size))
				goto err;
			break;
		default:
			goto err;
		}

		/*
		 * kern_next->next_block now holds the untrusted user-space
		 * pointer copied above. Never let the kernel walk it: relink
		 * every block to the kernel copy so the list can never point
		 * outside the kern_cfg array.
		 */
		user_next = kern_next->next_block;

		if (i + 1 < cfg->block_count) {
			/* link to the next kernel block */
			kern_next->next_block = kern_next + 1;
		} else {
			/*
			 * Last block: the user list must end here, either
			 * NULL-terminated or cyclic back to the first block.
			 */
			if (user_next == cfg->head_block)
				kern_next->next_block = kern_cfg;
			else if (!user_next)
				kern_next->next_block = NULL;
			else
				goto err;
		}
	}

	/* set transfer list to point to first kernel transfer config object */
	cfg->head_block = kern_cfg;

	return kern_cfg;

err:
	/* do not call K_OOPS until kernel memory is freed */
	rfree(kern_cfg);
	return NULL;
}

/*
 * @return true if @kinfo's device supports transfer direction @dir, and the
 * validators can check every address the device will use for it
 */
static bool sof_dma_dir_allowed(const struct sof_dma_kinfo *kinfo, uint32_t dir)
{
	switch (dir) {
	case MEMORY_TO_MEMORY:
		return kinfo->dir & SOF_DMA_DIR_MEM_TO_MEM;
	case MEMORY_TO_HOST:
		return kinfo->dir & SOF_DMA_DIR_LMEM_TO_HMEM;
	case HOST_TO_MEMORY:
		return kinfo->dir & SOF_DMA_DIR_HMEM_TO_LMEM;
	case MEMORY_TO_PERIPHERAL:
	case PERIPHERAL_TO_MEMORY:
		/*
		 * The peripheral side address (FIFO) is not validated. That is
		 * safe for HDA link DMA, which has no such address, but not
		 * for general purpose DMA, which would transfer to or from any
		 * address given. Refuse those until FIFO addresses are checked
		 * against a kernel-side list.
		 */
		if (!(kinfo->caps & SOF_DMA_CAP_HDA))
			return false;
		return kinfo->dir & (dir == MEMORY_TO_PERIPHERAL ?
				     SOF_DMA_DIR_MEM_TO_DEV : SOF_DMA_DIR_DEV_TO_MEM);
	default:
		return false;
	}
}

static inline int z_vrfy_sof_dma_config(struct sof_dma *dma, uint32_t channel,
					struct dma_config *config)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	struct dma_block_config *blk_cfgs;
	struct dma_config kern_cfg = { 0 };
	struct dma_config user_cfg;
	int ret;

	const struct sof_dma_kinfo *kinfo = sof_dma_vrfy(dma);
	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	K_OOPS(k_usermode_from_copy(&user_cfg, config, sizeof(user_cfg)));

	/*
	 * Drivers such as Intel HDA ignore channel_direction and program the
	 * buffer field that matches the device's own direction. Require the
	 * two to match, so the validated address is the one the HW uses.
	 */
	K_OOPS(!sof_dma_dir_allowed(kinfo, user_cfg.channel_direction));

	/* use only DMA config attributes that are safe to use from user-space */
	kern_cfg.dma_slot = user_cfg.dma_slot;
	kern_cfg.channel_direction = user_cfg.channel_direction;
	kern_cfg.cyclic = user_cfg.cyclic;
	kern_cfg.source_data_size = user_cfg.source_data_size;
	kern_cfg.dest_data_size = user_cfg.dest_data_size;
	kern_cfg.source_burst_length = user_cfg.source_burst_length;
	kern_cfg.dest_burst_length = user_cfg.dest_burst_length;
	kern_cfg.block_count = user_cfg.block_count;
	kern_cfg.head_block = user_cfg.head_block;

	/* validate and copy transfer blocks to kernel */
	blk_cfgs = deep_copy_dma_blk_cfg_list(&kern_cfg);
	K_OOPS(blk_cfgs == NULL);

	ret = dma_config(z_dev, channel, &kern_cfg);

	rfree(blk_cfgs);

	return ret;
}
#include <zephyr/syscalls/sof_dma_config_mrsh.c>

static inline int z_vrfy_sof_dma_start(struct sof_dma *dma, uint32_t channel)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);
	bool ltr_added = sof_dma_ltr_start(dma, channel);
	int ret = dma_start(z_dev, channel);

	if (ret && ltr_added)
		sof_dma_ltr_stop(dma, channel);

	return ret;
}
#include <zephyr/syscalls/sof_dma_start_mrsh.c>

static inline int z_vrfy_sof_dma_stop(struct sof_dma *dma, uint32_t channel)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);
	int ret = dma_stop(z_dev, channel);

	if (!ret)
		sof_dma_ltr_stop(dma, channel);

	return ret;
}
#include <zephyr/syscalls/sof_dma_stop_mrsh.c>

static inline int z_vrfy_sof_dma_get_status(struct sof_dma *dma, uint32_t channel,
					     struct dma_status *stat)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	K_OOPS(K_SYSCALL_MEMORY_WRITE(stat, sizeof(*stat)));

	return dma_get_status(z_dev, channel, stat);
}
#include <zephyr/syscalls/sof_dma_get_status_mrsh.c>

static inline int z_vrfy_sof_dma_reload(struct sof_dma *dma, uint32_t channel, size_t size)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	return dma_reload(z_dev, channel, 0, 0, size);
}
#include <zephyr/syscalls/sof_dma_reload_mrsh.c>

static inline int z_vrfy_sof_dma_suspend(struct sof_dma *dma, uint32_t channel)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	return dma_suspend(z_dev, channel);
}
#include <zephyr/syscalls/sof_dma_suspend_mrsh.c>

static inline int z_vrfy_sof_dma_resume(struct sof_dma *dma, uint32_t channel)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	const struct device *z_dev = sof_dma_chan_vrfy(dma, channel);

	return dma_resume(z_dev, channel);
}
#include <zephyr/syscalls/sof_dma_resume_mrsh.c>

static inline int z_vrfy_sof_dma_idle(struct sof_dma *dma, uint32_t channel, bool idle)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);

	/* validates @dma and @channel, the device is not needed */
	sof_dma_chan_vrfy(dma, channel);

	return sof_dma_ltr_idle(dma, channel, idle);
}
#include <zephyr/syscalls/sof_dma_idle_mrsh.c>

#endif /* CONFIG_SOF_USERSPACE_INTERFACE_DMA */
