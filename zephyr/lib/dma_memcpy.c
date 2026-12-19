// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Large memory copies with the memory to memory DSP paging DMA.
 *
 * The DMA only copies bursts of at least two transfers that are aligned to
 * their own size, so it copies the cache line aligned part of a copy where the
 * source and destination share a burst alignment, and the CPU the unaligned
 * head and tail.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <sof/lib/dma_memcpy.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/util.h>

#include <adsp_memory.h>

LOG_MODULE_REGISTER(dma_memcpy, CONFIG_SOF_LOG_LEVEL);

/* The longest burst the DSP fabric accepts */
#define DMA_MEMCPY_MAX_BURST	64

/* The longest block, the DesignWare block size field is 17 bits in bytes */
#define DMA_MEMCPY_MAX_BLOCK	ROUND_DOWN(BIT_MASK(17), DMA_MEMCPY_MAX_BURST)

#define DMA_MEMCPY_TIMEOUT	K_MSEC(250)

/* longer than the longest transfer, a full descriptor pool of blocks */
#define DMA_MEMCPY_STOP_TIMEOUT_MS	200

#define DMA_MEMCPY_MAX_BLOCKS	CONFIG_DMA_DW_LLI_POOL_SIZE

static const struct device *const dma_dev = DEVICE_DT_GET(DT_NODELABEL(dpdma0));

static struct dma_memcpy_state {
	struct k_mutex lock;
	struct k_sem done;
	struct dma_block_config blocks[DMA_MEMCPY_MAX_BLOCKS];
	int channel;
	int status;
	uint32_t copy_align;
	uint32_t max_blocks;
	bool ready;
	bool failed;
} state = {
	.lock = Z_MUTEX_INITIALIZER(state.lock),
	.done = Z_SEM_INITIALIZER(state.done, 0, 1),
	.channel = -1,
};

static void dma_memcpy_callback(const struct device *dev, void *user_data, uint32_t channel,
				int status)
{
	state.status = status;
	k_sem_give(&state.done);
}

static bool dma_memcpy_init(void)
{
	uint32_t max_blocks;

	if (state.ready || state.failed) {
		return state.ready;
	}

	if (!device_is_ready(dma_dev) ||
	    dma_get_attribute(dma_dev, DMA_ATTR_COPY_ALIGNMENT, &state.copy_align) != 0 ||
	    dma_get_attribute(dma_dev, DMA_ATTR_MAX_BLOCK_COUNT, &max_blocks) != 0) {
		LOG_WRN("DMA not available, using memcpy");
		state.failed = true;
		return false;
	}

	state.channel = dma_request_channel(dma_dev, NULL);
	if (state.channel < 0) {
		LOG_WRN("no DMA channel, using memcpy");
		state.failed = true;
		return false;
	}

	state.max_blocks = MIN(max_blocks, DMA_MEMCPY_MAX_BLOCKS);
	state.ready = true;

	return true;
}

/*
 * Waking from idle on the completion interrupt takes far longer than a short
 * copy, so poll for completion for a while before sleeping until it.
 */
static int dma_memcpy_wait(void)
{
	const uint64_t end = k_cycle_get_64() + k_us_to_cyc_ceil64(CONFIG_SOF_DMA_MEMCPY_POLL_US);

	while (k_cycle_get_64() < end) {
		if (k_sem_take(&state.done, K_NO_WAIT) == 0) {
			return 0;
		}
	}

	return k_sem_take(&state.done, DMA_MEMCPY_TIMEOUT);
}

/*
 * The channel did not stop, so it may still be writing to the destination. The
 * caller must not get the buffers back before it has stopped: keep trying for
 * longer than any transfer takes, then give up on the firmware.
 */
static void dma_memcpy_quiesce(void)
{
	const int64_t end = k_uptime_get() + DMA_MEMCPY_STOP_TIMEOUT_MS;

	do {
		if (dma_stop(dma_dev, state.channel) == 0) {
			return;
		}
		k_msleep(1);
	} while (k_uptime_get() < end);

	LOG_ERR("DMA channel %d cannot be stopped", state.channel);
	k_panic();
}

/*
 * Copy 'size' bytes with the DMA, in as many transfers as the descriptor pool
 * requires. Both addresses and the size are multiples of 'align'.
 */
static int dma_memcpy_dma(uintptr_t dst, uintptr_t src, size_t size, size_t align)
{
	const size_t max_block = ROUND_DOWN(DMA_MEMCPY_MAX_BLOCK, align);
	struct dma_config cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		/* the smallest copy is a burst of two transfers of the widest size */
		.source_data_size = state.copy_align / 2,
		.dest_data_size = state.copy_align / 2,
		.head_block = &state.blocks[0],
		.dma_callback = dma_memcpy_callback,
	};
	int ret;

	/* keep the controller powered for the whole copy rather than per transfer */
	ret = pm_device_runtime_get(dma_dev);
	if (ret < 0) {
		return ret;
	}

	while (size > 0) {
		uint32_t count = 0;

		while (size > 0 && count < state.max_blocks) {
			const size_t len = MIN(size, max_block);

			state.blocks[count] = (struct dma_block_config) {
				.source_address = src,
				.dest_address = dst,
				.block_size = len,
			};
			if (count > 0) {
				state.blocks[count - 1].next_block = &state.blocks[count];
			}

			src += len;
			dst += len;
			size -= len;
			count++;
		}

		cfg.block_count = count;
		state.status = -EINPROGRESS;
		k_sem_reset(&state.done);

		ret = dma_config(dma_dev, state.channel, &cfg);
		if (ret == 0) {
			ret = dma_start(dma_dev, state.channel);
		}
		if (ret == 0 && dma_memcpy_wait() != 0) {
			ret = -ETIMEDOUT;
		}
		if (ret == 0) {
			ret = state.status;
		}

		if (dma_stop(dma_dev, state.channel) != 0) {
			/* the channel cannot be trusted any more */
			state.ready = false;
			state.failed = true;
			ret = ret ? ret : -EIO;
			dma_memcpy_quiesce();
		}

		if (ret != 0) {
			break;
		}
	}

	(void)pm_device_runtime_put(dma_dev);

	return ret;
}

/*
 * The DMA beats the CPU on much shorter copies from IMR, which the CPU reads at
 * a fraction of the DMA rate, than on copies within SRAM.
 */
static size_t dma_memcpy_min_size(const void *src, size_t size)
{
	const uintptr_t s = (uintptr_t)sys_cache_cached_ptr_get((void *)src);

	if (s < L3_MEM_BASE_ADDR + L3_MEM_SIZE && s + size > L3_MEM_BASE_ADDR) {
		return CONFIG_SOF_DMA_MEMCPY_MIN_SIZE;
	}

	return CONFIG_SOF_DMA_MEMCPY_SRAM_MIN_SIZE;
}

void dma_memcpy(void *dst, const void *src, size_t size)
{
	const uintptr_t d = (uintptr_t)dst;
	const uintptr_t s = (uintptr_t)src;
	size_t align, line, head, body, tail;
	uint64_t start;
	int ret;

	/* user threads cannot use the DMA */
	if (size < dma_memcpy_min_size(src, size) || k_is_user_context()) {
		memcpy(dst, src, size);
		return;
	}

	/* the longest burst both buffers can be aligned to */
	align = DMA_MEMCPY_MAX_BURST;
	if ((d ^ s) != 0) {
		align = MIN(BIT(find_lsb_set(d ^ s) - 1), align);
	}

	k_mutex_lock(&state.lock, K_FOREVER);

	if (!dma_memcpy_init() || align < state.copy_align) {
		k_mutex_unlock(&state.lock);
		memcpy(dst, src, size);
		return;
	}

	/*
	 * The DMA writes the destination behind the cache. Only give it whole
	 * cache lines so that no line holds both data it writes and data the CPU
	 * may write meanwhile. The burst alignment divides the line size.
	 */
	line = MAX(sys_cache_data_line_size_get(), align);
	head = (line - (d & (line - 1))) & (line - 1);
	if (size < head + line) {
		k_mutex_unlock(&state.lock);
		memcpy(dst, src, size);
		return;
	}

	body = ROUND_DOWN(size - head, line);
	tail = size - head - body;

	memcpy(dst, src, head);
	memcpy((uint8_t *)dst + head + body, (const uint8_t *)src + head + body, tail);

	/*
	 * The DMA reads and writes memory: write back the source, which may have
	 * been modified through the cache, and the destination including the CPU
	 * copied head and tail and any dirty line shared with neighbouring data.
	 */
	sys_cache_data_flush_range((void *)(s + head), body);
	sys_cache_data_flush_and_invd_range(dst, size);

	start = k_cycle_get_64();
	ret = dma_memcpy_dma(d + head, s + head, body, align);

	/* drop any line of the destination fetched before or during the copy */
	sys_cache_data_invd_range((void *)(d + head), body);

	k_mutex_unlock(&state.lock);

	if (ret != 0) {
		LOG_ERR("DMA copy of %zu bytes failed %d, using memcpy", body, ret);
		memcpy((uint8_t *)dst + head, (const uint8_t *)src + head, body);
		return;
	}

	if (IS_ENABLED(CONFIG_SOF_DMA_MEMCPY_STATS)) {
		LOG_INF("%zu bytes %p -> %p, %zu by DMA in %llu us", size, src, dst, body,
			k_cyc_to_us_ceil64(k_cycle_get_64() - start));
	}
}
