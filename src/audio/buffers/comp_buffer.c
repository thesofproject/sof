// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#if CONFIG_PIPELINE_2_0
#include <sof/audio/shared_buffer.h>
#endif
#include <sof/audio/sink_source_utils.h>
#include <sof/common.h>
#include <rtos/alloc.h>
#include <rtos/cache.h>
#include <sof/lib/cold.h>
#include <sof/lib/vregion.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/dp_schedule.h>
#include <zephyr/spinlock.h>
#include <zephyr/llext/symbol.h>
#include <ipc/topology.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/__assert.h>
#include <string.h>

LOG_MODULE_REGISTER(buffer, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(buffer);
/* unused with Zephyr, generates no output */

static size_t comp_buffer_get_data_available(struct sof_source *source)
{
	struct comp_buffer *buffer = comp_buffer_get_from_source(source);

	return audio_stream_get_avail_bytes(&buffer->stream);
}

static int comp_buffer_get_data(struct sof_source *source, size_t req_size,
				void const **data_ptr, void const **buffer_start,
				size_t *buffer_size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_source(source);

	if (req_size > audio_stream_get_avail_bytes(&buffer->stream))
		return -ENODATA;

	buffer_stream_invalidate(buffer, req_size);

	/* get circular buffer parameters */
	*data_ptr = buffer->stream.r_ptr;
	*buffer_start = buffer->stream.addr;
	*buffer_size = buffer->stream.size;
	return 0;
}

#if CONFIG_PIPELINE_2_0
static inline void comp_buffer_release_shared_slot(struct comp_buffer *buffer)
{
	if (buffer->uses_shared_pool && buffer->shared_pool) {
		struct shared_buffer_pool *pool = buffer->shared_pool;
		uint8_t idx = buffer->shared_slot_idx & 1U;

		if (pool->slot_owner[idx] == buffer)
			pool->slot_owner[idx] = NULL;
	}
}

static inline void comp_buffer_detach_shared_pool(struct comp_buffer *buffer)
{
	if (buffer->uses_shared_pool && buffer->shared_pool)
		buffer->shared_pool->slot_users[buffer->shared_slot_idx]--;

	buffer->uses_shared_pool = false;
	buffer->shared_pool = NULL;
}

static inline void comp_buffer_on_consume(struct comp_buffer *buffer)
{
	/*
	 * Reset D$-friendly LL buffers to offset 0 once drained so every LL
	 * cycle accesses contiguous memory from the start of the buffer/slot,
	 * and release shared ping-pong slot ownership.
	 */
	if (buffer->reset_on_drain && !audio_stream_get_avail_bytes(&buffer->stream)) {
		audio_stream_reset(&buffer->stream);
		comp_buffer_release_shared_slot(buffer);
	}
}
#endif

static int comp_buffer_release_data(struct sof_source *source, size_t free_size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_source(source);

	if (free_size) {
		audio_stream_consume(&buffer->stream, free_size);
#if CONFIG_PIPELINE_2_0
		comp_buffer_on_consume(buffer);
#endif
	}

	return 0;
}

static size_t comp_buffer_get_free_size(struct sof_sink *sink)
{
	struct comp_buffer *buffer = comp_buffer_get_from_sink(sink);

	return audio_stream_get_free_bytes(&buffer->stream);
}

static int comp_buffer_get_buffer(struct sof_sink *sink, size_t req_size,
				  void **data_ptr, void **buffer_start, size_t *buffer_size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_sink(sink);

	if (req_size >  audio_stream_get_free_bytes(&buffer->stream))
		return -ENODATA;

#if CONFIG_PIPELINE_2_0
	if (buffer->uses_shared_pool && buffer->shared_pool) {
		struct shared_buffer_pool *pool = buffer->shared_pool;
		uint8_t idx = buffer->shared_slot_idx & 1U;
		struct comp_buffer *owner = pool->slot_owner[idx];

		if (owner && owner != buffer &&
		    audio_stream_get_avail_bytes(&owner->stream) > 0) {
			pool->slot_conflict_count++;
			LOG_WRN_BUF(buffer, "shared_pool slot %u busy (owner %u has %u avail)",
				    idx, buf_get_id(owner),
				    audio_stream_get_avail_bytes(&owner->stream));
			return -EBUSY;
		}
		pool->slot_owner[idx] = buffer;
	}
#endif

	/* get circular buffer parameters */
	*data_ptr = buffer->stream.w_ptr;
	*buffer_start = buffer->stream.addr;
	*buffer_size = buffer->stream.size;
	return 0;
}

static int comp_buffer_commit_buffer(struct sof_sink *sink, size_t commit_size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_sink(sink);

	if (commit_size) {
		buffer_stream_writeback(buffer, commit_size);
		comp_update_buffer_produce(buffer, commit_size);
	}

	return 0;
}

static int comp_buffer_sink_get_state(struct sof_sink *sink)
{
	struct comp_buffer *buffer = comp_buffer_get_from_sink(sink);

	return comp_get_state(comp_buffer_get_sink_component(buffer));
}

static int comp_buffer_source_get_state(struct sof_source *source)
{
	struct comp_buffer *buffer = comp_buffer_get_from_source(source);

	return comp_get_state(comp_buffer_get_source_component(buffer));
}

static int comp_buffer_sink_set_size(struct sof_sink *sink, size_t size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_sink(sink);

	return buffer_set_size(buffer, size, buffer->stream.byte_align_req);
}

static int comp_buffer_source_set_size(struct sof_source *source, size_t size)
{
	struct comp_buffer *buffer = comp_buffer_get_from_source(source);

	return buffer_set_size(buffer, size, buffer->stream.byte_align_req);
}

static int comp_buffer_set_ipc_params(struct sof_audio_buffer *audio_buffer,
				      struct sof_ipc_stream_params *params,
				      bool force_update)
{
	struct comp_buffer *buffer = container_of(audio_buffer, struct comp_buffer, audio_buffer);

	return buffer_set_params(buffer, params, force_update);
}

static int comp_buffer_format_set(struct sof_audio_buffer *audio_buffer)
{
	struct comp_buffer *buffer = container_of(audio_buffer, struct comp_buffer, audio_buffer);

	audio_stream_recalc_align(&buffer->stream);
	return 0;
}

static int comp_buffer_set_alignment_constants(struct sof_audio_buffer *audio_buffer,
					       const uint32_t byte_align,
					       const uint32_t frame_align_req)
{
	struct comp_buffer *buffer = container_of(audio_buffer, struct comp_buffer, audio_buffer);

	audio_stream_set_align(byte_align, frame_align_req, &buffer->stream);
	return 0;
}

static void comp_buffer_reset(struct sof_audio_buffer *audio_buffer)
{
	struct comp_buffer *buffer = container_of(audio_buffer, struct comp_buffer, audio_buffer);

	/* reset rw pointers and avail/free bytes counters */
	audio_stream_reset(&buffer->stream);
#if CONFIG_PIPELINE_2_0
	comp_buffer_release_shared_slot(buffer);
#endif
	/* clear buffer contents */
	buffer_zero(buffer);
}

/* free component in the pipeline */
static void comp_buffer_free(struct sof_audio_buffer *audio_buffer)
{
	if (!audio_buffer)
		return;

	CORE_CHECK_STRUCT(audio_buffer);

	struct comp_buffer *buffer = container_of(audio_buffer, struct comp_buffer, audio_buffer);

	LOG_DBG_BUF(buffer, "entry");

	struct mod_alloc_ctx *alloc = buffer->audio_buffer.alloc;

	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

#if CONFIG_PIPELINE_2_0
	comp_buffer_release_shared_slot(buffer);
	if (buffer->stream.addr && !buffer->uses_shared_pool) {
#else
	if (buffer->stream.addr) {
#endif
		if (alloc)
			sof_ctx_free(alloc, buffer->stream.addr);
		else
			sof_heap_free(sof_sys_user_heap_get(), buffer->stream.addr);
	}

	if (alloc && alloc->vreg) {
		struct vregion *vreg = alloc->vreg;

		/*
		 * The alloc ctx of a DP module is in its vregion, which the
		 * last vregion_put() frees, together with the ctx.
		 */
		vregion_free(vreg, buffer);
		vregion_put(vreg);
	} else {
		sof_heap_free(alloc ? alloc->heap : NULL, buffer);
	}
}

APP_TASK_DATA static const struct source_ops comp_buffer_source_ops = {
	.get_data_available = comp_buffer_get_data_available,
	.get_data = comp_buffer_get_data,
	.release_data = comp_buffer_release_data,
	.audio_set_ipc_params = audio_buffer_source_set_ipc_params,
	.on_audio_format_set = audio_buffer_source_on_audio_format_set,
	.set_alignment_constants = audio_buffer_source_set_alignment_constants,
	.get_state = comp_buffer_source_get_state,
	.set_size = comp_buffer_source_set_size,
};

APP_TASK_DATA static const struct sink_ops comp_buffer_sink_ops = {
	.get_free_size = comp_buffer_get_free_size,
	.get_buffer = comp_buffer_get_buffer,
	.commit_buffer = comp_buffer_commit_buffer,
	.audio_set_ipc_params = audio_buffer_sink_set_ipc_params,
	.on_audio_format_set = audio_buffer_sink_on_audio_format_set,
	.set_alignment_constants = audio_buffer_sink_set_alignment_constants,
	.get_lft = audio_buffer_sink_get_lft,
	.get_state = comp_buffer_sink_get_state,
	.set_size = comp_buffer_sink_set_size,
};

static const struct audio_buffer_ops audio_buffer_ops = {
	.free = comp_buffer_free,
	.reset = comp_buffer_reset,
	.audio_set_ipc_params = comp_buffer_set_ipc_params,
	.on_audio_format_set = comp_buffer_format_set,
	.set_alignment_constants = comp_buffer_set_alignment_constants,
};

static struct comp_buffer *buffer_alloc_struct(struct mod_alloc_ctx *alloc,
					       void *stream_addr, size_t size,
					       uint32_t flags, bool is_shared)
{
	struct comp_buffer *buffer;

	LOG_DBG("entry");

	/* allocate new buffer, but add coherent if shared with other cores */
	if (is_shared)
		flags |= SOF_MEM_FLAG_COHERENT;

	buffer = sof_ctx_alloc(alloc, flags, sizeof(*buffer), 0);
	if (!buffer) {
		LOG_ERR("could not alloc structure");
		return NULL;
	}

	memset(buffer, 0, sizeof(*buffer));

	buffer->flags = flags;
	/* Force channels to 2 for init to prevent bad call to clz in buffer_init_stream */
	buffer->stream.runtime_stream_params.channels = 2;

	audio_buffer_init(&buffer->audio_buffer, BUFFER_TYPE_LEGACY_BUFFER, is_shared,
			  &comp_buffer_source_ops, &comp_buffer_sink_ops, &audio_buffer_ops,
			  &buffer->stream.runtime_stream_params);

	/* From here no more uncached access to the buffer object, except its list headers */
	audio_stream_set_addr(&buffer->stream, stream_addr);
	buffer_init_stream(buffer, size);

	audio_stream_set_underrun(&buffer->stream, !!(flags & SOF_BUF_UNDERRUN_PERMITTED));
	audio_stream_set_overrun(&buffer->stream, !!(flags & SOF_BUF_OVERRUN_PERMITTED));
	buffer->audio_buffer.alloc = alloc;

	comp_buffer_reset_source_list(buffer);
	comp_buffer_reset_sink_list(buffer);

	return buffer;
}

struct comp_buffer *buffer_alloc_empty(struct mod_alloc_ctx *alloc, uint32_t flags,
				       bool is_shared)
{
	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

	return buffer_alloc_struct(alloc, NULL, 0, flags, is_shared);
}

struct comp_buffer *buffer_alloc(struct mod_alloc_ctx *alloc, size_t size, uint32_t flags,
				 uint32_t align, bool is_shared)
{
	struct comp_buffer *buffer;
	void *stream_addr;

	LOG_DBG("entry");

	/* validate request */
	if (size == 0) {
		LOG_ERR("new size = %zu is invalid", size);
		return NULL;
	}

	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

	if (alloc)
		stream_addr = sof_ctx_alloc(alloc, flags, size, align);
	else
		stream_addr = sof_heap_alloc(sof_sys_user_heap_get(),
					     flags | SOF_MEM_FLAG_LARGE_BUFFER, size, align);

	if (!stream_addr) {
		LOG_ERR("could not alloc size = %zu bytes of flags = 0x%x",
		       size, flags);
		return NULL;
	}

	buffer = buffer_alloc_struct(alloc, stream_addr, size, flags, is_shared);
	if (!buffer) {
		LOG_ERR("could not alloc buffer structure");

		if (alloc)
			sof_ctx_free(alloc, stream_addr);
		else
			sof_heap_free(sof_sys_user_heap_get(), stream_addr);
	}

	return buffer;
}

struct comp_buffer *buffer_alloc_range(struct mod_alloc_ctx *alloc, size_t preferred_size,
				       size_t minimum_size,
				       uint32_t flags, uint32_t align, bool is_shared)
{
	struct comp_buffer *buffer;
	size_t size;
	void *stream_addr = NULL;

	LOG_DBG("%zu -- %zu bytes", minimum_size, preferred_size);

	/* validate request */
	if (minimum_size == 0 || preferred_size < minimum_size) {
		LOG_ERR("new size range %zu -- %zu is invalid",
		       minimum_size, preferred_size);
		return NULL;
	}

	/* Align preferred size to a multiple of the minimum size */
	if (preferred_size % minimum_size)
		preferred_size += minimum_size - preferred_size % minimum_size;

	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

	for (size = preferred_size; size >= minimum_size; size -= minimum_size) {
		if (alloc)
			stream_addr = sof_ctx_alloc(alloc, flags, size, align);
		else
			stream_addr = sof_heap_alloc(sof_sys_user_heap_get(),
						     flags | SOF_MEM_FLAG_LARGE_BUFFER, size,
						     align);

		if (stream_addr)
			break;
	}

	LOG_DBG("allocated %zu bytes", size);

	if (!stream_addr) {
		LOG_ERR("could not alloc size = %zu bytes of type = 0x%x",
		       minimum_size, flags);
		return NULL;
	}

	buffer = buffer_alloc_struct(alloc, stream_addr, size, flags, is_shared);
	if (!buffer) {
		LOG_ERR("could not alloc buffer structure");

		if (alloc)
			sof_ctx_free(alloc, stream_addr);
		else
			sof_heap_free(sof_sys_user_heap_get(), stream_addr);
	}

	return buffer;
}

void buffer_zero(struct comp_buffer *buffer)
{
	LOG_DBG_BUF(buffer, "entry");
	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	if (!audio_stream_get_addr(&buffer->stream) || !audio_stream_get_size(&buffer->stream))
		return;

	memset(audio_stream_get_addr(&buffer->stream), 0, audio_stream_get_size(&buffer->stream));
	if (buffer->flags & SOF_MEM_FLAG_DMA)
		sys_cache_data_flush_range((void *)
					   audio_stream_get_addr(&buffer->stream),
					   audio_stream_get_size(&buffer->stream));
}

int buffer_set_size(struct comp_buffer *buffer, uint32_t size, uint32_t alignment)
{
	void *new_ptr = NULL;
	struct mod_alloc_ctx *alloc = buffer->audio_buffer.alloc;

	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	/* validate request */
	if (size == 0) {
		LOG_ERR_BUF(buffer, "resize size = %u is invalid", size);
		return -EINVAL;
	}

	if (size == audio_stream_get_size(&buffer->stream))
		return 0;

	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

	if (alloc)
		new_ptr = sof_ctx_alloc(alloc, buffer->flags, size, alignment);
	else
		new_ptr = sof_heap_alloc(sof_sys_user_heap_get(),
					 buffer->flags | SOF_MEM_FLAG_LARGE_BUFFER, size,
					 alignment);

	/* we couldn't allocate bigger chunk */
	if (!new_ptr && size > audio_stream_get_size(&buffer->stream)) {
		LOG_ERR_BUF(buffer, "resize can't alloc %u bytes of flags 0x%x",
			audio_stream_get_size(&buffer->stream), buffer->flags);
		return -ENOMEM;
	}

	/* use bigger chunk, else just use the old chunk but set smaller */
	if (new_ptr) {
#if CONFIG_PIPELINE_2_0
		comp_buffer_release_shared_slot(buffer);
		if (audio_stream_get_addr(&buffer->stream) && !buffer->uses_shared_pool) {
#else
		if (audio_stream_get_addr(&buffer->stream)) {
#endif
			if (alloc)
				sof_ctx_free(alloc, audio_stream_get_addr(&buffer->stream));
			else
				sof_heap_free(sof_sys_user_heap_get(),
					      audio_stream_get_addr(&buffer->stream));
		}
#if CONFIG_PIPELINE_2_0
		comp_buffer_detach_shared_pool(buffer);
#endif

		audio_stream_set_addr(&buffer->stream, new_ptr);
	}

	buffer_init_stream(buffer, size);

	return 0;
}

int buffer_set_size_range(struct comp_buffer *buffer, size_t preferred_size, size_t minimum_size,
			  uint32_t alignment)
{
	const size_t actual_size = audio_stream_get_size(&buffer->stream);
	void *new_ptr = NULL;
	size_t new_size;
	struct mod_alloc_ctx *alloc = buffer->audio_buffer.alloc;

	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	/* validate request */
	if (minimum_size == 0 || preferred_size < minimum_size) {
		LOG_ERR_BUF(buffer, "resize size range %zu -- %zu is invalid", minimum_size,
			preferred_size);
		return -EINVAL;
	}

	/* Align preferred size to a multiple of the minimum size */
	if (preferred_size % minimum_size)
		preferred_size += minimum_size - preferred_size % minimum_size;

	if (preferred_size == actual_size)
		return 0;

	__ASSERT_NO_MSG(!IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || alloc);

	for (new_size = preferred_size; new_size >= minimum_size;
	     new_size -= minimum_size) {
		if (alloc)
			new_ptr = sof_ctx_alloc(alloc, buffer->flags, new_size, alignment);
		else
			new_ptr = sof_heap_alloc(sof_sys_user_heap_get(),
						 buffer->flags | SOF_MEM_FLAG_LARGE_BUFFER,
						 new_size, alignment);

		if (new_ptr)
			break;
	}

	/* we couldn't allocate bigger chunk */
	if (!new_ptr && new_size > actual_size) {
		LOG_ERR_BUF(buffer, "resize can't alloc %zu bytes of flags 0x%x", new_size,
			buffer->flags);
		return -ENOMEM;
	}

	/* use bigger chunk, else just use the old chunk but set smaller */
	if (new_ptr) {
#if CONFIG_PIPELINE_2_0
		comp_buffer_release_shared_slot(buffer);
		if (audio_stream_get_addr(&buffer->stream) && !buffer->uses_shared_pool) {
#else
		if (audio_stream_get_addr(&buffer->stream)) {
#endif
			if (alloc)
				sof_ctx_free(alloc, audio_stream_get_addr(&buffer->stream));
			else
				sof_heap_free(sof_sys_user_heap_get(),
					      audio_stream_get_addr(&buffer->stream));
		}
#if CONFIG_PIPELINE_2_0
		comp_buffer_detach_shared_pool(buffer);
#endif

		audio_stream_set_addr(&buffer->stream, new_ptr);
	}

	buffer_init_stream(buffer, new_size);

	return 0;
}

int buffer_set_params(struct comp_buffer *buffer,
		      struct sof_ipc_stream_params *params, bool force_update)
{
	int ret;
	int i;

	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	if (!params) {
		LOG_ERR_BUF(buffer, "!params");
		return -EINVAL;
	}

	if (audio_buffer_hw_params_configured(&buffer->audio_buffer) && !force_update)
		return 0;

	ret = audio_stream_set_params(&buffer->stream, params);
	if (ret < 0) {
		LOG_ERR_BUF(buffer, "audio_stream_set_params failed");
		return -EINVAL;
	}

	audio_stream_set_buffer_fmt(&buffer->stream, params->buffer_fmt);
	for (i = 0; i < SOF_IPC_MAX_CHANNELS; i++)
		audio_buffer_set_chmap(&buffer->audio_buffer, i, params->chmap[i]);

	audio_buffer_set_hw_params_configured(&buffer->audio_buffer);

	return 0;
}
EXPORT_SYMBOL(buffer_set_params);

bool buffer_params_match(struct comp_buffer *buffer,
			 struct sof_ipc_stream_params *params, uint32_t flag)
{
	__ASSERT_NO_MSG(params);
	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	if ((flag & BUFF_PARAMS_FRAME_FMT) &&
	     audio_stream_get_frm_fmt(&buffer->stream) != params->frame_fmt)
		return false;

	if ((flag & BUFF_PARAMS_RATE) &&
	     audio_stream_get_rate(&buffer->stream) != params->rate)
		return false;

	if ((flag & BUFF_PARAMS_CHANNELS) &&
	     audio_stream_get_channels(&buffer->stream) != params->channels)
		return false;

	return true;
}

void comp_update_buffer_produce(struct comp_buffer *buffer, uint32_t bytes)
{
	/* return if no bytes */
	if (!bytes) {
#if CONFIG_SOF_LOG_DBG_BUFFER
		struct comp_dev *src_component = comp_buffer_get_source_component(buffer);
		struct comp_dev *sink_component = comp_buffer_get_sink_component(buffer);

		LOG_DBG_BUF(buffer, "no bytes to produce, source->comp.id = %u, source->comp.type = %u, sink->comp.id = %u, sink->comp.type = %u",
			src_component ? dev_comp_id(src_component) : (unsigned int)UINT32_MAX,
			src_component ? dev_comp_type(src_component) : (unsigned int)UINT32_MAX,
			sink_component ? dev_comp_id(sink_component) : (unsigned int)UINT32_MAX,
			sink_component ? dev_comp_type(sink_component) : (unsigned int)UINT32_MAX);
#endif
		return;
	}

	void *produce_begin = audio_stream_get_wptr(&buffer->stream);

#if CONFIG_PIPELINE_2_0
	if (buffer->uses_shared_pool && buffer->shared_pool) {
		struct shared_buffer_pool *pool = buffer->shared_pool;
		uint8_t idx = buffer->shared_slot_idx & 1U;

		pool->slot_owner[idx] = buffer;
	}
#endif

	audio_stream_produce(&buffer->stream, bytes);

	/*
	 * Fire generic sink probe when a legacy producer calls
	 * comp_update_buffer_produce() directly without going through
	 * sink_get_buffer() / sink_commit_buffer().
	 */
	if (!buffer->audio_buffer._sink_api.requested_write_frag_size &&
	    buffer->audio_buffer._sink_api.probe &&
	    buffer->audio_buffer._sink_api.probe->on_commit) {
		struct sof_sink *sink = &buffer->audio_buffer._sink_api;

		sink->probe->on_commit(sink, sink->probe->arg, produce_begin,
				       audio_stream_get_addr(&buffer->stream),
				       audio_stream_get_size(&buffer->stream),
				       bytes);
	}

#if CONFIG_SOF_LOG_DBG_BUFFER
	LOG_DBG_BUF(buffer, "((buffer->avail << 16) | buffer->free) = %08x, ((buffer->id << 16) | buffer->size) = %08x",
		(audio_stream_get_avail_bytes(&buffer->stream) << 16) |
		 audio_stream_get_free_bytes(&buffer->stream),
		(buffer->id << 16) | audio_stream_get_size(&buffer->stream));
	LOG_DBG_BUF(buffer, "((buffer->r_ptr - buffer->addr) << 16 | (buffer->w_ptr - buffer->addr)) = %08x",
		((char *)audio_stream_get_rptr(&buffer->stream) -
		 (char *)audio_stream_get_addr(&buffer->stream)) << 16 |
		((char *)audio_stream_get_wptr(&buffer->stream) -
		 (char *)audio_stream_get_addr(&buffer->stream)));
#endif
}

void comp_update_buffer_consume(struct comp_buffer *buffer, uint32_t bytes)
{
	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	/* return if no bytes */
	if (!bytes) {
#if CONFIG_SOF_LOG_DBG_BUFFER
		struct comp_dev *src_component = comp_buffer_get_source_component(buffer);
		struct comp_dev *sink_component = comp_buffer_get_sink_component(buffer);

		LOG_DBG_BUF(buffer, "no bytes to consume, source->comp.id = %u, source->comp.type = %u, sink->comp.id = %u, sink->comp.type = %u",
			src_component ? dev_comp_id(src_component) : (unsigned int)UINT32_MAX,
			src_component ? dev_comp_type(src_component) : (unsigned int)UINT32_MAX,
			sink_component ? dev_comp_id(sink_component) : (unsigned int)UINT32_MAX,
			sink_component ? dev_comp_type(sink_component) : (unsigned int)UINT32_MAX);
#endif
		return;
	}

	audio_stream_consume(&buffer->stream, bytes);

#if CONFIG_PIPELINE_2_0
	comp_buffer_on_consume(buffer);
#endif

#if CONFIG_SOF_LOG_DBG_BUFFER
	LOG_DBG_BUF(buffer, "(buffer->avail << 16) | buffer->free = %08x, (buffer->id << 16) | buffer->size = %08x, (buffer->r_ptr - buffer->addr) << 16 | (buffer->w_ptr - buffer->addr)) = %08x",
		(audio_stream_get_avail_bytes(&buffer->stream) << 16) |
		 audio_stream_get_free_bytes(&buffer->stream),
		(buffer->id << 16) | audio_stream_get_size(&buffer->stream),
		((char *)audio_stream_get_rptr(&buffer->stream) -
		 (char *)audio_stream_get_addr(&buffer->stream)) << 16 |
		((char *)audio_stream_get_wptr(&buffer->stream) -
		 (char *)audio_stream_get_addr(&buffer->stream)));
#endif
}

static inline sys_dnode_t *buffer_comp_list(struct comp_buffer *buffer,
						 int dir)
{
	return dir == PPL_DIR_DOWNSTREAM ?
			&buffer->source_list :  &buffer->sink_list;
}

/*
 * Locking: must be called with interrupts disabled (or sys_mutex held for
 * userspace LL builds)! Serialized IPCs protect us
 * from racing attach / detach calls, but the scheduler can interrupt the IPC
 * thread and begin using the buffer for streaming. FIXME: this is still a
 * problem with different cores.
 *
 * Returns -EALREADY if the buffer is already attached in this direction.
 * Attaching the same buffer twice would corrupt the list (sys_dlist_prepend
 * on an already-linked node creates a self-loop), so callers must propagate
 * the error.
 */
__cold int buffer_attach(struct comp_buffer *buffer, sys_dlist_t *head, int dir)
{
	sys_dnode_t *list = buffer_comp_list(buffer, dir);

	assert_can_be_cold();

	CORE_CHECK_STRUCT(&buffer->audio_buffer);
	if (sys_dnode_is_linked(list))
		return -EALREADY;
	sys_dlist_prepend(head, list);
	return 0;
}

/*
 * Locking: must be called with interrupts disabled (or sys_mutex held for
 * userspace LL builds)! See buffer_attach() above
 * for details
 */
__cold void buffer_detach(struct comp_buffer *buffer, sys_dlist_t *head, int dir)
{
	sys_dnode_t *buf_list = buffer_comp_list(buffer, dir);

	assert_can_be_cold();

	CORE_CHECK_STRUCT(&buffer->audio_buffer);
	if (sys_dnode_is_linked(buf_list))
		sys_dlist_remove(buf_list);
}

#if CONFIG_PIPELINE_2_0
__cold void comp_buffer_attach_shared_pool(struct comp_buffer *buffer,
					   struct shared_buffer_pool *pool,
					   uint8_t slot_idx)
{
	struct mod_alloc_ctx *alloc = buffer->audio_buffer.alloc;

	assert_can_be_cold();
	CORE_CHECK_STRUCT(&buffer->audio_buffer);

	if (!buffer->uses_shared_pool) {
		void *old_addr = audio_stream_get_addr(&buffer->stream);

		if (old_addr) {
			if (alloc)
				sof_ctx_free(alloc, old_addr);
			else
				sof_heap_free(sof_sys_user_heap_get(), old_addr);
		}
	}

	audio_stream_set_addr(&buffer->stream, shared_buffer_pool_slot(pool, slot_idx));
	buffer_init_stream(buffer, pool->slot_size);
	buffer->shared_pool = pool;
	buffer->uses_shared_pool = true;
	buffer->reset_on_drain = true;
	buffer->shared_slot_idx = slot_idx & 1U;
	pool->slot_users[buffer->shared_slot_idx]++;
}
#endif /* CONFIG_PIPELINE_2_0 */
