// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation. All rights reserved.

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <sof/common.h>
#include <sof/lib/cold.h>
#include <sof/lib/cache.h>
#include <sof/lib/alloc.h>
#include <sof/lib/string.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/shared_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>

static inline size_t shared_buffer_align(void)
{
#ifdef PLATFORM_DCACHE_ALIGN
	return PLATFORM_DCACHE_ALIGN;
#elif defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 0)
	return CONFIG_DCACHE_LINE_SIZE;
#else
	return 64;
#endif
}

static inline struct shared_buffer *shared_buffer_from_sink(struct sof_sink *sink)
{
	struct sof_audio_buffer *audio_buffer = sof_audio_buffer_from_sink(sink);

	return container_of(audio_buffer, struct shared_buffer, audio_buffer);
}

static inline struct shared_buffer *shared_buffer_from_source(struct sof_source *source)
{
	struct sof_audio_buffer *audio_buffer = sof_audio_buffer_from_source(source);

	return container_of(audio_buffer, struct shared_buffer, audio_buffer);
}

static void *shared_alloc(struct mod_alloc_ctx *alloc, size_t size, size_t align)
{
	if (alloc)
		return sof_ctx_alloc(alloc, 0, size, align);

	return sof_heap_alloc(sof_sys_user_heap_get(), 0, size, align);
}

static void shared_free(struct mod_alloc_ctx *alloc, void *ptr)
{
	if (!ptr)
		return;

	if (alloc)
		sof_ctx_free(alloc, ptr);
	else
		sof_heap_free(sof_sys_user_heap_get(), ptr);
}

__cold struct shared_buffer_pool *shared_buffer_pool_create(struct mod_alloc_ctx *alloc,
							    size_t slot_size)
{
	struct shared_buffer_pool *pool;
	size_t align = shared_buffer_align();
	size_t stride;

	assert_can_be_cold();

	if (!slot_size)
		return NULL;

	stride = ROUND_UP(slot_size, align);

	pool = shared_alloc(alloc, sizeof(*pool), 0);
	if (!pool)
		return NULL;

	memset(pool, 0, sizeof(*pool));
	pool->alloc = alloc;
	pool->slot_size = slot_size;
	pool->slot_stride = stride;

	pool->base = shared_alloc(alloc, stride * SHARED_BUFFER_NUM_SLOTS, align);
	if (!pool->base) {
		shared_free(alloc, pool);
		return NULL;
	}

	memset(pool->base, 0, stride * SHARED_BUFFER_NUM_SLOTS);
	pool->slots[0] = pool->base;
	pool->slots[1] = pool->base + stride;

	return pool;
}

__cold int shared_buffer_pool_resize(struct shared_buffer_pool *pool, size_t new_slot_size)
{
	size_t align = shared_buffer_align();
	size_t new_stride;
	uint8_t *new_base;

	assert_can_be_cold();

	if (!pool || !new_slot_size)
		return -EINVAL;

	if (new_slot_size <= pool->slot_size)
		return 0;

	new_stride = ROUND_UP(new_slot_size, align);
	new_base = shared_alloc(pool->alloc, new_stride * SHARED_BUFFER_NUM_SLOTS, align);
	if (!new_base)
		return -ENOMEM;

	memset(new_base, 0, new_stride * SHARED_BUFFER_NUM_SLOTS);
	shared_free(pool->alloc, pool->base);

	pool->base = new_base;
	pool->slot_size = new_slot_size;
	pool->slot_stride = new_stride;
	pool->slots[0] = new_base;
	pool->slots[1] = new_base + new_stride;

	return 0;
}

__cold void shared_buffer_pool_free(struct shared_buffer_pool *pool)
{
	assert_can_be_cold();

	if (!pool)
		return;

	shared_free(pool->alloc, pool->base);
	shared_free(pool->alloc, pool);
}

static size_t shared_buffer_get_free_size(struct sof_sink *sink)
{
	struct shared_buffer *sb = shared_buffer_from_sink(sink);
	size_t used = sb->avail + sb->retained;

	if (used >= sb->pool->slot_size)
		return 0;

	return sb->pool->slot_size - used;
}

static int shared_buffer_get_buffer(struct sof_sink *sink, size_t req_size,
				    void **data_ptr, void **buffer_start,
				    size_t *buffer_size)
{
	struct shared_buffer *sb = shared_buffer_from_sink(sink);
	uint8_t *slot = shared_buffer_pool_slot(sb->pool, sb->slot_idx);

	if (req_size > shared_buffer_get_free_size(sink))
		return -ENODATA;

	/* Restore any retained tail bytes to the start of the linear slot */
	if (sb->retained) {
		memcpy(slot, sb->clipboard, sb->retained);
		sb->avail = sb->retained;
		sb->retained = 0;
		sb->read_pos = 0;
	} else if (sb->read_pos && sb->avail) {
		memmove(slot, slot + sb->read_pos, sb->avail);
		sb->read_pos = 0;
	} else if (!sb->avail) {
		sb->read_pos = 0;
	}

	*data_ptr = slot + sb->avail;
	*buffer_start = slot;
	*buffer_size = sb->pool->slot_size;

	return 0;
}

static int shared_buffer_commit_buffer(struct sof_sink *sink, size_t commit_size)
{
	struct shared_buffer *sb = shared_buffer_from_sink(sink);

	if (commit_size > shared_buffer_get_free_size(sink))
		return -EINVAL;

	sb->avail += commit_size;
	return 0;
}

static size_t shared_buffer_get_data_available(struct sof_source *source)
{
	struct shared_buffer *sb = shared_buffer_from_source(source);

	return sb->avail + sb->retained;
}

static int shared_buffer_get_data(struct sof_source *source, size_t req_size,
				  void const **data_ptr, void const **buffer_start,
				  size_t *buffer_size)
{
	struct shared_buffer *sb = shared_buffer_from_source(source);
	uint8_t *slot = shared_buffer_pool_slot(sb->pool, sb->slot_idx);

	if (req_size > sb->avail + sb->retained)
		return -ENODATA;

	/* Restore retained tail bytes if consumer reads before producer writes */
	if (sb->retained) {
		if (sb->avail) {
			memmove(slot + sb->retained, slot + sb->read_pos, sb->avail);
			sb->read_pos = 0;
		}
		memcpy(slot, sb->clipboard, sb->retained);
		sb->avail += sb->retained;
		sb->retained = 0;
	}

	*data_ptr = slot + sb->read_pos;
	*buffer_start = slot;
	*buffer_size = sb->pool->slot_size;

	return 0;
}

static int shared_buffer_release_data(struct sof_source *source, size_t free_size)
{
	struct shared_buffer *sb = shared_buffer_from_source(source);
	uint8_t *slot = shared_buffer_pool_slot(sb->pool, sb->slot_idx);

	if (free_size > sb->avail)
		return -EINVAL;

	sb->read_pos += free_size;
	sb->avail -= free_size;

	if (!sb->avail) {
		/* Full drain: slot is completely free for the next LL stage */
		sb->read_pos = 0;
		return 0;
	}

	/* Stash retained tail into per-edge clipboard so the shared slot is freed */
	if (sb->clipboard && sb->avail <= sb->retention_max) {
		memcpy(sb->clipboard, slot + sb->read_pos, sb->avail);
		sb->retained = sb->avail;
		sb->avail = 0;
		sb->read_pos = 0;
	} else if (sb->read_pos) {
		memmove(slot, slot + sb->read_pos, sb->avail);
		sb->read_pos = 0;
	}

	return 0;
}

static void shared_buffer_reset(struct sof_audio_buffer *audio_buffer)
{
	struct shared_buffer *sb = container_of(audio_buffer, struct shared_buffer, audio_buffer);

	sb->avail = 0;
	sb->read_pos = 0;
	sb->retained = 0;
}

static void shared_buffer_free(struct sof_audio_buffer *audio_buffer)
{
	struct shared_buffer *sb = container_of(audio_buffer, struct shared_buffer, audio_buffer);
	struct mod_alloc_ctx *alloc = audio_buffer->alloc;

	shared_free(alloc, sb->clipboard);
	shared_free(alloc, sb);
}

static const struct source_ops shared_buffer_source_ops = {
	.get_data_available = shared_buffer_get_data_available,
	.get_data = shared_buffer_get_data,
	.release_data = shared_buffer_release_data,
	.audio_set_ipc_params = audio_buffer_source_set_ipc_params,
	.on_audio_format_set = audio_buffer_source_on_audio_format_set,
	.set_alignment_constants = audio_buffer_source_set_alignment_constants,
	.get_state = audio_buffer_source_get_state,
};

static const struct sink_ops shared_buffer_sink_ops = {
	.get_free_size = shared_buffer_get_free_size,
	.get_buffer = shared_buffer_get_buffer,
	.commit_buffer = shared_buffer_commit_buffer,
	.audio_set_ipc_params = audio_buffer_sink_set_ipc_params,
	.on_audio_format_set = audio_buffer_sink_on_audio_format_set,
	.set_alignment_constants = audio_buffer_sink_set_alignment_constants,
	.get_lft = audio_buffer_sink_get_lft,
	.get_state = audio_buffer_sink_get_state,
};

static const struct audio_buffer_ops shared_buffer_audio_ops = {
	.free = shared_buffer_free,
	.reset = shared_buffer_reset,
};

__cold struct shared_buffer *shared_buffer_create(struct mod_alloc_ctx *alloc,
						  struct shared_buffer_pool *pool,
						  uint8_t slot_idx,
						  size_t min_available,
						  size_t min_free_space,
						  size_t retention_max,
						  uint32_t id)
{
	struct shared_buffer *sb;
	uint32_t type = retention_max ? BUFFER_TYPE_SHARED_BUFFER_RETENTION
				      : BUFFER_TYPE_SHARED_BUFFER;

	assert_can_be_cold();

	if (!pool)
		return NULL;

	sb = shared_alloc(alloc, sizeof(*sb), 0);
	if (!sb)
		return NULL;

	memset(sb, 0, sizeof(*sb));

	if (retention_max) {
		sb->clipboard = shared_alloc(alloc, retention_max, 0);
		if (!sb->clipboard) {
			shared_free(alloc, sb);
			return NULL;
		}
		memset(sb->clipboard, 0, retention_max);
		sb->retention_max = retention_max;
	}

	sb->pool = pool;
	sb->slot_idx = slot_idx & 1U;
	sb->stream_params.id = id;

	audio_buffer_init(&sb->audio_buffer, type, false,
			  &shared_buffer_source_ops, &shared_buffer_sink_ops,
			  &shared_buffer_audio_ops, &sb->stream_params);
	sb->audio_buffer.alloc = alloc;

	sink_set_min_free_space(audio_buffer_get_sink(&sb->audio_buffer), min_free_space);
	source_set_min_available(audio_buffer_get_source(&sb->audio_buffer), min_available);

	return sb;
}
