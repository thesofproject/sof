// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Converted from CMock to Ztest
// Original tests from test/cmocka/src/audio/buffer/:
// buffer_new.c, buffer_wrap.c, buffer_write.c and buffer_copy.c
// Author: Slawomir Blauciak <slawomir.blauciak@linux.intel.com>

#include <zephyr/ztest.h>

#include <sof/audio/buffer.h>
#include <sof/audio/shared_buffer.h>
#include <sof/audio/linear_ring_buffer.h>
#include <sof/audio/component.h>
#include <rtos/string.h>

#include <stdint.h>
#include <string.h>

#define TEST_BUFFER_SIZE       256
#define TEST_SMALL_BUFFER_SIZE 10

/**
 * @brief Allocate a non shared component buffer of the given size.
 * @param[in] size Buffer size in bytes.
 * @return The new buffer, never NULL.
 */
static struct comp_buffer *test_buffer_new(uint32_t size)
{
	struct sof_ipc_buffer desc = {.size = size};
	struct comp_buffer *buf = buffer_new(NULL, &desc, BUFFER_USAGE_NOT_SHARED);

	zassert_not_null(buf, "Failed to allocate a %u byte buffer.", size);

	return buf;
}

/**
 * @brief Check that a buffer is empty and its pointers are coincident.
 * @param[in] buf Buffer to check.
 * @param[in] size Expected free space in bytes.
 */
static void assert_buffer_empty(struct comp_buffer *buf, uint32_t size)
{
	zassert_equal(audio_stream_get_avail_bytes(&buf->stream), 0);
	zassert_equal(audio_stream_get_free_bytes(&buf->stream), size);
	zassert_equal_ptr(buf->stream.w_ptr, buf->stream.r_ptr);
}

/**
 * @brief Verify that a new buffer is empty and has the requested free space
 */
ZTEST(audio_buffer_suite, test_audio_buffer_new)
{
	struct comp_buffer *buf = test_buffer_new(TEST_BUFFER_SIZE);

	assert_buffer_empty(buf, TEST_BUFFER_SIZE);

	buffer_free(buf);
}

/**
 * @brief Verify a write and read back of 10 bytes in a 256 byte buffer
 */
ZTEST(audio_buffer_suite, test_audio_buffer_write_10_bytes_out_of_256_and_read_back)
{
	uint8_t bytes[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
	struct comp_buffer *buf = test_buffer_new(TEST_BUFFER_SIZE);

	assert_buffer_empty(buf, TEST_BUFFER_SIZE);

	memcpy_s(buf->stream.w_ptr, TEST_BUFFER_SIZE, &bytes, sizeof(bytes));
	comp_update_buffer_produce(buf, sizeof(bytes));

	zassert_equal(audio_stream_get_avail_bytes(&buf->stream), sizeof(bytes));
	zassert_equal(audio_stream_get_free_bytes(&buf->stream), TEST_BUFFER_SIZE - sizeof(bytes));
	zassert_equal_ptr(buf->stream.w_ptr, (char *)buf->stream.r_ptr + sizeof(bytes));
	zassert_mem_equal(buf->stream.r_ptr, &bytes, sizeof(bytes));

	comp_update_buffer_consume(buf, sizeof(bytes));

	assert_buffer_empty(buf, TEST_BUFFER_SIZE);

	buffer_free(buf);
}

/**
 * @brief Verify that filling a 10 byte buffer leaves no free space
 */
ZTEST(audio_buffer_suite, test_audio_buffer_fill_10_bytes)
{
	uint8_t bytes[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
	struct comp_buffer *buf = test_buffer_new(TEST_SMALL_BUFFER_SIZE);

	assert_buffer_empty(buf, TEST_SMALL_BUFFER_SIZE);

	memcpy_s(buf->stream.w_ptr, TEST_SMALL_BUFFER_SIZE, &bytes, sizeof(bytes));
	comp_update_buffer_produce(buf, sizeof(bytes));

	zassert_equal(audio_stream_get_avail_bytes(&buf->stream), sizeof(bytes));
	zassert_equal(audio_stream_get_free_bytes(&buf->stream), 0);
	zassert_equal_ptr(buf->stream.w_ptr, buf->stream.r_ptr);

	buffer_free(buf);
}

/**
 * @brief Verify that writing past the end of a full buffer wraps around
 *
 * The first ten bytes fill the buffer, the next five overwrite its head, and
 * the oldest five bytes must then read back before the five new ones.
 */
ZTEST(audio_buffer_suite, test_audio_buffer_write_fill_10_bytes_and_write_5)
{
	uint8_t bytes[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
	uint8_t more_bytes[5] = {10, 11, 12, 13, 14};
	uint8_t ref_1[5] = {5, 6, 7, 8, 9};
	uint8_t ref_2[5] = {10, 11, 12, 13, 14};
	struct comp_buffer *buf = test_buffer_new(TEST_SMALL_BUFFER_SIZE);
	uint8_t *ptr;
	int i;

	assert_buffer_empty(buf, TEST_SMALL_BUFFER_SIZE);

	for (i = 0; i < ARRAY_SIZE(bytes); i++) {
		ptr = audio_stream_write_frag(&buf->stream, i, sizeof(uint8_t));
		*ptr = bytes[i];
	}
	comp_update_buffer_produce(buf, sizeof(bytes));

	zassert_equal(audio_stream_get_avail_bytes(&buf->stream), sizeof(bytes));
	zassert_equal(audio_stream_get_free_bytes(&buf->stream), 0);
	zassert_equal_ptr(buf->stream.w_ptr, buf->stream.r_ptr);

	for (i = 0; i < ARRAY_SIZE(more_bytes); i++) {
		ptr = audio_stream_write_frag(&buf->stream, i, sizeof(uint8_t));
		*ptr = more_bytes[i];
	}
	comp_update_buffer_produce(buf, sizeof(more_bytes));

	zassert_equal(audio_stream_get_avail_bytes(&buf->stream), TEST_SMALL_BUFFER_SIZE);
	zassert_equal(audio_stream_get_free_bytes(&buf->stream), 0);
	zassert_equal_ptr(buf->stream.w_ptr, buf->stream.r_ptr);

	for (i = 0; i < ARRAY_SIZE(ref_1); i++) {
		ptr = audio_stream_read_frag(&buf->stream, i, sizeof(uint8_t));
		zassert_equal(*ptr, ref_1[i], "Byte %d of the first half is %u, expected %u", i,
			      *ptr, ref_1[i]);
	}

	comp_update_buffer_consume(buf, sizeof(ref_1));

	for (i = 0; i < ARRAY_SIZE(ref_2); i++) {
		ptr = audio_stream_read_frag(&buf->stream, i, sizeof(uint8_t));
		zassert_equal(*ptr, ref_2[i], "Byte %d of the second half is %u, expected %u", i,
			      *ptr, ref_2[i]);
	}

	buffer_free(buf);
}

/**
 * @brief Verify that a source with too few bytes to copy reports underrun
 */
ZTEST(audio_buffer_suite, test_audio_buffer_copy_underrun)
{
	struct comp_buffer *src = test_buffer_new(TEST_BUFFER_SIZE);
	struct comp_buffer *snk = test_buffer_new(TEST_BUFFER_SIZE);
	int copy_bytes;

	comp_update_buffer_produce(src, 10);
	copy_bytes = audio_stream_can_copy_bytes(&src->stream, &snk->stream, 16);

	zassert_equal(audio_stream_get_avail_bytes(&src->stream), 10);
	zassert_equal(copy_bytes, -1);

	buffer_free(src);
	buffer_free(snk);
}

/**
 * @brief Verify that a sink with too little free space reports overrun
 */
ZTEST(audio_buffer_suite, test_audio_buffer_copy_overrun)
{
	struct comp_buffer *src = test_buffer_new(TEST_BUFFER_SIZE);
	struct comp_buffer *snk = test_buffer_new(TEST_BUFFER_SIZE);
	int copy_bytes;

	comp_update_buffer_produce(src, 16);
	comp_update_buffer_produce(snk, 246);
	copy_bytes = audio_stream_can_copy_bytes(&src->stream, &snk->stream, 16);

	zassert_equal(audio_stream_get_avail_bytes(&src->stream), 16);
	zassert_equal(audio_stream_get_free_bytes(&snk->stream), 10);
	zassert_equal(copy_bytes, 1);

	buffer_free(src);
	buffer_free(snk);
}

/**
 * @brief Verify that a copy of zero bytes is always possible
 */
ZTEST(audio_buffer_suite, test_audio_buffer_copy_success)
{
	struct comp_buffer *src = test_buffer_new(TEST_BUFFER_SIZE);
	struct comp_buffer *snk = test_buffer_new(TEST_BUFFER_SIZE);
	int copy_bytes;

	comp_update_buffer_produce(src, 10);
	copy_bytes = audio_stream_can_copy_bytes(&src->stream, &snk->stream, 0);

	zassert_equal(audio_stream_get_avail_bytes(&src->stream), 10);
	zassert_equal(copy_bytes, 0);

	buffer_free(src);
	buffer_free(snk);
}

/**
 * @brief Verify that the copy size is limited by the free space of the sink
 */
ZTEST(audio_buffer_suite, test_audio_buffer_copy_fit_space_constraint)
{
	struct comp_buffer *src = test_buffer_new(TEST_BUFFER_SIZE);
	struct comp_buffer *snk = test_buffer_new(TEST_BUFFER_SIZE);
	int copy_bytes;

	comp_update_buffer_produce(src, 16);
	comp_update_buffer_produce(snk, 246);
	copy_bytes = audio_stream_get_copy_bytes(&src->stream, &snk->stream);

	zassert_equal(audio_stream_get_avail_bytes(&src->stream), 16);
	zassert_equal(audio_stream_get_free_bytes(&snk->stream), 10);
	zassert_equal(copy_bytes, 10);

	buffer_free(src);
	buffer_free(snk);
}

/**
 * @brief Verify that the copy size is limited by the data available in the
 *        source when the sink is empty
 */
ZTEST(audio_buffer_suite, test_audio_buffer_copy_fit_no_space_constraint)
{
	struct comp_buffer *src = test_buffer_new(TEST_BUFFER_SIZE);
	struct comp_buffer *snk = test_buffer_new(TEST_BUFFER_SIZE);
	int copy_bytes;

	comp_update_buffer_produce(src, 16);
	copy_bytes = audio_stream_get_copy_bytes(&src->stream, &snk->stream);

	zassert_equal(audio_stream_get_avail_bytes(&src->stream), 16);
	zassert_equal(copy_bytes, 16);

	buffer_free(src);
	buffer_free(snk);
}

struct test_probe_ctx {
	unsigned int commit_calls;
	unsigned int free_calls;
	size_t last_commit_size;
	uint8_t captured[32];
};

static void test_probe_on_commit(struct sof_sink *sink, void *arg,
				 void *data_ptr, void *buffer_start,
				 size_t buffer_size, size_t commit_size)
{
	struct test_probe_ctx *ctx = arg;
	size_t copy_len = MIN(commit_size, sizeof(ctx->captured));

	ARG_UNUSED(sink);
	ARG_UNUSED(buffer_start);
	ARG_UNUSED(buffer_size);

	ctx->commit_calls++;
	ctx->last_commit_size = commit_size;
	memcpy(ctx->captured, data_ptr, copy_len);
}

static void test_probe_on_free(void *arg)
{
	struct test_probe_ctx *ctx = arg;

	ctx->free_calls++;
}

/**
 * @brief Test unified sink/source buffer state and component state APIs
 */
ZTEST(audio_buffer_suite, test_sink_source_state_api)
{
	struct comp_buffer *buf;
	struct sof_sink *sink;
	struct sof_source *source;

	buf = test_buffer_new(64);
	zassert_not_null(buf);

	sink = audio_buffer_get_sink(&buf->audio_buffer);
	source = audio_buffer_get_source(&buf->audio_buffer);

	zassert_equal(sink_get_state(sink), AUDIOBUF_STATE_INITIAL);
	zassert_equal(source_get_state(source), AUDIOBUF_STATE_INITIAL);
	zassert_equal(sink_get_comp_state(sink), COMP_STATE_NOT_EXIST);
	zassert_equal(source_get_comp_state(source), COMP_STATE_NOT_EXIST);

	audio_buffer_set_hw_params_configured(&buf->audio_buffer);
	zassert_equal(sink_get_state(sink), AUDIOBUF_STATE_READY);
	zassert_equal(source_get_state(source), AUDIOBUF_STATE_READY);

	buffer_free(buf);
}

/**
 * @brief Test generic sof_sink probe attach, commit callback, detach, and free callback
 */
ZTEST(audio_buffer_suite, test_sink_generic_probe_hook)
{
	struct comp_buffer *buf;
	struct sof_sink *sink;
	struct test_probe_ctx ctx = { 0 };
	struct sof_sink_probe probe = {
		.on_commit = test_probe_on_commit,
		.on_free = test_probe_on_free,
		.arg = &ctx,
	};
	void *data_ptr, *buf_start;
	size_t buf_size;
	uint8_t pattern[16];
	int ret;

	for (size_t i = 0; i < sizeof(pattern); i++)
		pattern[i] = (uint8_t)(0xA0 + i);

	buf = test_buffer_new(64);
	zassert_not_null(buf);
	sink = audio_buffer_get_sink(&buf->audio_buffer);

	/* Attach probe and verify duplicate attach is rejected */
	zassert_equal(sink_attach_probe(sink, &probe), 0);
	zassert_equal(sink_attach_probe(sink, &probe), -EBUSY);

	/* Write via sink API: on_commit must fire exactly once with exact bytes */
	ret = sink_get_buffer(sink, sizeof(pattern), &data_ptr, &buf_start, &buf_size);
	zassert_equal(ret, 0);
	memcpy(data_ptr, pattern, sizeof(pattern));
	ret = sink_commit_buffer(sink, sizeof(pattern));
	zassert_equal(ret, 0);

	zassert_equal(ctx.commit_calls, 1);
	zassert_equal(ctx.last_commit_size, sizeof(pattern));
	zassert_mem_equal(ctx.captured, pattern, sizeof(pattern));

	/* Detach stops callbacks */
	sink_detach_probe(sink);
	ret = sink_get_buffer(sink, 8, &data_ptr, &buf_start, &buf_size);
	zassert_equal(ret, 0);
	ret = sink_commit_buffer(sink, 8);
	zassert_equal(ret, 0);
	zassert_equal(ctx.commit_calls, 1);

	/* Re-attach and verify on_free fires on buffer_free() */
	zassert_equal(sink_attach_probe(sink, &probe), 0);
	buffer_free(buf);
	zassert_equal(ctx.free_calls, 1);
}

/**
 * @brief Test Pipeline 2.0 shared_buffer ping-pong chain (D$-hot alternating slots)
 */
ZTEST(audio_buffer_suite, test_shared_buffer_ping_pong_chain)
{
	struct shared_buffer_pool *pool;
	struct shared_buffer *edges[4];
	const size_t chunk = 64;
	uint8_t in[64], out[64];
	void *wptr, *wstart;
	const void *rptr, *rstart;
	size_t wsize, rsize;

	pool = shared_buffer_pool_create(NULL, chunk);
	zassert_not_null(pool);
	/* Verify cache-line alignment of both slots */
	zassert_equal((uintptr_t)pool->slots[0] % 64, 0);
	zassert_equal((uintptr_t)pool->slots[1] % 64, 0);
	zassert_true(pool->slots[1] >= pool->slots[0] + chunk);

	for (int e = 0; e < 4; e++) {
		edges[e] = shared_buffer_create(NULL, pool, e & 1, chunk, chunk, 0, e);
		zassert_not_null(edges[e]);
		zassert_equal(edges[e]->audio_buffer.buffer_type, BUFFER_TYPE_SHARED_BUFFER);
	}

	/* Run 10 LL cycles through 4 chained stages (incrementing each byte by +1 per stage) */
	for (int cycle = 0; cycle < 10; cycle++) {
		for (size_t i = 0; i < chunk; i++)
			in[i] = (uint8_t)(cycle * 13 + i);

		/* Stage 0 writes into edge[0] (Slot 0) */
		struct sof_sink *s0 = audio_buffer_get_sink(&edges[0]->audio_buffer);

		zassert_equal(sink_get_buffer(s0, chunk, &wptr, &wstart, &wsize), 0);
		zassert_equal_ptr(wptr, pool->slots[0]);
		zassert_equal_ptr(wstart, pool->slots[0]);
		memcpy(wptr, in, chunk);
		zassert_equal(sink_commit_buffer(s0, chunk), 0);

		/* Stages 1..3 read edge[e-1] and write edge[e] (alternating Slot 0 / Slot 1) */
		for (int e = 1; e < 4; e++) {
			struct sof_source *src = audio_buffer_get_source(&edges[e - 1]->audio_buffer);
			struct sof_sink *snk = audio_buffer_get_sink(&edges[e]->audio_buffer);

			zassert_equal(source_get_data(src, chunk, &rptr, &rstart, &rsize), 0);
			zassert_equal_ptr(rptr, pool->slots[(e - 1) & 1]);
			zassert_equal(sink_get_buffer(snk, chunk, &wptr, &wstart, &wsize), 0);
			zassert_equal_ptr(wptr, pool->slots[e & 1]);

			for (size_t i = 0; i < chunk; i++)
				((uint8_t *)wptr)[i] = ((const uint8_t *)rptr)[i] + 1;

			zassert_equal(source_release_data(src, chunk), 0);
			zassert_equal(sink_commit_buffer(snk, chunk), 0);
		}

		/* Final stage drains edge[3] (Slot 1) and verifies exact +3 transform */
		struct sof_source *src3 = audio_buffer_get_source(&edges[3]->audio_buffer);

		zassert_equal(source_get_data(src3, chunk, &rptr, &rstart, &rsize), 0);
		memcpy(out, rptr, chunk);
		zassert_equal(source_release_data(src3, chunk), 0);

		for (size_t i = 0; i < chunk; i++)
			zassert_equal(out[i], (uint8_t)(in[i] + 3));
	}

	for (int e = 0; e < 4; e++)
		audio_buffer_free(&edges[e]->audio_buffer);
	shared_buffer_pool_free(pool);
}

/**
 * @brief Test shared_buffer_retention tail clipboard across LL cycles while slot is overwritten
 */
ZTEST(audio_buffer_suite, test_shared_buffer_retention_clipboard)
{
	struct shared_buffer_pool *pool;
	struct shared_buffer *sb;
	struct sof_sink *sink;
	struct sof_source *source;
	void *wptr, *wstart;
	const void *rptr, *rstart;
	size_t wsize, rsize;

	pool = shared_buffer_pool_create(NULL, 64);
	zassert_not_null(pool);

	sb = shared_buffer_create(NULL, pool, 0, 16, 16, 8, 1);
	zassert_not_null(sb);
	zassert_equal(sb->audio_buffer.buffer_type, BUFFER_TYPE_SHARED_BUFFER_RETENTION);

	sink = audio_buffer_get_sink(&sb->audio_buffer);
	source = audio_buffer_get_source(&sb->audio_buffer);

	/* Cycle 1: producer writes 20 bytes [0..19], consumer consumes 16, retains 4 ([16..19]) */
	zassert_equal(sink_get_buffer(sink, 20, &wptr, &wstart, &wsize), 0);
	for (int i = 0; i < 20; i++)
		((uint8_t *)wptr)[i] = (uint8_t)i;
	zassert_equal(sink_commit_buffer(sink, 20), 0);

	zassert_equal(source_get_data(source, 20, &rptr, &rstart, &rsize), 0);
	zassert_equal(source_release_data(source, 16), 0);
	zassert_equal(source_get_data_available(source), 4);

	/* Clobber shared Slot 0 (simulating downstream LL stage reusing Slot 0) */
	memset(pool->slots[0], 0xEE, 64);

	/* Cycle 2: producer writes 16 more bytes [20..35]; consumer must see contiguous [16..35] */
	zassert_equal(sink_get_buffer(sink, 16, &wptr, &wstart, &wsize), 0);
	for (int i = 0; i < 16; i++)
		((uint8_t *)wptr)[i] = (uint8_t)(20 + i);
	zassert_equal(sink_commit_buffer(sink, 16), 0);

	zassert_equal(source_get_data_available(source), 20);
	zassert_equal(source_get_data(source, 20, &rptr, &rstart, &rsize), 0);
	for (int i = 0; i < 20; i++)
		zassert_equal(((const uint8_t *)rptr)[i], (uint8_t)(16 + i));
	zassert_equal(source_release_data(source, 20), 0);
	zassert_equal(source_get_data_available(source), 0);

	audio_buffer_free(&sb->audio_buffer);
	shared_buffer_pool_free(pool);
}

/**
 * @brief Test linear_ring_buffer wrap-around linearization on both producer and consumer
 */
ZTEST(audio_buffer_suite, test_linear_ring_buffer_wraparound)
{
	struct comp_buffer *backing;
	struct linear_ring_buffer *lrb;
	struct sof_sink *sink;
	struct sof_source *source;
	void *wptr, *wstart;
	const void *rptr, *rstart;
	size_t wsize, rsize;
	uint8_t tx_seq = 0, rx_seq = 0;

	/* Small 64-byte ring with prime 23-byte chunks forces wrap-around every ~3 iterations */
	backing = test_buffer_new(64);
	lrb = linear_ring_buffer_create(NULL, &backing->audio_buffer, true, true, 32, 32);
	zassert_not_null(lrb);
	zassert_equal(lrb->audio_buffer.buffer_type, BUFFER_TYPE_LINEAR_RING_BUFFER);

	sink = audio_buffer_get_sink(&lrb->audio_buffer);
	source = audio_buffer_get_source(&lrb->audio_buffer);

	for (int iter = 0; iter < 50; iter++) {
		const size_t n = 23;

		zassert_equal(sink_get_buffer(sink, n, &wptr, &wstart, &wsize), 0);
		/* Span MUST be contiguous (no wrap) */
		zassert_true((uint8_t *)wptr + n <= (uint8_t *)wstart + wsize);
		for (size_t i = 0; i < n; i++)
			((uint8_t *)wptr)[i] = tx_seq++;
		zassert_equal(sink_commit_buffer(sink, n), 0);

		zassert_equal(source_get_data(source, n, &rptr, &rstart, &rsize), 0);
		/* Span MUST be contiguous (no wrap) */
		zassert_true((const uint8_t *)rptr + n <= (const uint8_t *)rstart + rsize);
		for (size_t i = 0; i < n; i++)
			zassert_equal(((const uint8_t *)rptr)[i], rx_seq++);
		zassert_equal(source_release_data(source, n), 0);
	}

	audio_buffer_free(&lrb->audio_buffer);
}

/**
 * @brief Test single-edge reset_on_drain D$ offset-0 reset and shared_pool slot_owner guard
 */
ZTEST(audio_buffer_suite, test_comp_buffer_reset_on_drain_and_slot_guard)
{
#if CONFIG_PIPELINE_2_0
	struct shared_buffer_pool *pool;
	struct comp_buffer *single, *edge0, *edge2;
	struct sof_sink *s_single, *s0, *s2;
	struct sof_source *r_single, *r0;
	void *wptr, *wstart;
	const void *rptr, *rstart;
	size_t wsize, rsize;

	/* 1. Single-edge reset_on_drain keeps every LL cycle at offset 0 */
	single = test_buffer_new(128);
	single->reset_on_drain = true;
	s_single = audio_buffer_get_sink(&single->audio_buffer);
	r_single = audio_buffer_get_source(&single->audio_buffer);

	for (int iter = 0; iter < 5; iter++) {
		zassert_equal(sink_get_buffer(s_single, 32, &wptr, &wstart, &wsize), 0);
		zassert_equal_ptr(wptr, wstart);
		zassert_equal(sink_commit_buffer(s_single, 32), 0);
		zassert_equal(source_get_data(r_single, 32, &rptr, &rstart, &rsize), 0);
		zassert_equal_ptr(rptr, rstart);
		zassert_equal(source_release_data(r_single, 32), 0);
	}
	buffer_free(single);

	/* 2. Runtime slot_owner guard blocks overwrite if upstream edge was only partially drained */
	pool = shared_buffer_pool_create(NULL, 128);
	zassert_not_null(pool);
	edge0 = test_buffer_new(128);
	edge2 = test_buffer_new(128);
	comp_buffer_attach_shared_pool(edge0, pool, 0);
	comp_buffer_attach_shared_pool(edge2, pool, 0);
	zassert_true(shared_buffer_pool_slot_is_shared(pool, 0));
	zassert_false(shared_buffer_pool_slot_is_shared(pool, 1));

	s0 = audio_buffer_get_sink(&edge0->audio_buffer);
	r0 = audio_buffer_get_source(&edge0->audio_buffer);
	s2 = audio_buffer_get_sink(&edge2->audio_buffer);

	/* Producer writes 32 B into edge0 (claims Slot 0), consumer only drains 16 B */
	zassert_equal(sink_get_buffer(s0, 32, &wptr, &wstart, &wsize), 0);
	zassert_equal(sink_commit_buffer(s0, 32), 0);
	zassert_equal(source_get_data(r0, 32, &rptr, &rstart, &rsize), 0);
	zassert_equal(source_release_data(r0, 16), 0);

	/* edge2 sharing Slot 0 MUST be rejected with -EBUSY while edge0 still has 16 B live */
	zassert_equal(sink_get_buffer(s2, 32, &wptr, &wstart, &wsize), -EBUSY);
	zassert_equal(pool->slot_conflict_count, 1);

	/* Once edge0 finishes draining, Slot 0 is released and resets to offset 0 */
	zassert_equal(source_get_data(r0, 16, &rptr, &rstart, &rsize), 0);
	zassert_equal(source_release_data(r0, 16), 0);
	zassert_is_null(pool->slot_owner[0]);

	/* Now edge2 acquires Slot 0 cleanly at offset 0 */
	zassert_equal(sink_get_buffer(s2, 32, &wptr, &wstart, &wsize), 0);
	zassert_equal_ptr(wptr, pool->slots[0]);
	zassert_equal(sink_commit_buffer(s2, 32), 0);

	buffer_free(edge0);
	buffer_free(edge2);
	shared_buffer_pool_free(pool);
#endif
}

/**
 * @brief Define and initialize the audio buffer test suite
 */
ZTEST_SUITE(audio_buffer_suite, NULL, NULL, NULL, NULL, NULL);
