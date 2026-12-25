// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <zephyr/ztest.h>

#include <rtos/alloc.h>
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
	zassert_equal(sink_get_state(snk), COMP_STATE_NOT_EXIST);

	zassert_equal(sink_bind(snk, &producer_ep.mod), 0);
	zassert_equal(source_bind(src, &consumer_ep.mod), 0);

	/* Each side queries its peer component state */
	zassert_equal(source_get_comp_state(src), COMP_STATE_ACTIVE);
	zassert_equal(sink_get_state(snk), COMP_STATE_PREPARE);

	producer_ep.dev.state = COMP_STATE_PAUSED;
	consumer_ep.dev.state = COMP_STATE_ACTIVE;
	zassert_equal(source_get_comp_state(src), COMP_STATE_PAUSED);
	zassert_equal(sink_get_state(snk), COMP_STATE_ACTIVE);

	/* Symmetric unbind runs both sink and source cache invalidation hooks */
	zassert_equal(sink_unbind(snk), 0);
	zassert_equal(source_unbind(src), 0);

	zassert_equal(source_get_comp_state(src), COMP_STATE_NOT_EXIST);
	zassert_equal(sink_get_state(snk), COMP_STATE_NOT_EXIST);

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

ZTEST_SUITE(dp_buffer_suite, NULL, NULL, NULL, NULL, NULL);
