// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation. All rights reserved.

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <sof/common.h>
#include <sof/lib/cold.h>
#include <sof/lib/alloc.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/linear_ring_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>

static inline struct linear_ring_buffer *linear_ring_from_sink(struct sof_sink *sink)
{
	struct sof_audio_buffer *audio_buffer = sof_audio_buffer_from_sink(sink);

	return container_of(audio_buffer, struct linear_ring_buffer, audio_buffer);
}

static inline struct linear_ring_buffer *linear_ring_from_source(struct sof_source *source)
{
	struct sof_audio_buffer *audio_buffer = sof_audio_buffer_from_source(source);

	return container_of(audio_buffer, struct linear_ring_buffer, audio_buffer);
}

static void *linear_alloc(struct mod_alloc_ctx *alloc, size_t size)
{
	if (alloc)
		return sof_ctx_alloc(alloc, 0, size, 0);

	return sof_heap_alloc(sof_sys_user_heap_get(), 0, size, 0);
}

static void linear_free(struct mod_alloc_ctx *alloc, void *ptr)
{
	if (!ptr)
		return;

	if (alloc)
		sof_ctx_free(alloc, ptr);
	else
		sof_heap_free(sof_sys_user_heap_get(), ptr);
}

static size_t linear_ring_get_free_size(struct sof_sink *sink)
{
	struct linear_ring_buffer *lrb = linear_ring_from_sink(sink);

	return sink_get_free_size(audio_buffer_get_sink(lrb->backing));
}

static int linear_ring_get_buffer(struct sof_sink *sink, size_t req_size,
				  void **data_ptr, void **buffer_start,
				  size_t *buffer_size)
{
	struct linear_ring_buffer *lrb = linear_ring_from_sink(sink);
	struct sof_sink *bsink = audio_buffer_get_sink(lrb->backing);
	void *raw_data, *raw_start;
	size_t raw_size;
	int ret;

	if (lrb->linear_in && req_size > lrb->in_scratch_size)
		return -EINVAL;

	ret = sink_get_buffer(bsink, req_size, &raw_data, &raw_start, &raw_size);
	if (ret)
		return ret;

	/* Fast path: no linearization requested, or span does not wrap */
	if (!lrb->linear_in ||
	    (uint8_t *)raw_data + req_size <= (uint8_t *)raw_start + raw_size) {
		lrb->in_wrapped = false;
		*data_ptr = raw_data;
		*buffer_start = raw_start;
		*buffer_size = raw_size;
		return 0;
	}

	/* Wrap-around path: hand producer contiguous scratch buffer */
	lrb->in_wrapped = true;
	lrb->in_wrap_data_ptr = raw_data;
	lrb->in_wrap_buf_start = raw_start;
	lrb->in_wrap_buf_size = raw_size;

	*data_ptr = lrb->in_scratch;
	*buffer_start = lrb->in_scratch;
	*buffer_size = lrb->in_scratch_size;

	return 0;
}

static int linear_ring_commit_buffer(struct sof_sink *sink, size_t commit_size)
{
	struct linear_ring_buffer *lrb = linear_ring_from_sink(sink);
	struct sof_sink *bsink = audio_buffer_get_sink(lrb->backing);

	if (lrb->in_wrapped && commit_size) {
		uint8_t *end = lrb->in_wrap_buf_start + lrb->in_wrap_buf_size;
		size_t head = MIN(commit_size, (size_t)(end - lrb->in_wrap_data_ptr));
		size_t tail = commit_size - head;

		memcpy(lrb->in_wrap_data_ptr, lrb->in_scratch, head);
		if (tail)
			memcpy(lrb->in_wrap_buf_start, lrb->in_scratch + head, tail);
	}

	lrb->in_wrapped = false;
	return sink_commit_buffer(bsink, commit_size);
}

static size_t linear_ring_get_data_available(struct sof_source *source)
{
	struct linear_ring_buffer *lrb = linear_ring_from_source(source);

	return source_get_data_available(audio_buffer_get_source(lrb->backing));
}

static int linear_ring_get_data(struct sof_source *source, size_t req_size,
				void const **data_ptr, void const **buffer_start,
				size_t *buffer_size)
{
	struct linear_ring_buffer *lrb = linear_ring_from_source(source);
	struct sof_source *bsrc = audio_buffer_get_source(lrb->backing);
	const void *raw_data, *raw_start;
	size_t raw_size;
	int ret;

	if (lrb->linear_out && req_size > lrb->out_scratch_size)
		return -EINVAL;

	ret = source_get_data(bsrc, req_size, &raw_data, &raw_start, &raw_size);
	if (ret)
		return ret;

	/* Fast path: no linearization requested, or span does not wrap */
	if (!lrb->linear_out ||
	    (const uint8_t *)raw_data + req_size <= (const uint8_t *)raw_start + raw_size) {
		*data_ptr = raw_data;
		*buffer_start = raw_start;
		*buffer_size = raw_size;
		return 0;
	}

	/* Wrap-around path: linearize [head | tail] into scratch buffer */
	const uint8_t *end = (const uint8_t *)raw_start + raw_size;
	size_t head = (size_t)(end - (const uint8_t *)raw_data);
	size_t tail = req_size - head;

	memcpy(lrb->out_scratch, raw_data, head);
	if (tail)
		memcpy(lrb->out_scratch + head, raw_start, tail);

	*data_ptr = lrb->out_scratch;
	*buffer_start = lrb->out_scratch;
	*buffer_size = lrb->out_scratch_size;

	return 0;
}

static int linear_ring_release_data(struct sof_source *source, size_t free_size)
{
	struct linear_ring_buffer *lrb = linear_ring_from_source(source);

	return source_release_data(audio_buffer_get_source(lrb->backing), free_size);
}

static void linear_ring_reset(struct sof_audio_buffer *audio_buffer)
{
	struct linear_ring_buffer *lrb =
		container_of(audio_buffer, struct linear_ring_buffer, audio_buffer);

	lrb->in_wrapped = false;
	audio_buffer_reset(lrb->backing);
}

static void linear_ring_free(struct sof_audio_buffer *audio_buffer)
{
	struct linear_ring_buffer *lrb =
		container_of(audio_buffer, struct linear_ring_buffer, audio_buffer);
	struct mod_alloc_ctx *alloc = audio_buffer->alloc;

	audio_buffer_free(lrb->backing);
	linear_free(alloc, lrb->in_scratch);
	linear_free(alloc, lrb->out_scratch);
	linear_free(alloc, lrb);
}

static const struct source_ops linear_ring_source_ops = {
	.get_data_available = linear_ring_get_data_available,
	.get_data = linear_ring_get_data,
	.release_data = linear_ring_release_data,
	.audio_set_ipc_params = audio_buffer_source_set_ipc_params,
	.on_audio_format_set = audio_buffer_source_on_audio_format_set,
	.set_alignment_constants = audio_buffer_source_set_alignment_constants,
	.get_state = audio_buffer_source_get_state,
};

static const struct sink_ops linear_ring_sink_ops = {
	.get_free_size = linear_ring_get_free_size,
	.get_buffer = linear_ring_get_buffer,
	.commit_buffer = linear_ring_commit_buffer,
	.audio_set_ipc_params = audio_buffer_sink_set_ipc_params,
	.on_audio_format_set = audio_buffer_sink_on_audio_format_set,
	.set_alignment_constants = audio_buffer_sink_set_alignment_constants,
	.get_lft = audio_buffer_sink_get_lft,
	.get_state = audio_buffer_sink_get_state,
};

static const struct audio_buffer_ops linear_ring_audio_ops = {
	.free = linear_ring_free,
	.reset = linear_ring_reset,
};

__cold struct linear_ring_buffer *linear_ring_buffer_create(struct mod_alloc_ctx *alloc,
							    struct sof_audio_buffer *backing,
							    bool linear_in,
							    bool linear_out,
							    size_t max_in_chunk,
							    size_t max_out_chunk)
{
	struct linear_ring_buffer *lrb;

	assert_can_be_cold();

	if (!backing || (linear_in && !max_in_chunk) || (linear_out && !max_out_chunk))
		return NULL;

	lrb = linear_alloc(alloc, sizeof(*lrb));
	if (!lrb)
		return NULL;

	memset(lrb, 0, sizeof(*lrb));
	lrb->backing = backing;
	lrb->linear_in = linear_in;
	lrb->linear_out = linear_out;

	if (linear_in) {
		lrb->in_scratch = linear_alloc(alloc, max_in_chunk);
		if (!lrb->in_scratch)
			goto err;
		lrb->in_scratch_size = max_in_chunk;
	}

	if (linear_out) {
		lrb->out_scratch = linear_alloc(alloc, max_out_chunk);
		if (!lrb->out_scratch)
			goto err;
		lrb->out_scratch_size = max_out_chunk;
	}

	audio_buffer_init(&lrb->audio_buffer, BUFFER_TYPE_LINEAR_RING_BUFFER,
			  backing->is_shared, &linear_ring_source_ops,
			  &linear_ring_sink_ops, &linear_ring_audio_ops,
			  backing->audio_stream_params);
	lrb->audio_buffer.alloc = alloc;

	sink_set_min_free_space(audio_buffer_get_sink(&lrb->audio_buffer),
				sink_get_min_free_space(audio_buffer_get_sink(backing)));
	source_set_min_available(audio_buffer_get_source(&lrb->audio_buffer),
				 source_get_min_available(audio_buffer_get_source(backing)));

	return lrb;

err:
	linear_free(alloc, lrb->in_scratch);
	linear_free(alloc, lrb->out_scratch);
	linear_free(alloc, lrb);
	return NULL;
}
