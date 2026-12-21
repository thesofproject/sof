// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Check dma_memcpy() copies unaligned and odd sized buffers correctly.
 */

#include <stdint.h>
#include <string.h>

#include <sof/boot_test.h>
#include <sof/lib/dma_memcpy.h>
#include <rtos/alloc.h>

#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

LOG_MODULE_DECLARE(sof_boot_test, CONFIG_SOF_LOG_LEVEL);

static void fill(uint8_t *buf, size_t len, uint32_t seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * 13U + seed);
	}
}

/* unaligned and odd sized copies take the CPU path for the ends */
ZTEST(sof_boot, dma_memcpy)
{
	static const size_t offs[] = {0, 1, 3, 8, 60};
	/* long enough for copies from SRAM to use the DMA */
	const size_t len = CONFIG_SOF_DMA_MEMCPY_SRAM_MIN_SIZE + 4096 + 5;
	uint8_t *src = rballoc_align(SOF_MEM_FLAG_KERNEL, len + 64, 64);
	uint8_t *dst = rballoc_align(SOF_MEM_FLAG_KERNEL, len + 128, 64);

	if (!src || !dst) {
		rfree(dst);
		rfree(src);
		ztest_test_skip();
		return;
	}

	ARRAY_FOR_EACH(offs, s) {
		ARRAY_FOR_EACH(offs, d) {
			fill(src, len + 64, offs[s] + offs[d]);
			memset(dst, 0, len + 128);
			dma_memcpy(dst + offs[d], src + offs[s], len);
			zassert_mem_equal(dst + offs[d], src + offs[s], len, "src +%zu dst +%zu",
					  offs[s], offs[d]);
			zassert_equal(dst[offs[d] + len], 0, "overrun src +%zu dst +%zu", offs[s],
				      offs[d]);
		}
	}

	rfree(dst);
	rfree(src);
}
