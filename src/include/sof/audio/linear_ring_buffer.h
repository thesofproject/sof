/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 */

/**
 * @file sof/audio/linear_ring_buffer.h
 * @brief Pipeline 2.0 cross-core linearization ring buffer API.
 * @ingroup audio_buffer_api
 */

#ifndef __SOF_AUDIO_LINEAR_RING_BUFFER_H__
#define __SOF_AUDIO_LINEAR_RING_BUFFER_H__

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>

/** \addtogroup audio_buffer_api
 *  @{
 */

/**
 * \brief Cross-core ring buffer wrapper enforcing linear spans on producer and/or consumer.
 *
 * Wraps an underlying circular sof_audio_buffer (typically a lockless cross-core
 * ring_buffer) and asymmetrically linearizes only the side(s) that require
 * contiguous spans. Non-wrapping accesses are zero-copy.
 */
struct linear_ring_buffer {
	struct sof_audio_buffer audio_buffer;	/**< Base audio buffer class */
	struct sof_audio_buffer *backing;	/**< Underlying circular buffer (owned) */

	bool linear_in;				/**< Enforce linear span on sink (producer) */
	bool linear_out;			/**< Enforce linear span on source (consumer) */

	/* Producer-side linearization scratch (allocated only if linear_in) */
	uint8_t *in_scratch;
	size_t in_scratch_size;
	bool in_wrapped;
	uint8_t *in_wrap_data_ptr;
	uint8_t *in_wrap_buf_start;
	size_t in_wrap_buf_size;

	/* Consumer-side linearization scratch (allocated only if linear_out) */
	uint8_t *out_scratch;
	size_t out_scratch_size;
};

/**
 * \brief Create a linear_ring_buffer wrapping an existing circular sof_audio_buffer.
 *
 * Takes ownership of @p backing (freed when this buffer is freed via audio_buffer_free()).
 *
 * \param[in] alloc Optional allocation context (NULL uses system user heap).
 * \param[in] backing Underlying circular sof_audio_buffer (e.g. ring_buffer).
 * \param[in] linear_in True if producer requires linear write spans.
 * \param[in] linear_out True if consumer requires linear read spans.
 * \param[in] max_in_chunk Maximum producer request size in bytes (used if linear_in).
 * \param[in] max_out_chunk Maximum consumer request size in bytes (used if linear_out).
 * \return Pointer to newly allocated linear_ring_buffer, or NULL on failure.
 */
struct linear_ring_buffer *linear_ring_buffer_create(struct mod_alloc_ctx *alloc,
						     struct sof_audio_buffer *backing,
						     bool linear_in,
						     bool linear_out,
						     size_t max_in_chunk,
						     size_t max_out_chunk);

/** @}*/

#endif /* __SOF_AUDIO_LINEAR_RING_BUFFER_H__ */
