/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2023 Intel Corporation. All rights reserved.
 *
 */

/**
 * @file module/audio/sink_api.h
 * @brief Sink audio endpoint API for module output buffers.
 * @ingroup module_api
 */

#ifndef __MODULE_AUDIO_SINK_API_H__
#define __MODULE_AUDIO_SINK_API_H__

#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "audio_stream.h"
#include "format.h"

/**
 * this is a definition of API to sink of audio data
 *
 * THE SINK is any component that can store data somehow and provide a buffer to be filled
 * with data at request. The sink API does not define how the data will be processed/used
 *
 * The user - a module - sees this API as a destination it must send data to
 * The IMPLEMENTATION - audio_stream, DP Queue - sees this as a producer that
 *			PROVIDES data for processing
 *
 * Examples of components that should expose SINK api
 * - /dev/null
 *     all the data stored in sink buffer are just simply discarded
 * - I2S sender
 *     Data stored in sink buffer will be sent to the external world
 * - a memory ring buffer
 *     data stored in the buffer will be sent to another module (usually using source API, but it
 *     does not matter in fact).
 *
 *  The main advantage of using sink API instead of just taking pointers to the buffers is that
 *  the buffer may be prepared at the moment the data producer is requesting it. i.e.
 *   - cache may be written back/invalidated if necessary
 *   - data may be moved to make linear space
 *   - part of the buffer may be locked to prevent reading
 *   etc.etc. it depends on implementation of the data sink
 *
 * NOTE: the module should get a complete portion of space it needs for processing, fill it
 *       than release. The reason is - the depending on the implementation, the calls may be
 *       expensive - may involve some data moving in memory, cache writebacks, etc.
 *
 */

/* forward def */
struct sof_sink;
struct sof_audio_stream_params;
struct sof_ipc_stream_params;
struct processing_module;

/**
 * Generic probe hook attached to any sof_sink endpoint (buffers or provider modules).
 *
 * When attached, on_commit() is invoked on every non-empty commit with the
 * circular buffer span written by the producer, enabling extraction or
 * injection probes without depending on comp_buffer internals.
 */
struct sof_sink_probe {
	void (*on_commit)(struct sof_sink *sink, void *arg,
			  void *data_ptr, void *buffer_start,
			  size_t buffer_size, size_t commit_size);
	void (*on_free)(void *arg);
	void *arg;
	void *pending_data_ptr;
	void *pending_buffer_start;
	size_t pending_buffer_size;
};

/**
 * this is a definition of internals of sink API
 *
 * The clients of stream API should use access functions provided below!
 *
 */

struct sink_ops {
	/**
	 * see comment of sink_get_free_size()
	 */
	size_t (*get_free_size)(struct sof_sink *sink);

	/**
	 * see comment of sink_get_buffer()
	 */
	int (*get_buffer)(struct sof_sink *sink, size_t req_size,
			  void **data_ptr, void **buffer_start, size_t *buffer_size);

	/**
	 * see comment of sink_commit_buffer()
	 */
	int (*commit_buffer)(struct sof_sink *sink, size_t commit_size);

	/**
	 * get latest feeding time for this sink, result is a number of microseconds since "NOW"
	 * where "now" means a start of last LL cycle, as described in zephyr_dp_schedule.c
	 */
	uint32_t (*get_lft)(struct sof_sink *sink);

	/**
	 * OPTIONAL: get the state of the component consuming data from this sink
	 *
	 * see comment of sink_get_comp_state()
	 */
	int (*get_state)(struct sof_sink *sink);

	/**
	 * OPTIONAL: Notification to the sink implementation about changes in audio format
	 *
	 * Once any of *audio_stream_params elements changes, the implementation of
	 * sink may need to perform some extra operations.
	 * This callback will be called immediately after any change
	 *
	 * @retval 0 if success, negative if new parameters are not supported
	 */
	int (*on_audio_format_set)(struct sof_sink *sink);

	/**
	 * OPTIONAL
	 * see sink_set_params comments
	 */
	int (*audio_set_ipc_params)(struct sof_sink *sink,
				    struct sof_ipc_stream_params *params, bool force_update);

	/**
	 * OPTIONAL
	 * see comment for sink_set_alignment_constants
	 */
	int (*set_alignment_constants)(struct sof_sink *sink,
				       const uint32_t byte_align,
				       const uint32_t frame_align_req);

	/**
	 * OPTIONAL
	 * see comment for sink_set_size
	 */
	int (*set_size)(struct sof_sink *sink, size_t size);

	/**
	 * OPTIONAL
	 * events called when a module is starting / finishing using of the API
	 * on the core that the module and API will executed on
	 */
	int (*on_bind)(struct sof_sink *sink, struct processing_module *module);
	int (*on_unbind)(struct sof_sink *sink);
};

/** internals of sink API. NOT TO BE MODIFIED OUTSIDE OF sink_api.c */
struct sof_sink {
	const struct sink_ops *ops;	  /** operations interface */
	size_t requested_write_frag_size; /** keeps number of bytes requested by get_buffer() */
	size_t num_of_bytes_processed;	  /** processed bytes counter */
	size_t min_free_space;		  /** minimum buffer space required by the module using sink
					    *  it is module's OBS as declared in module bind IPC
					    */
	struct processing_module *bound_module; /* a pointer module that is using sink API */
	struct sof_audio_stream_params *audio_stream_params; /** pointer to audio params */
	struct sof_sink_probe *probe;	  /** optional generic probe hook (NULL when unused) */
};

/**
 *
 * Public functions
 *
 */

/**
 * Retrieves size of free space available in sink (in bytes)
 * return number of free bytes in buffer available to immediate filling
 */
static inline size_t sink_get_free_size(struct sof_sink *sink)
{
	return sink->ops->get_free_size(sink);
}

/**
 * Retrieves number of free frames in sink aligned to the alignment constants
 * set by sink_set_alignment_constants().
 * @return Number of aligned free frames.
 */
static inline size_t sink_get_free_frames_aligned(struct sof_sink *sink)
{
	return (sink_get_free_size(sink) >> sink->audio_stream_params->align_shift_idx) *
		sink->audio_stream_params->align_frame_cnt;
}

static inline enum sof_ipc_frame sink_get_frm_fmt(struct sof_sink *sink)
{
	return sink->audio_stream_params->frame_fmt;
}

static inline uint32_t sink_get_channels(struct sof_sink *sink)
{
	return sink->audio_stream_params->channels;
}

/** get size of a single audio frame (in bytes) */
size_t sink_get_frame_bytes(struct sof_sink *sink);

/**
 * Retrieves size of free space available in sink (in frames)
 * return number of free frames in buffer available to immediate filling
 */
size_t sink_get_free_frames(struct sof_sink *sink);

/**
 * Get a circular buffer to operate on (to write).
 *
 * Retrieves a fragment of circular data to be used by the caller
 * After calling get_buffer, the space for data is guaranteed to be available
 * for exclusive use on the caller core through provided pointer
 * if the provided pointers are cached, it is guaranteed that the caller may safely use it without
 * any additional cache operations
 * The caller MUST take care of data circularity based on provided pointers
 *
 * @param sink a handler to sink
 * @param [in] req_size requested size of space
 * @param [out] data_ptr a pointer to the space will be provided there
 * @param [out] buffer_start pointer to circular buffer start
 * @param [out] buffer_size size of circular buffer
 *
 * @retval -ENODATA if req_size is bigger than free space
 *
 */
int sink_get_buffer(struct sof_sink *sink, size_t req_size, void **data_ptr, void **buffer_start,
		    size_t *buffer_size);

/**
 * Get a circular buffer to operate on (to write).
 *
 * Same as sink_get_buffer() except that the size of circular buffer is returned as
 * 16 bit samples count. The returned samples count simplifies pointer arithmetic in a
 * samples process function. The data pointers are int16_t type.
 *
 * @param sink a handler to sink
 * @param [in] req_size requested size of space
 * @param [out] data_ptr a pointer to the space will be provided there
 * @param [out] buffer_start pointer to circular buffer start
 * @param [out] buffer_samples number of s16 samples total in circular buffer
 *
 * @retval -ENODATA if req_size is bigger than free space
 *
 */
int sink_get_buffer_s16(struct sof_sink *sink, size_t req_size, int16_t **data_ptr,
			int16_t **buffer_start, size_t *buffer_samples);

/**
 * Get a circular buffer to operate on (to write).
 *
 * Same as sink_get_buffer() except that the size of circular buffer is returned as
 * 32 bit samples count. The returned samples count simplifies pointer arithmetic in a
 * samples process function. The data pointers are int32_t type.
 *
 * @param sink a handler to sink
 * @param [in] req_size requested size of space
 * @param [out] data_ptr a pointer to the space will be provided there
 * @param [out] buffer_start pointer to circular buffer start
 * @param [out] buffer_samples number of s32 samples total in circular buffer
 *
 * @retval -ENODATA if req_size is bigger than free space
 *
 */
int sink_get_buffer_s32(struct sof_sink *sink, size_t req_size, int32_t **data_ptr,
			int32_t **buffer_start, size_t *buffer_samples);

/**
 * Commits that the buffer previously obtained by get_buffer is filled with data
 * and ready to be used
 *
 * @param sink a handler to sink
 * @param commit_size amount of data that the caller declares as valid
 *	  if commit_size is bigger than the amount of data obtained before by get_buffer(), only
 *	  the amount obtained before will be committed. That means - if somebody obtained a buffer,
 *	  filled it with data and wants to commit it in whole, it may simple call
 *	  commit_buffer with commit_size==MAXINT
 * @return proper error code (0  on success)
 */
int sink_commit_buffer(struct sof_sink *sink, size_t commit_size);

/** set of functions for retrieve audio parameters */
int sink_set_frm_fmt(struct sof_sink *sink, enum sof_ipc_frame frame_fmt);

static inline enum sof_ipc_frame sink_get_valid_fmt(struct sof_sink *sink)
{
	return sink->audio_stream_params->valid_sample_fmt;
}

static inline uint32_t sink_get_rate(struct sof_sink *sink)
{
	return sink->audio_stream_params->rate;
}

static inline uint32_t sink_get_buffer_fmt(struct sof_sink *sink)
{
	return sink->audio_stream_params->buffer_fmt;
}

/**
 * initial set of audio parameters, provided in sof_ipc_stream_params
 *
 * @param sink a handler to sink
 * @param params the set of parameters
 * @param force_update tells the implementation that the params should override actual settings
 * @return 0 if success
 */
int sink_set_params(struct sof_sink *sink, struct sof_ipc_stream_params *params, bool force_update);

/**
 * Set frame_align_shift and frame_align of stream according to byte_align and
 * frame_align_req alignment requirement. Once the channel number,frame size
 * are determined, the frame_align and frame_align_shift are determined too.
 * these two feature will be used in audio_stream_get_avail_frames_aligned
 * to calculate the available frames. it should be called in component prepare
 * or param functions only once before stream copy. if someone forgets to call
 * this first, there would be unexampled error such as nothing is copied at all.
 *
 * @param sink a handler to sink
 * @param byte_align Processing byte alignment requirement.
 * @param frame_align_req Processing frames alignment requirement.
 *
 * @return 0 if success
 */
int sink_set_alignment_constants(struct sof_sink *sink,
				 const uint32_t byte_align,
				 const uint32_t frame_align_req);

/**
 * Resize the buffer backing the sink.
 *
 * @param sink a handler to sink
 * @param size requested buffer size in bytes
 * @return 0 on success, -ENOSYS if the sink implementation does not support resizing
 */
int sink_set_size(struct sof_sink *sink, size_t size);

int sink_set_valid_fmt(struct sof_sink *sink, enum sof_ipc_frame valid_sample_fmt);
int sink_set_rate(struct sof_sink *sink, unsigned int rate);
int sink_set_channels(struct sof_sink *sink, unsigned int channels);
int sink_set_buffer_fmt(struct sof_sink *sink, uint32_t buffer_fmt);
int sink_set_overrun(struct sof_sink *sink, bool overrun_permitted);
int sink_set_params(struct sof_sink *sink, struct sof_ipc_stream_params *params, bool force_update);

static inline size_t sink_get_min_free_space(struct sof_sink *sink)
{
	return sink->min_free_space;
}

static inline uint32_t sink_get_id(struct sof_sink *sink)
{
	return sink->audio_stream_params->id;
}

static inline uint32_t sink_get_pipeline_id(struct sof_sink *sink)
{
	return sink->audio_stream_params->pipeline_id;
}

static inline enum sof_audio_buffer_state sink_get_state(const struct sof_sink *sink)
{
	return sink->audio_stream_params->state;
}

/**
 * @brief get the state of the component consuming data from this sink
 *
 * This allows a data producer to query the state of its downstream consumer
 * without reaching into the underlying buffer implementation.
 *
 * @param sink a sink to be checked
 *
 * @return state of the consuming component, or COMP_STATE_NOT_EXIST (0) if there
 *         is no connected consumer or the sink implementation does not track it
 */
static inline int sink_get_comp_state(struct sof_sink *sink)
{
	if (!sink->ops->get_state)
		return 0; /* COMP_STATE_NOT_EXIST */

	return sink->ops->get_state(sink);
}

/**
 * @brief hook to be called when a module connects to the API
 *
 * NOTE! it MUST be called at core that a module is bound to
 */
static inline int sink_bind(struct sof_sink *sink, struct processing_module *module)
{
	int ret = 0;

	if (sink->bound_module)
		return -EBUSY;

	if (sink->ops->on_bind)
		ret = sink->ops->on_bind(sink, module);

	if (!ret)
		sink->bound_module = module;

	return ret;
}

/**
 * @brief hook to be called when a module disconnects from the API
 *
 * NOTE! it MUST be called at core that a module is bound to
 */
static inline int sink_unbind(struct sof_sink *sink)
{
	int ret = 0;

	if (!sink->bound_module)
		return -EINVAL;

	if (sink->ops->on_unbind)
		ret = sink->ops->on_unbind(sink);

	if (!ret)
		sink->bound_module = NULL;

	return ret;
}

static inline struct processing_module *sink_get_bound_module(struct sof_sink *sink)
{
	return sink->bound_module;
}

/**
 * @brief Attach a generic probe hook to a sink endpoint.
 *
 * @param sink Target sink endpoint.
 * @param probe Probe descriptor (must remain valid until detached or freed).
 * @return 0 on success, -EBUSY if a probe is already attached, -EINVAL on NULL args.
 */
static inline int sink_attach_probe(struct sof_sink *sink, struct sof_sink_probe *probe)
{
	if (!sink || !probe)
		return -EINVAL;

	if (sink->probe)
		return -EBUSY;

	probe->pending_data_ptr = NULL;
	probe->pending_buffer_start = NULL;
	probe->pending_buffer_size = 0;
	sink->probe = probe;
	return 0;
}

/**
 * @brief Detach any generic probe hook from a sink endpoint.
 *
 * @param sink Target sink endpoint.
 */
static inline void sink_detach_probe(struct sof_sink *sink)
{
	if (sink)
		sink->probe = NULL;
}

static inline uint32_t sink_get_last_feeding_time(struct sof_sink *sink)
{
	return sink->ops->get_lft(sink);
}

#endif /* __MODULE_AUDIO_SINK_API_H__ */
