// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2024 Intel Corporation. All rights reserved.
//
// Author: Marcin Szkudlinski <marcin.szkudlinski@intel.com>

#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <zephyr/sys/__assert.h>
#include <sof/lib/alloc.h>
#include <ipc/stream.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <module/ipc4/base-config.h>
#include <sof/audio/component.h>
#include <module/module/base.h>
#include <sof/audio/audio_buffer.h>
#if CONFIG_PIPELINE_2_0
#include <sof/audio/ring_buffer.h>
#endif
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/sink_source_utils.h>

#if CONFIG_PIPELINE_2_0

int audio_buffer_attach_secondary_buffer(struct sof_audio_buffer *buffer, bool at_input,
					 struct sof_audio_buffer *secondary_buffer)
{
	/* check per-side: allow attaching the same secondary buffer on both sides */
	if (at_input && buffer->secondary_buffer_sink)
		return -EINVAL;
	if (!at_input && buffer->secondary_buffer_source)
		return -EINVAL;

	/* secondary buffer must share audio params with the primary buffer */
	secondary_buffer->audio_stream_params = buffer->audio_stream_params;
	/* for performance reasons pointers to params are also kept in sink/src structures */
	secondary_buffer->_sink_api.audio_stream_params = buffer->audio_stream_params;
	secondary_buffer->_source_api.audio_stream_params = buffer->audio_stream_params;

	if (at_input)
		buffer->secondary_buffer_sink = secondary_buffer;
	else
		buffer->secondary_buffer_source = secondary_buffer;

	return 0;
}

int audio_buffer_sync_secondary_buffer(struct sof_audio_buffer *buffer, size_t limit)
{
	int err;

	struct sof_source *data_src;
	struct sof_sink *data_dst;

	if (buffer->secondary_buffer_sink &&
	    buffer->secondary_buffer_sink == buffer->secondary_buffer_source) {
		/*
		 * Direct shared ring_buffer (DP-to-DP or direct LL <-> DP):
		 * the producer writes directly to the ring_buffer sink API and
		 * the consumer reads directly from the ring_buffer source API.
		 * No copying is needed during the LL cycle; for direct DP -> LL
		 * edges, simply refresh the consumer's per-LL-cycle byte budget.
		 */
		if (buffer->secondary_buffer_sink->buffer_type == BUFFER_TYPE_RING_BUFFER) {
			struct ring_buffer *rb =
				container_of(buffer->secondary_buffer_sink,
					     struct ring_buffer, audio_buffer);

			ring_buffer_ll_cycle_allow(rb, limit);
		}
		return 0;
	}

	if (buffer->secondary_buffer_sink) {
		/*
		 * audio_buffer sink API is shadowed, that means there's a secondary_buffer
		 * at data input
		 * get data from secondary_buffer (use source API)
		 * copy to primary buffer (use sink API)
		 * note! can't use  audio_buffer_get_sink because it will provide a shadowed
		 * sink handler (to a secondary buffer).
		 */
		data_src = audio_buffer_get_source(buffer->secondary_buffer_sink);
		data_dst = &buffer->_sink_api;	/* primary buffer's sink API */
	} else if (buffer->secondary_buffer_source) {
		/*
		 * comp_buffer source API is shadowed, that means there's a secondary_buffer
		 * at data output
		 * get data from comp_buffer (use source API)
		 * copy to secondary_buffer (use sink API)
		 */
		data_src = &buffer->_source_api;
		data_dst = audio_buffer_get_sink(buffer->secondary_buffer_source);

	} else {
		return -EINVAL;
	}

	/*
	 * keep data_available and free_size in local variables to avoid check_time/use_time
	 * race in MIN macro
	 */
	size_t data_available = source_get_data_available(data_src);
	size_t free_size = sink_get_free_size(data_dst);
	size_t to_copy = MIN(MIN(data_available, free_size), limit);

	err = source_to_sink_copy(data_src, data_dst, true, to_copy);
	return err;
}

#endif /* CONFIG_PIPELINE_2_0 */

void audio_buffer_free(struct sof_audio_buffer *buffer)
{
	if (!buffer)
		return;

	CORE_CHECK_STRUCT(buffer);

	if (buffer->_sink_api.probe) {
		struct sof_sink_probe *probe = buffer->_sink_api.probe;

		buffer->_sink_api.probe = NULL;
		if (probe->on_free)
			probe->on_free(probe->arg);
	}
#if CONFIG_PIPELINE_2_0
	audio_buffer_free(buffer->secondary_buffer_sink);
	if (buffer->secondary_buffer_source != buffer->secondary_buffer_sink)
		audio_buffer_free(buffer->secondary_buffer_source);
#endif /* CONFIG_PIPELINE_2_0 */
	/* "virtual destructor": free the buffer internals and buffer memory */
	buffer->ops->free(buffer);
}

static
int audio_buffer_source_set_ipc_params_default(struct sof_audio_buffer *buffer,
					       struct sof_ipc_stream_params *params,
					       bool force_update)
{
	CORE_CHECK_STRUCT(buffer);

	if (audio_buffer_hw_params_configured(buffer) && !force_update)
		return 0;

	struct sof_audio_stream_params *audio_stream_params =
		audio_buffer_get_stream_params(buffer);

	audio_stream_params->frame_fmt = params->frame_fmt;
	audio_stream_params->rate = params->rate;
	audio_stream_params->channels = params->channels;
	audio_stream_params->buffer_fmt = params->buffer_fmt;

	audio_buffer_set_hw_params_configured(buffer);

	if (buffer->ops->on_audio_format_set)
		return buffer->ops->on_audio_format_set(buffer);
	return 0;
}

int audio_buffer_sink_set_ipc_params(struct sof_sink *sink, struct sof_ipc_stream_params *params,
				     bool force_update)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_sink(sink);

	if (buffer->ops->audio_set_ipc_params)
		return buffer->ops->audio_set_ipc_params(buffer, params, force_update);
	return audio_buffer_source_set_ipc_params_default(buffer, params, force_update);
}

int audio_buffer_sink_on_audio_format_set(struct sof_sink *sink)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_sink(sink);

	if (buffer->ops->on_audio_format_set)
		return buffer->ops->on_audio_format_set(buffer);
	return 0;
}

int audio_buffer_sink_set_alignment_constants(struct sof_sink *sink,
					      const uint32_t byte_align,
					      const uint32_t frame_align_req)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_sink(sink);

	if (buffer->ops->set_alignment_constants)
		return buffer->ops->set_alignment_constants(buffer, byte_align, frame_align_req);
	return 0;
}

int audio_buffer_source_set_ipc_params(struct sof_source *source,
				       struct sof_ipc_stream_params *params, bool force_update)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_source(source);

	if (buffer->ops->audio_set_ipc_params)
		return buffer->ops->audio_set_ipc_params(buffer, params, force_update);
	return audio_buffer_source_set_ipc_params_default(buffer, params, force_update);
}

int audio_buffer_source_on_audio_format_set(struct sof_source *source)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_source(source);

	if (buffer->ops->on_audio_format_set)
		return buffer->ops->on_audio_format_set(buffer);
	return 0;
}

int audio_buffer_source_set_alignment_constants(struct sof_source *source,
						const uint32_t byte_align,
						const uint32_t frame_align_req)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_source(source);

	if (buffer->ops->set_alignment_constants)
		return buffer->ops->set_alignment_constants(buffer, byte_align, frame_align_req);
	return 0;
}

uint32_t audio_buffer_sink_get_lft(struct sof_sink *sink)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_sink(sink);
	/* get number of ms in the buffer */
	size_t bytes_per_sec = sink_get_frame_bytes(&buffer->_sink_api) *
			       sink_get_rate(&buffer->_sink_api);
	size_t bytes_per_ms = bytes_per_sec / 1000;

	/* round up for frequencies like 44100 */
	if (bytes_per_ms * 1000 != bytes_per_sec)
		bytes_per_ms++;
	if (!bytes_per_ms)
		return UINT32_MAX;
	uint32_t us_in_buffer =
			1000 * source_get_data_available(&buffer->_source_api) / bytes_per_ms;

	return us_in_buffer;

	/*
	 * NOTE: DP-to-DP connections are supported via a single shared ring_buffer
	 * attached as secondary buffer on both sides of a comp_buffer (interim bridge
	 * ahead of Pipeline 2.0 Phase 3, see issue #7261).
	 *
	 * Remaining Pipeline 2.0 improvements:
	 * 1) module data should be in non-cached memory alias for reliable
	 *    cross-core access to params like period and downstream deadlines
	 * 2) comp_buffer should be replaced with generic audio_buffer via a buffer
	 *    factory so ring_buffer is used directly as the primary buffer
	 */
}

int audio_buffer_sink_get_state(struct sof_sink *sink)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_sink(sink);
	struct processing_module *consumer = source_get_bound_module(&buffer->_source_api);

	if (!consumer || !consumer->dev)
		return COMP_STATE_NOT_EXIST;

	return comp_get_state(consumer->dev);
}

int audio_buffer_source_get_state(struct sof_source *source)
{
	struct sof_audio_buffer *buffer = sof_audio_buffer_from_source(source);
	struct processing_module *producer = sink_get_bound_module(&buffer->_sink_api);

	if (!producer || !producer->dev)
		return COMP_STATE_NOT_EXIST;

	return comp_get_state(producer->dev);
}

void audio_buffer_init(struct sof_audio_buffer *buffer, uint32_t buffer_type, bool is_shared,
		       const struct source_ops *source_ops, const struct sink_ops *sink_ops,
		       const struct audio_buffer_ops *audio_buffer_ops,
		       struct sof_audio_stream_params *audio_stream_params)
{
	CORE_CHECK_STRUCT_INIT(buffer, is_shared);
	buffer->buffer_type = buffer_type;
	buffer->ops = audio_buffer_ops;
	__ASSERT_NO_MSG(audio_buffer_ops->free);
	buffer->audio_stream_params = audio_stream_params;
	buffer->is_shared = is_shared;

	source_init(audio_buffer_get_source(buffer), source_ops,
		    audio_buffer_get_stream_params(buffer));
	sink_init(audio_buffer_get_sink(buffer), sink_ops,
		  audio_buffer_get_stream_params(buffer));
}
