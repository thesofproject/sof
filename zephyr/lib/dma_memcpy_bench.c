// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Compare the throughput of dma_memcpy() with memcpy() for copies from IMR and
 * within SRAM, with cold caches as when loading a module. Runs in its own
 * thread a few seconds after boot and logs the results.
 */

#include <stdint.h>
#include <string.h>

#include <sof/lib/dma_memcpy.h>
#include <sof/lib/fast-get.h>
#include <rtos/alloc.h>
#include <sof/kernel/lib/vpage.h>

#include <zephyr/cache.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_DECLARE(dma_memcpy, CONFIG_SOF_LOG_LEVEL);

static void fill(uint8_t *buf, size_t len, uint32_t seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * 13U + seed);
	}
}

#define BENCH_MAX	(1024 * 1024)
#define BENCH_RUNS	4

/* Time one copy in microseconds with both buffers out of the data cache */
static uint32_t timed_copy(void *dst, const void *src, size_t len, bool dma)
{
	uint64_t start;

	sys_cache_data_flush_and_invd_range((void *)src, len);
	sys_cache_data_flush_and_invd_range(dst, len);

	start = k_cycle_get_64();
	if (dma) {
		dma_memcpy(dst, src, len);
	} else {
		memcpy(dst, src, len);
		/* the copy is only complete once it is in memory */
		sys_cache_data_flush_range(dst, len);
	}

	return k_cyc_to_us_ceil32(k_cycle_get_64() - start);
}

static void bench(const char *name, uint8_t *dst, uint8_t *src, size_t max)
{
	for (size_t len = 4096; len <= max; len *= 2) {
		uint32_t t_cpu = UINT32_MAX, t_dma = UINT32_MAX;

		for (int i = 0; i < BENCH_RUNS; i++) {
			fill(src, len, len + i);
			sys_cache_data_flush_range(src, len);

			memset(dst, 0, len);
			t_cpu = MIN(t_cpu, timed_copy(dst, src, len, false));

			memset(dst, 0, len);
			t_dma = MIN(t_dma, timed_copy(dst, src, len, true));
			if (memcmp(dst, src, len) != 0) {
				LOG_ERR("DMABENCH %s %zu bytes: data mismatch", name, len);
				return;
			}
		}

		LOG_INF("DMABENCH %s %7zu bytes: memcpy %6u us %4u MB/s, dma %6u us %4u MB/s",
			name, len, t_cpu, (uint32_t)(len / MAX(t_cpu, 1U)), t_dma,
			(uint32_t)(len / MAX(t_dma, 1U)));
	}
}

static K_THREAD_STACK_DEFINE(bench_stack, 2048);
static struct k_thread bench_thread;

/* fast_get() of objects in IMR, which copies them into SRAM */
static void bench_fast_get(uint8_t *imr, uint8_t *dst, size_t max)
{
	for (size_t len = 4096; len <= max; len *= 4) {
		uint32_t t_get = UINT32_MAX, t_cpu = UINT32_MAX;

		for (int i = 0; i < BENCH_RUNS; i++) {
			const uint8_t *copy;
			uint64_t start;

			fill(imr, len, len + i);
			sys_cache_data_flush_and_invd_range(imr, len);

			start = k_cycle_get_64();
			copy = fast_get(NULL, imr, len);
			t_get = MIN(t_get, k_cyc_to_us_ceil32(k_cycle_get_64() - start));
			if (!copy || memcmp(copy, imr, len) != 0) {
				LOG_ERR("DMABENCH fast_get %zu bytes: %s", len,
					copy ? "data mismatch" : "failed");
				if (copy) {
					fast_put(NULL, NULL, copy);
				}
				return;
			}
			fast_put(NULL, NULL, copy);

			t_cpu = MIN(t_cpu, timed_copy(dst, imr, len, false));

			/* let the log drain, allocations can log on every call */
			k_msleep(20);
		}

		LOG_INF("DMABENCH fast_get %7zu bytes: %6u us, memcpy alone %6u us", len, t_get,
			t_cpu);
	}
}

/* Allocate the largest buffer up to BENCH_MAX bytes the heap can give */
static void *bench_alloc(uint32_t flags, size_t *size)
{
	for (*size = BENCH_MAX; *size >= 4096; *size /= 2) {
		void *p = rballoc_align(flags, *size, 64);

		if (p) {
			return p;
		}
	}

	return NULL;
}

static void bench_run(void *p1, void *p2, void *p3)
{
	size_t imr_size, src_size;
	uint8_t *imr = bench_alloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_L3, &imr_size);
	/* module code and data are loaded into virtual pages */
	size_t dst_size = BENCH_MAX;
	uint8_t *dst = NULL;

	for (; dst_size >= 4096 && !dst; dst_size /= 2) {
		dst = vpage_alloc(dst_size / CONFIG_MM_DRV_PAGE_SIZE);
	}
	dst_size *= 2;
	uint8_t *src = bench_alloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_LARGE_BUFFER, &src_size);

	LOG_INF("DMABENCH imr %p %zu, dst %p %zu, src %p %zu", imr, imr_size, dst, dst_size, src,
		src_size);
	if (dst && imr) {
		bench("imr->sram", dst, imr, MIN(imr_size, dst_size));
	}
	if (dst && src) {
		bench("sram->sram", dst, src, MIN(src_size, dst_size));
	}
	if (dst && imr) {
		bench_fast_get(imr, dst, MIN(imr_size, dst_size));
	}
	if (dst && imr) {
		static const size_t offs[] = {0, 1, 3, 8, 60, 4093};
		const size_t len = 5 * 4096 + 5;
		int bad = 0;

		/* the copies start up to 4 KiB in, and the check reads one byte past */
		if (imr_size < len + 4096 || dst_size < len + 4096 + 1) {
			LOG_WRN("DMABENCH buffers too small for the unaligned copies");
			goto out;
		}

		ARRAY_FOR_EACH(offs, s) {
			ARRAY_FOR_EACH(offs, d) {
				fill(imr, len + 4096, offs[s] + offs[d]);
				memset(dst, 0, len + 4096 + 1);
				dma_memcpy(dst + offs[d], imr + offs[s], len);
				if (memcmp(dst + offs[d], imr + offs[s], len) != 0 ||
				    dst[offs[d] + len] != 0 || (offs[d] && dst[offs[d] - 1] != 0)) {
					LOG_ERR("DMABENCH unaligned src +%zu dst +%zu bad", offs[s],
						offs[d]);
					bad++;
				}
			}
		}
		LOG_INF("DMABENCH unaligned copies: %d bad", bad);
	}
out:
	LOG_INF("DMABENCH done");

	rfree(src);
	vpage_free(dst);
	rfree(imr);
}

static int bench_init(void)
{
	k_thread_create(&bench_thread, bench_stack, K_THREAD_STACK_SIZEOF(bench_stack), bench_run,
			NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_SECONDS(3));
	return 0;
}

SYS_INIT(bench_init, APPLICATION, 99);
