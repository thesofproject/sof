// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <sof/lib/alloc.h>
#include <sof/audio/buffer.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/ring_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <ipc/stream.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>

#define TEST_CHUNK_SIZE 64
#define PIPELINE_CHUNK_BYTES 192 /* 1 ms at 48 kHz, 2 ch, S16_LE */
#define PIPELINE_CHUNK_SAMPLES (PIPELINE_CHUNK_BYTES / sizeof(int16_t))
#define PIPELINE_TOTAL_CHUNKS 64
#define DP_THREAD_STACK_SIZE 4096

K_THREAD_STACK_DEFINE(dp1_thread_stack, DP_THREAD_STACK_SIZE);
K_THREAD_STACK_DEFINE(dp2_thread_stack, DP_THREAD_STACK_SIZE);

struct test_dp_endpoint {
	struct comp_driver drv;
	struct mod_alloc_ctx alloc;
	struct processing_module mod;
	struct comp_dev dev;
};

static void test_dp_endpoint_init(struct test_dp_endpoint *ep, uint16_t state)
{
	memset(ep, 0, sizeof(*ep));
	ep->dev.drv = &ep->drv;
	ep->dev.mod = &ep->mod;
	ep->dev.state = state;
	ep->dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_DP;
	ep->mod.dev = &ep->dev;
	ep->mod.priv.resources.alloc = &ep->alloc;
}

static void circular_write(void *data_ptr, void *buf_start, size_t buf_size,
			   const uint8_t *src, size_t len)
{
	uint8_t *dst = data_ptr;
	uint8_t *end = (uint8_t *)buf_start + buf_size;
	size_t head = MIN(len, (size_t)(end - dst));

	memcpy(dst, src, head);
	if (len > head)
		memcpy(buf_start, src + head, len - head);
}

static void circular_read(const void *data_ptr, const void *buf_start, size_t buf_size,
			  uint8_t *dst, size_t len)
{
	const uint8_t *src = data_ptr;
	const uint8_t *end = (const uint8_t *)buf_start + buf_size;
	size_t head = MIN(len, (size_t)(end - src));

	memcpy(dst, src, head);
	if (len > head)
		memcpy(dst + head, buf_start, len - head);
}

/**
 * @brief Verify metadata-only comp_buffer lifecycle and strict zero-size rejection in buffer_alloc
 */
ZTEST(dp_buffer_suite, test_buffer_alloc_empty_lifecycle)
{
	struct comp_buffer *buf;

	/* Regular buffer_alloc() must continue rejecting zero-size requests */
	zassert_is_null(buffer_alloc(NULL, 0, 0, PLATFORM_DCACHE_ALIGN, BUFFER_USAGE_NOT_SHARED));

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_NOT_SHARED);
	zassert_not_null(buf);
	zassert_is_null(audio_stream_get_addr(&buf->stream));
	zassert_equal(audio_stream_get_size(&buf->stream), 0);
	zassert_is_null(buf->stream.end_addr);

	/* Zeroing, resetting, and freeing a metadata-only comp_buffer must be safe */
	buffer_zero(buf);
	audio_buffer_reset(&buf->audio_buffer);
	buffer_free(buf);
}

/**
 * @brief Verify dual-side shared ring_buffer attachment and duplicate attach rejection
 */
ZTEST(dp_buffer_suite, test_dp_to_dp_attach_and_duplicate_reject)
{
	struct test_dp_endpoint sink_ep;
	struct comp_buffer *buf;
	struct ring_buffer *rb;

	test_dp_endpoint_init(&sink_ep, COMP_STATE_READY);

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_NOT_SHARED);
	zassert_not_null(buf);

	rb = ring_buffer_create(&sink_ep.dev, TEST_CHUNK_SIZE, TEST_CHUNK_SIZE,
				BUFFER_USAGE_NOT_SHARED, 1);
	zassert_not_null(rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), 0);

	/* Attaching a second time on either side must fail */
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), -EINVAL);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), -EINVAL);

	/* Both sink and source APIs must resolve directly to the shared ring_buffer */
	zassert_equal_ptr(audio_buffer_get_sink(&buf->audio_buffer),
			  audio_buffer_get_sink(&rb->audio_buffer));
	zassert_equal_ptr(audio_buffer_get_source(&buf->audio_buffer),
			  audio_buffer_get_source(&rb->audio_buffer));

	/* Must free the shared ring_buffer exactly once (verified under ASan/LSan) */
	buffer_free(buf);
}

/**
 * @brief Verify zero-copy DP-to-DP data flow, sync no-op, wrap-around, and deduplicated reset
 */
ZTEST(dp_buffer_suite, test_dp_to_dp_zero_copy_stream_and_wrap)
{
	struct test_dp_endpoint sink_ep;
	struct comp_buffer *buf;
	struct ring_buffer *rb;
	struct sof_sink *snk;
	struct sof_source *src;
	uint8_t tx[TEST_CHUNK_SIZE];
	uint8_t rx[TEST_CHUNK_SIZE];

	test_dp_endpoint_init(&sink_ep, COMP_STATE_ACTIVE);

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_NOT_SHARED);
	zassert_not_null(buf);

	rb = ring_buffer_create(&sink_ep.dev, TEST_CHUNK_SIZE, TEST_CHUNK_SIZE,
				BUFFER_USAGE_NOT_SHARED, 2);
	zassert_not_null(rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), 0);

	snk = audio_buffer_get_sink(&buf->audio_buffer);
	src = audio_buffer_get_source(&buf->audio_buffer);

	/* Run enough chunks to wrap past rb->data_buffer_size */
	for (uint32_t iter = 0; iter < 6; iter++) {
		void *w_ptr, *w_start;
		const void *r_ptr, *r_start;
		size_t w_size, r_size;

		for (size_t i = 0; i < sizeof(tx); i++)
			tx[i] = (uint8_t)((iter * 37 + i) & 0xff);

		zassert_equal(sink_get_buffer(snk, sizeof(tx), &w_ptr, &w_start, &w_size), 0);
		circular_write(w_ptr, w_start, w_size, tx, sizeof(tx));
		zassert_equal(sink_commit_buffer(snk, sizeof(tx)), 0);

		/* LL-cycle sync must be a no-op and leave data intact in ring_buffer */
		zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer, SIZE_MAX), 0);
		zassert_equal(source_get_data_available(src), sizeof(tx));

		zassert_equal(source_get_data(src, sizeof(rx), &r_ptr, &r_start, &r_size), 0);
		circular_read(r_ptr, r_start, r_size, rx, sizeof(rx));
		zassert_mem_equal(rx, tx, sizeof(tx));
		zassert_equal(source_release_data(src, sizeof(rx)), 0);
		zassert_equal(source_get_data_available(src), 0);
	}

	/* Produce one chunk, then reset and confirm ring_buffer is emptied cleanly */
	{
		void *w_ptr, *w_start;
		size_t w_size;

		zassert_equal(sink_get_buffer(snk, sizeof(tx), &w_ptr, &w_start, &w_size), 0);
		zassert_equal(sink_commit_buffer(snk, sizeof(tx)), 0);
		zassert_equal(source_get_data_available(src), sizeof(tx));

		audio_buffer_reset(&buf->audio_buffer);
		zassert_equal(source_get_data_available(src), 0);
		zassert_equal(sink_get_free_size(snk), rb->data_buffer_size);
	}

	buffer_free(buf);
}

/**
 * @brief Verify ring_buffer peer state queries and symmetric sink/source unbind hooks
 */
ZTEST(dp_buffer_suite, test_ring_buffer_state_and_unbind)
{
	struct test_dp_endpoint producer_ep;
	struct test_dp_endpoint consumer_ep;
	struct comp_buffer *buf;
	struct ring_buffer *rb;
	struct sof_sink *snk;
	struct sof_source *src;

	test_dp_endpoint_init(&producer_ep, COMP_STATE_ACTIVE);
	test_dp_endpoint_init(&consumer_ep, COMP_STATE_PREPARE);

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_SHARED);
	zassert_not_null(buf);

	rb = ring_buffer_create(&consumer_ep.dev, TEST_CHUNK_SIZE, TEST_CHUNK_SIZE,
				BUFFER_USAGE_SHARED, 3);
	zassert_not_null(rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), 0);

	snk = audio_buffer_get_sink(&buf->audio_buffer);
	src = audio_buffer_get_source(&buf->audio_buffer);

	/* Unbound endpoints must report COMP_STATE_NOT_EXIST */
	zassert_equal(source_get_comp_state(src), COMP_STATE_NOT_EXIST);
	zassert_equal(sink_get_comp_state(snk), COMP_STATE_NOT_EXIST);

	zassert_equal(sink_bind(snk, &producer_ep.mod), 0);
	zassert_equal(source_bind(src, &consumer_ep.mod), 0);

	/* Each side queries its peer component state */
	zassert_equal(source_get_comp_state(src), COMP_STATE_ACTIVE);
	zassert_equal(sink_get_comp_state(snk), COMP_STATE_PREPARE);

	producer_ep.dev.state = COMP_STATE_PAUSED;
	consumer_ep.dev.state = COMP_STATE_ACTIVE;
	zassert_equal(source_get_comp_state(src), COMP_STATE_PAUSED);
	zassert_equal(sink_get_comp_state(snk), COMP_STATE_ACTIVE);

	/* Symmetric unbind runs both sink and source cache invalidation hooks */
	zassert_equal(sink_unbind(snk), 0);
	zassert_equal(source_unbind(src), 0);

	zassert_equal(source_get_comp_state(src), COMP_STATE_NOT_EXIST);
	zassert_equal(sink_get_comp_state(snk), COMP_STATE_NOT_EXIST);

	buffer_free(buf);
}

/**
 * @brief Verify audio_buffer_sink_get_lft() zero-rate guard and normal calculation
 */
ZTEST(dp_buffer_suite, test_audio_buffer_sink_get_lft_guard)
{
	struct test_dp_endpoint sink_ep;
	struct comp_buffer *buf;
	struct ring_buffer *rb;
	struct sof_sink *snk;
	struct sof_ipc_stream_params params;
	void *w_ptr, *w_start;
	size_t w_size;

	test_dp_endpoint_init(&sink_ep, COMP_STATE_ACTIVE);

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_NOT_SHARED);
	zassert_not_null(buf);

	/* 192 bytes = 1 ms at 48 kHz, 2ch, S16_LE; 384 bytes = 2 ms */
	rb = ring_buffer_create(&sink_ep.dev, 384, 384, BUFFER_USAGE_NOT_SHARED, 4);
	zassert_not_null(rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), 0);

	snk = audio_buffer_get_sink(&buf->audio_buffer);

	/* Unconfigured rate (0 Hz) must return UINT32_MAX without dividing by zero */
	zassert_equal(sink_get_last_feeding_time(snk), UINT32_MAX);

	memset(&params, 0, sizeof(params));
	params.rate = 48000;
	params.channels = 2;
	params.frame_fmt = SOF_IPC_FRAME_S16_LE;
	zassert_equal(buffer_set_params(buf, &params, BUFFER_UPDATE_FORCE), 0);

	zassert_equal(sink_get_last_feeding_time(snk), 0);

	zassert_equal(sink_get_buffer(snk, 384, &w_ptr, &w_start, &w_size), 0);
	zassert_equal(sink_commit_buffer(snk, 384), 0);
	zassert_equal(sink_get_last_feeding_time(snk), 2000);

	buffer_free(buf);
}

/**
 * @brief Verify ring_buffer_create_ctx() with explicit/NULL alloc ctx and zero-size rejection
 */
ZTEST(dp_buffer_suite, test_ring_buffer_create_ctx_lifecycle)
{
	struct mod_alloc_ctx alloc = { 0 };
	struct ring_buffer *rb;

	/* Zero min_available and min_free_space must fail cleanly without leaking */
	zassert_is_null(ring_buffer_create_ctx(&alloc, 0, 0, 0, BUFFER_USAGE_NOT_SHARED, 5));

	/* Explicit alloc context */
	rb = ring_buffer_create_ctx(&alloc, 0, TEST_CHUNK_SIZE, TEST_CHUNK_SIZE,
				    BUFFER_USAGE_SHARED, 6);
	zassert_not_null(rb);
	zassert_true(audio_buffer_is_shared(&rb->audio_buffer));
	zassert_equal_ptr(rb->audio_buffer.alloc, &alloc);
	audio_buffer_free(&rb->audio_buffer);

	/* NULL alloc context fallback */
	rb = ring_buffer_create_ctx(NULL, 0, TEST_CHUNK_SIZE, TEST_CHUNK_SIZE,
				    BUFFER_USAGE_NOT_SHARED, 7);
	zassert_not_null(rb);
	zassert_false(audio_buffer_is_shared(&rb->audio_buffer));
	audio_buffer_free(&rb->audio_buffer);
}

struct dp_worker_ctx {
	struct sof_source *src;
	struct sof_sink *snk;
	size_t chunk_bytes;
	uint32_t total_chunks;
	uint32_t chunks_done;
	int err;
	bool stage_two;
};

static void dp_worker_entry(void *p1, void *p2, void *p3)
{
	struct dp_worker_ctx *ctx = p1;
	int16_t scratch[PIPELINE_CHUNK_SAMPLES];
	uint32_t spins = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (ctx->chunks_done < ctx->total_chunks) {
		const void *r_ptr, *r_start;
		void *w_ptr, *w_start;
		size_t r_size, w_size;
		int ret;

		if (source_get_data_available(ctx->src) < ctx->chunk_bytes ||
		    sink_get_free_size(ctx->snk) < ctx->chunk_bytes) {
			if (++spins > 200000) {
				ctx->err = -ETIMEDOUT;
				return;
			}
			k_yield();
			continue;
		}

		ret = source_get_data(ctx->src, ctx->chunk_bytes, &r_ptr, &r_start, &r_size);
		if (ret) {
			ctx->err = ret;
			return;
		}
		circular_read(r_ptr, r_start, r_size, (uint8_t *)scratch, ctx->chunk_bytes);
		ret = source_release_data(ctx->src, ctx->chunk_bytes);
		if (ret) {
			ctx->err = ret;
			return;
		}

		for (size_t i = 0; i < PIPELINE_CHUNK_SAMPLES; i++) {
			if (!ctx->stage_two)
				scratch[i] = (int16_t)(scratch[i] + 100);
			else
				scratch[i] = (int16_t)(scratch[i] * 2);
		}

		ret = sink_get_buffer(ctx->snk, ctx->chunk_bytes, &w_ptr, &w_start, &w_size);
		if (ret) {
			ctx->err = ret;
			return;
		}
		circular_write(w_ptr, w_start, w_size, (const uint8_t *)scratch, ctx->chunk_bytes);
		ret = sink_commit_buffer(ctx->snk, ctx->chunk_bytes);
		if (ret) {
			ctx->err = ret;
			return;
		}

		ctx->chunks_done++;
		spins = 0;
	}
}

/**
 * @brief Verify two concurrent DP worker threads streaming through a shared cross-core
 *        LL(core 0) -> DP1(core 1) -> DP2(core 2) -> LL(core 0) pipeline
 */
ZTEST(dp_buffer_suite, test_dp_to_dp_two_threads_cross_core_pipeline)
{
	struct test_dp_endpoint dp1_ep;
	struct test_dp_endpoint dp2_ep;
	struct mod_alloc_ctx shared_alloc = { 0 };
	struct comp_buffer *in_buf, *mid_buf, *out_buf;
	struct ring_buffer *in_rb, *mid_rb, *out_rb;
	struct sof_ipc_stream_params params;
	struct k_thread dp1_thread, dp2_thread;
	struct dp_worker_ctx dp1_ctx = { 0 };
	struct dp_worker_ctx dp2_ctx = { 0 };
	struct sof_sink *ll_in_snk;
	struct sof_source *ll_out_src;
	int16_t tx_samples[PIPELINE_CHUNK_SAMPLES];
	int16_t rx_samples[PIPELINE_CHUNK_SAMPLES];
	uint32_t sent_chunks = 0;
	uint32_t recv_chunks = 0;
	uint32_t ticks = 0;

	test_dp_endpoint_init(&dp1_ep, COMP_STATE_ACTIVE);
	test_dp_endpoint_init(&dp2_ep, COMP_STATE_ACTIVE);
	dp1_ep.dev.ipc_config.core = 1;
	dp2_ep.dev.ipc_config.core = 2;

	/* 1) LL(core 0) -> DP1(core 1) hybrid buffer */
	in_buf = buffer_alloc(NULL, 2 * PIPELINE_CHUNK_BYTES, 0,
			      PLATFORM_DCACHE_ALIGN, BUFFER_USAGE_SHARED);
	zassert_not_null(in_buf);
	in_rb = ring_buffer_create(&dp1_ep.dev, PIPELINE_CHUNK_BYTES, PIPELINE_CHUNK_BYTES,
				   BUFFER_USAGE_SHARED, 10);
	zassert_not_null(in_rb);
	zassert_equal(audio_buffer_attach_secondary_buffer(&in_buf->audio_buffer, false,
							   &in_rb->audio_buffer), 0);

	/* 2) DP1(core 1) -> DP2(core 2) zero-copy shared DP-to-DP buffer */
	mid_buf = buffer_alloc_empty(&shared_alloc, 0, BUFFER_USAGE_SHARED);
	zassert_not_null(mid_buf);
	mid_rb = ring_buffer_create_ctx(&shared_alloc, 0, PIPELINE_CHUNK_BYTES,
					PIPELINE_CHUNK_BYTES, BUFFER_USAGE_SHARED, 11);
	zassert_not_null(mid_rb);
	zassert_equal(audio_buffer_attach_secondary_buffer(&mid_buf->audio_buffer, true,
							   &mid_rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&mid_buf->audio_buffer, false,
							   &mid_rb->audio_buffer), 0);

	/* 3) DP2(core 2) -> LL(core 0) hybrid buffer */
	out_buf = buffer_alloc(NULL, 2 * PIPELINE_CHUNK_BYTES, 0,
			       PLATFORM_DCACHE_ALIGN, BUFFER_USAGE_SHARED);
	zassert_not_null(out_buf);
	out_rb = ring_buffer_create(&dp2_ep.dev, PIPELINE_CHUNK_BYTES, PIPELINE_CHUNK_BYTES,
				    BUFFER_USAGE_SHARED, 12);
	zassert_not_null(out_rb);
	zassert_equal(audio_buffer_attach_secondary_buffer(&out_buf->audio_buffer, true,
							   &out_rb->audio_buffer), 0);

	/* Configure stream parameters across all three pipeline edges */
	memset(&params, 0, sizeof(params));
	params.rate = 48000;
	params.channels = 2;
	params.frame_fmt = SOF_IPC_FRAME_S16_LE;
	zassert_equal(buffer_set_params(in_buf, &params, BUFFER_UPDATE_FORCE), 0);
	zassert_equal(buffer_set_params(mid_buf, &params, BUFFER_UPDATE_FORCE), 0);
	zassert_equal(buffer_set_params(out_buf, &params, BUFFER_UPDATE_FORCE), 0);

	/* Bind DP1 (core 1) and DP2 (core 2) to their source/sink endpoints */
	dp1_ctx.src = audio_buffer_get_source(&in_buf->audio_buffer);
	dp1_ctx.snk = audio_buffer_get_sink(&mid_buf->audio_buffer);
	dp1_ctx.chunk_bytes = PIPELINE_CHUNK_BYTES;
	dp1_ctx.total_chunks = PIPELINE_TOTAL_CHUNKS;
	dp1_ctx.stage_two = false;

	dp2_ctx.src = audio_buffer_get_source(&mid_buf->audio_buffer);
	dp2_ctx.snk = audio_buffer_get_sink(&out_buf->audio_buffer);
	dp2_ctx.chunk_bytes = PIPELINE_CHUNK_BYTES;
	dp2_ctx.total_chunks = PIPELINE_TOTAL_CHUNKS;
	dp2_ctx.stage_two = true;

	zassert_equal(source_bind(dp1_ctx.src, &dp1_ep.mod), 0);
	zassert_equal(sink_bind(dp1_ctx.snk, &dp1_ep.mod), 0);
	zassert_equal(source_bind(dp2_ctx.src, &dp2_ep.mod), 0);
	zassert_equal(sink_bind(dp2_ctx.snk, &dp2_ep.mod), 0);

	/* Verify cross-core peer state resolution through shared mid_buf */
	zassert_equal(source_get_comp_state(dp2_ctx.src), COMP_STATE_ACTIVE);
	zassert_equal(sink_get_comp_state(dp1_ctx.snk), COMP_STATE_ACTIVE);

	/*
	 * Launch DP1 and DP2 worker threads concurrently at matching priority
	 * so k_yield() schedules all three threads cooperatively.
	 */
	int prio = k_thread_priority_get(k_current_get());

	k_thread_create(&dp1_thread, dp1_thread_stack, K_THREAD_STACK_SIZEOF(dp1_thread_stack),
			dp_worker_entry, &dp1_ctx, NULL, NULL,
			prio, 0, K_NO_WAIT);
	k_thread_create(&dp2_thread, dp2_thread_stack, K_THREAD_STACK_SIZEOF(dp2_thread_stack),
			dp_worker_entry, &dp2_ctx, NULL, NULL,
			prio, 0, K_NO_WAIT);

	ll_in_snk = audio_buffer_get_sink(&in_buf->audio_buffer);
	ll_out_src = audio_buffer_get_source(&out_buf->audio_buffer);

	/* Simulate LL pipeline ticks feeding in_buf, syncing edges, and draining out_buf */
	while (recv_chunks < PIPELINE_TOTAL_CHUNKS) {
		zassert_true(++ticks < 200000, "pipeline stalled at sent=%u recv=%u",
			     sent_chunks, recv_chunks);

		if (sent_chunks < PIPELINE_TOTAL_CHUNKS &&
		    sink_get_free_size(ll_in_snk) >= PIPELINE_CHUNK_BYTES) {
			void *w_ptr, *w_start;
			size_t w_size;

			for (size_t i = 0; i < PIPELINE_CHUNK_SAMPLES; i++) {
				uint32_t sample_idx = sent_chunks * PIPELINE_CHUNK_SAMPLES + i;

				tx_samples[i] = (int16_t)(sample_idx % 1000);
			}

			zassert_equal(sink_get_buffer(ll_in_snk, PIPELINE_CHUNK_BYTES,
						      &w_ptr, &w_start, &w_size), 0);
			circular_write(w_ptr, w_start, w_size,
				       (const uint8_t *)tx_samples, PIPELINE_CHUNK_BYTES);
			zassert_equal(sink_commit_buffer(ll_in_snk, PIPELINE_CHUNK_BYTES), 0);
			sent_chunks++;
		}

		/* LL -> DP1 sync, DP1 -> DP2 zero-copy no-op sync, DP2 -> LL sync */
		zassert_equal(audio_buffer_sync_secondary_buffer(&in_buf->audio_buffer,
								 SIZE_MAX), 0);
		zassert_equal(audio_buffer_sync_secondary_buffer(&mid_buf->audio_buffer,
								 SIZE_MAX), 0);
		zassert_equal(audio_buffer_sync_secondary_buffer(&out_buf->audio_buffer,
								 PIPELINE_CHUNK_BYTES), 0);

		/* Verify LFT stays valid on the DP-to-DP link while streaming */
		zassert_not_equal(sink_get_last_feeding_time(dp1_ctx.snk), UINT32_MAX);

		if (source_get_data_available(ll_out_src) >= PIPELINE_CHUNK_BYTES) {
			const void *r_ptr, *r_start;
			size_t r_size;

			zassert_equal(source_get_data(ll_out_src, PIPELINE_CHUNK_BYTES,
						      &r_ptr, &r_start, &r_size), 0);
			circular_read(r_ptr, r_start, r_size,
				      (uint8_t *)rx_samples, PIPELINE_CHUNK_BYTES);
			zassert_equal(source_release_data(ll_out_src, PIPELINE_CHUNK_BYTES), 0);

			for (size_t i = 0; i < PIPELINE_CHUNK_SAMPLES; i++) {
				uint32_t sample_idx = recv_chunks * PIPELINE_CHUNK_SAMPLES + i;
				int16_t expected = (int16_t)(((sample_idx % 1000) + 100) * 2);

				zassert_equal(rx_samples[i], expected,
					      "sample mismatch at chunk %u idx %zu",
					      recv_chunks, i);
			}
			recv_chunks++;
		}

		k_yield();
	}

	zassert_equal(k_thread_join(&dp1_thread, K_MSEC(2000)), 0);
	zassert_equal(k_thread_join(&dp2_thread, K_MSEC(2000)), 0);
	zassert_equal(dp1_ctx.err, 0);
	zassert_equal(dp2_ctx.err, 0);
	zassert_equal(dp1_ctx.chunks_done, PIPELINE_TOTAL_CHUNKS);
	zassert_equal(dp2_ctx.chunks_done, PIPELINE_TOTAL_CHUNKS);

	/* Symmetric unbind and leak-free teardown of all 3 buffers */
	zassert_equal(source_unbind(dp1_ctx.src), 0);
	zassert_equal(sink_unbind(dp1_ctx.snk), 0);
	zassert_equal(source_unbind(dp2_ctx.src), 0);
	zassert_equal(sink_unbind(dp2_ctx.snk), 0);

	buffer_free(in_buf);
	buffer_free(mid_buf);
	buffer_free(out_buf);
}

/**
 * @brief Verify direct DP -> LL ring_buffer startup-delay hold, 1x IBS per-tick pacing, and LFT
 */
ZTEST(dp_buffer_suite, test_direct_dp_to_ll_pacing_and_lft)
{
	struct test_dp_endpoint dp_ep, ll_ep;
	struct comp_buffer *buf;
	struct ring_buffer *rb;
	struct sof_sink *snk;
	struct sof_source *src;
	struct sof_ipc_stream_params params;
	const size_t burst_chunks = 4;
	const size_t burst_bytes = burst_chunks * PIPELINE_CHUNK_BYTES;
	uint8_t tx[4 * PIPELINE_CHUNK_BYTES];
	uint8_t rx[PIPELINE_CHUNK_BYTES];
	void *w_ptr, *w_start;
	const void *r_ptr, *r_start;
	size_t w_size, r_size;

	test_dp_endpoint_init(&dp_ep, COMP_STATE_ACTIVE);
	test_dp_endpoint_init(&ll_ep, COMP_STATE_ACTIVE);
	ll_ep.dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;

	buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_NOT_SHARED);
	zassert_not_null(buf);
	zassert_is_null(audio_stream_get_addr(&buf->stream));

	rb = ring_buffer_create(&dp_ep.dev, PIPELINE_CHUNK_BYTES, burst_bytes,
				BUFFER_USAGE_NOT_SHARED, 30);
	zassert_not_null(rb);
	ring_buffer_enable_ll_pacing(rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, true,
							   &rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&buf->audio_buffer, false,
							   &rb->audio_buffer), 0);

	snk = audio_buffer_get_sink(&buf->audio_buffer);
	src = audio_buffer_get_source(&buf->audio_buffer);
	zassert_equal_ptr(snk, audio_buffer_get_sink(&rb->audio_buffer));
	zassert_equal_ptr(src, audio_buffer_get_source(&rb->audio_buffer));

	memset(&params, 0, sizeof(params));
	params.frame_fmt = SOF_IPC_FRAME_S16_LE;
	params.rate = 48000;
	params.channels = 2;
	zassert_equal(buffer_set_params(buf, &params, BUFFER_UPDATE_FORCE), 0);
	zassert_equal(sink_bind(snk, &dp_ep.mod), 0);
	zassert_equal(source_bind(src, &ll_ep.mod), 0);

	for (size_t i = 0; i < burst_bytes; i++)
		tx[i] = (uint8_t)((i * 7 + 3) & 0xff);

	/* DP producer writes a 4 ms burst directly into the ring_buffer */
	zassert_equal(sink_get_buffer(snk, burst_bytes, &w_ptr, &w_start, &w_size), 0);
	circular_write(w_ptr, w_start, w_size, tx, burst_bytes);
	zassert_equal(sink_commit_buffer(snk, burst_bytes), 0);

	/* During dp_startup_delay (budget = 0), LL consumer must see 0 bytes while LFT sees 4 ms */
	zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer, 0), 0);
	zassert_equal(source_get_data_available(src), 0);
	zassert_equal(source_get_data(src, PIPELINE_CHUNK_BYTES, &r_ptr, &r_start, &r_size),
		      -ENODATA);
	zassert_equal(sink_get_free_size(snk), rb->data_buffer_size - burst_bytes);
	zassert_equal(sink_get_last_feeding_time(snk), 4000);

	/* Drain 1x IBS (192 B) per LL tick without any shadow copy */
	for (size_t c = 0; c < burst_chunks; c++) {
		zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer,
								 PIPELINE_CHUNK_BYTES), 0);
		zassert_equal(source_get_data_available(src), PIPELINE_CHUNK_BYTES);
		zassert_equal(sink_get_last_feeding_time(snk), (burst_chunks - c) * 1000);

		zassert_equal(source_get_data(src, PIPELINE_CHUNK_BYTES,
					      &r_ptr, &r_start, &r_size), 0);
		circular_read(r_ptr, r_start, r_size, rx, PIPELINE_CHUNK_BYTES);
		zassert_equal(source_release_data(src, PIPELINE_CHUNK_BYTES), 0);
		zassert_mem_equal(rx, tx + c * PIPELINE_CHUNK_BYTES, PIPELINE_CHUNK_BYTES);

		/* Budget for this LL tick is now exhausted even when more chunks remain */
		zassert_equal(source_get_data_available(src), 0);
		zassert_equal(source_get_data(src, PIPELINE_CHUNK_BYTES,
					      &r_ptr, &r_start, &r_size), -ENODATA);
	}

	zassert_equal(sink_get_last_feeding_time(snk), 0);
	zassert_equal(sink_get_free_size(snk), rb->data_buffer_size);

	/* Syncing while empty must not bank phantom budget for future bursts */
	zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer,
							 PIPELINE_CHUNK_BYTES), 0);
	zassert_equal(rb->ll_cycle_avail, 0);

	/*
	 * Verify 2x IBS cap when consumer pauses/stalls across ticks (matching legacy
	 * 2*IBS shadow buffer) and that audio_buffer_reset() clears remaining budget.
	 */
	zassert_equal(sink_get_buffer(snk, burst_bytes, &w_ptr, &w_start, &w_size), 0);
	circular_write(w_ptr, w_start, w_size, tx, burst_bytes);
	zassert_equal(sink_commit_buffer(snk, burst_bytes), 0);

	zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer,
							 PIPELINE_CHUNK_BYTES), 0);
	zassert_equal(source_get_data_available(src), PIPELINE_CHUNK_BYTES);
	zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer,
							 PIPELINE_CHUNK_BYTES), 0);
	zassert_equal(source_get_data_available(src), 2 * PIPELINE_CHUNK_BYTES);
	zassert_equal(audio_buffer_sync_secondary_buffer(&buf->audio_buffer,
							 PIPELINE_CHUNK_BYTES), 0);
	zassert_equal(source_get_data_available(src), 2 * PIPELINE_CHUNK_BYTES);

	audio_buffer_reset(&buf->audio_buffer);
	zassert_equal(rb->ll_cycle_avail, 0);
	zassert_equal(source_get_data_available(src), 0);

	zassert_equal(sink_unbind(snk), 0);
	zassert_equal(source_unbind(src), 0);
	buffer_free(buf);
}

struct direct_dp_worker_ctx {
	struct sof_source *src;
	struct sof_sink *snk;
	size_t burst_bytes;
	uint32_t total_bursts;
	uint32_t bursts_done;
	int err;
};

static void direct_dp_worker_entry(void *p1, void *p2, void *p3)
{
	struct direct_dp_worker_ctx *ctx = p1;
	int16_t tmp[4 * PIPELINE_CHUNK_SAMPLES];
	const size_t samples = ctx->burst_bytes / sizeof(int16_t);
	uint32_t spins = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (ctx->bursts_done < ctx->total_bursts) {
		if (++spins > 200000) {
			ctx->err = -ETIMEDOUT;
			return;
		}

		if (source_get_data_available(ctx->src) < ctx->burst_bytes ||
		    sink_get_free_size(ctx->snk) < ctx->burst_bytes) {
			k_yield();
			continue;
		}

		const void *r_ptr, *r_start;
		void *w_ptr, *w_start;
		size_t r_size, w_size;

		ctx->err = source_get_data(ctx->src, ctx->burst_bytes, &r_ptr, &r_start, &r_size);
		if (ctx->err)
			return;
		circular_read(r_ptr, r_start, r_size, (uint8_t *)tmp, ctx->burst_bytes);
		ctx->err = source_release_data(ctx->src, ctx->burst_bytes);
		if (ctx->err)
			return;

		for (size_t i = 0; i < samples; i++)
			tmp[i] = (int16_t)(tmp[i] * 3 + 7);

		ctx->err = sink_get_buffer(ctx->snk, ctx->burst_bytes, &w_ptr, &w_start, &w_size);
		if (ctx->err)
			return;
		circular_write(w_ptr, w_start, w_size, (const uint8_t *)tmp, ctx->burst_bytes);
		ctx->err = sink_commit_buffer(ctx->snk, ctx->burst_bytes);
		if (ctx->err)
			return;

		ctx->bursts_done++;
		k_yield();
	}
}

/**
 * @brief End-to-end concurrent LL -> DP -> LL streaming over direct ring_buffers (zero shadow copy)
 */
ZTEST(dp_buffer_suite, test_direct_ll_dp_ll_zero_copy_pipeline)
{
	struct test_dp_endpoint ll_in_ep, dp_ep, ll_out_ep;
	struct comp_buffer *in_buf, *out_buf;
	struct ring_buffer *in_rb, *out_rb;
	struct sof_sink *ll_in_snk;
	struct sof_source *ll_out_src;
	struct sof_ipc_stream_params params;
	struct direct_dp_worker_ctx dp_ctx = { 0 };
	struct k_thread dp_thread;
	int16_t tx_samples[PIPELINE_CHUNK_SAMPLES];
	int16_t rx_samples[PIPELINE_CHUNK_SAMPLES];
	const size_t burst_chunks = 4;
	const size_t burst_bytes = burst_chunks * PIPELINE_CHUNK_BYTES;
	uint32_t sent_chunks = 0;
	uint32_t recv_chunks = 0;
	uint32_t ticks = 0;
	uint32_t startup_delay_ticks = 4;

	test_dp_endpoint_init(&ll_in_ep, COMP_STATE_ACTIVE);
	ll_in_ep.dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	test_dp_endpoint_init(&dp_ep, COMP_STATE_ACTIVE);
	test_dp_endpoint_init(&ll_out_ep, COMP_STATE_ACTIVE);
	ll_out_ep.dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;

	/* Both LL->DP and DP->LL use metadata-only comp_buffers (no shadow payload) */
	in_buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_SHARED);
	out_buf = buffer_alloc_empty(NULL, 0, BUFFER_USAGE_SHARED);
	zassert_not_null(in_buf);
	zassert_not_null(out_buf);
	zassert_is_null(audio_stream_get_addr(&in_buf->stream));
	zassert_is_null(audio_stream_get_addr(&out_buf->stream));

	in_rb = ring_buffer_create(&dp_ep.dev, burst_bytes, PIPELINE_CHUNK_BYTES,
				   BUFFER_USAGE_SHARED, 31);
	out_rb = ring_buffer_create(&dp_ep.dev, PIPELINE_CHUNK_BYTES, burst_bytes,
				    BUFFER_USAGE_SHARED, 32);
	zassert_not_null(in_rb);
	zassert_not_null(out_rb);
	ring_buffer_enable_ll_pacing(out_rb);

	zassert_equal(audio_buffer_attach_secondary_buffer(&in_buf->audio_buffer, true,
							   &in_rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&in_buf->audio_buffer, false,
							   &in_rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&out_buf->audio_buffer, true,
							   &out_rb->audio_buffer), 0);
	zassert_equal(audio_buffer_attach_secondary_buffer(&out_buf->audio_buffer, false,
							   &out_rb->audio_buffer), 0);

	memset(&params, 0, sizeof(params));
	params.frame_fmt = SOF_IPC_FRAME_S16_LE;
	params.rate = 48000;
	params.channels = 2;
	zassert_equal(buffer_set_params(in_buf, &params, BUFFER_UPDATE_FORCE), 0);
	zassert_equal(buffer_set_params(out_buf, &params, BUFFER_UPDATE_FORCE), 0);

	ll_in_snk = audio_buffer_get_sink(&in_buf->audio_buffer);
	dp_ctx.src = audio_buffer_get_source(&in_buf->audio_buffer);
	dp_ctx.snk = audio_buffer_get_sink(&out_buf->audio_buffer);
	ll_out_src = audio_buffer_get_source(&out_buf->audio_buffer);
	dp_ctx.burst_bytes = burst_bytes;
	dp_ctx.total_bursts = PIPELINE_TOTAL_CHUNKS / burst_chunks;

	zassert_equal(sink_bind(ll_in_snk, &ll_in_ep.mod), 0);
	zassert_equal(source_bind(dp_ctx.src, &dp_ep.mod), 0);
	zassert_equal(sink_bind(dp_ctx.snk, &dp_ep.mod), 0);
	zassert_equal(source_bind(ll_out_src, &ll_out_ep.mod), 0);

	k_thread_create(&dp_thread, dp1_thread_stack, K_THREAD_STACK_SIZEOF(dp1_thread_stack),
			direct_dp_worker_entry, &dp_ctx, NULL, NULL,
			k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);

	while (recv_chunks < PIPELINE_TOTAL_CHUNKS) {
		zassert_true(++ticks < 200000, "direct LL->DP->LL stalled at sent=%u recv=%u",
			     sent_chunks, recv_chunks);

		if (sent_chunks < PIPELINE_TOTAL_CHUNKS &&
		    sink_get_free_size(ll_in_snk) >= PIPELINE_CHUNK_BYTES) {
			void *w_ptr, *w_start;
			size_t w_size;

			for (size_t i = 0; i < PIPELINE_CHUNK_SAMPLES; i++) {
				uint32_t sample_idx = sent_chunks * PIPELINE_CHUNK_SAMPLES + i;

				tx_samples[i] = (int16_t)(sample_idx % 500);
			}

			zassert_equal(sink_get_buffer(ll_in_snk, PIPELINE_CHUNK_BYTES,
						      &w_ptr, &w_start, &w_size), 0);
			circular_write(w_ptr, w_start, w_size,
				       (const uint8_t *)tx_samples, PIPELINE_CHUNK_BYTES);
			zassert_equal(sink_commit_buffer(ll_in_snk, PIPELINE_CHUNK_BYTES), 0);
			sent_chunks++;
		}

		/* LL->DP sync is a zero-copy no-op; DP->LL holds during startup delay then paces */
		zassert_equal(audio_buffer_sync_secondary_buffer(&in_buf->audio_buffer,
								 SIZE_MAX), 0);
		if (startup_delay_ticks) {
			startup_delay_ticks--;
			zassert_equal(audio_buffer_sync_secondary_buffer(&out_buf->audio_buffer,
									 0), 0);
			zassert_equal(source_get_data_available(ll_out_src), 0);
		} else {
			zassert_equal(audio_buffer_sync_secondary_buffer(&out_buf->audio_buffer,
									 PIPELINE_CHUNK_BYTES), 0);
		}

		zassert_not_equal(sink_get_last_feeding_time(dp_ctx.snk), UINT32_MAX);

		if (source_get_data_available(ll_out_src) >= PIPELINE_CHUNK_BYTES) {
			const void *r_ptr, *r_start;
			size_t r_size;

			zassert_equal(source_get_data(ll_out_src, PIPELINE_CHUNK_BYTES,
						      &r_ptr, &r_start, &r_size), 0);
			circular_read(r_ptr, r_start, r_size,
				      (uint8_t *)rx_samples, PIPELINE_CHUNK_BYTES);
			zassert_equal(source_release_data(ll_out_src, PIPELINE_CHUNK_BYTES), 0);

			for (size_t i = 0; i < PIPELINE_CHUNK_SAMPLES; i++) {
				uint32_t sample_idx = recv_chunks * PIPELINE_CHUNK_SAMPLES + i;
				int16_t expected = (int16_t)(((sample_idx % 500) * 3) + 7);

				zassert_equal(rx_samples[i], expected,
					      "direct sample mismatch at chunk %u idx %zu",
					      recv_chunks, i);
			}
			recv_chunks++;
		}

		k_yield();
	}

	zassert_equal(k_thread_join(&dp_thread, K_MSEC(2000)), 0);
	zassert_equal(dp_ctx.err, 0);
	zassert_equal(dp_ctx.bursts_done, dp_ctx.total_bursts);

	zassert_equal(sink_unbind(ll_in_snk), 0);
	zassert_equal(source_unbind(dp_ctx.src), 0);
	zassert_equal(sink_unbind(dp_ctx.snk), 0);
	zassert_equal(source_unbind(ll_out_src), 0);

	buffer_free(in_buf);
	buffer_free(out_buf);
}

ZTEST_SUITE(dp_buffer_suite, NULL, NULL, NULL, NULL, NULL);
