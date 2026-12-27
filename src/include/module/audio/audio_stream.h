/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2020 - 2023 Intel Corporation. All rights reserved.
 *
 * Author: Karol Trzcinski <karolx.trzcinski@linux.intel.com>
 *	   Adrian Warecki <adrian.warecki@intel.com>
 */

/**
 * @file module/audio/audio_stream.h
 * @brief Circular audio buffer calculation and wrap utilities for processing modules.
 * @ingroup module_api
 */

#ifndef __MODULE_AUDIO_AUDIO_STREAM_H__
#define __MODULE_AUDIO_AUDIO_STREAM_H__

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/sys/__assert.h>
#include "../ipc/stream.h"

/** \addtogroup module_api
 *  @{
 */

/**
 * @enum sof_audio_buffer_state
 * @brief Define states of an audio stream buffer connecting two components.
 *
 * This enum represents the lifecycle of an audio stream, including its
 * initialization, readiness, and end-of-stream handling. It is used to
 * track and manage the state transitions of the stream during audio processing.
 */
enum sof_audio_buffer_state {
	AUDIOBUF_STATE_INITIAL,			/* Initial state, hw params not configured. */
	AUDIOBUF_STATE_READY,			/* Stream ready, hw params configured */
	AUDIOBUF_STATE_END_OF_STREAM,		/* Detected End Of Stream */
	AUDIOBUF_STATE_END_OF_STREAM_FLUSH,	/* Detected End Of Stream, generating silence
						 * to flush buffers in dp modules.
						 */
};

/**
 * set of parameters describing audio stream
 * this structure is shared between audio_stream.h and sink/source interface
 * TODO: compressed formats
 */
struct sof_audio_stream_params {
	uint32_t id;
	uint32_t pipeline_id;
	enum sof_ipc_frame frame_fmt;	/**< Sample data format */
	enum sof_ipc_frame valid_sample_fmt;

	uint32_t rate;		/**< Number of data frames per second [Hz] */
	uint16_t channels;	/**< Number of samples in each frame */

	/**
	 * align_frame_cnt indicates minimum number of frames that satisfies both byte
	 * align and frame align requirements. E.g: Consider an algorithm that processes
	 * in blocks of 3 frames configured to process 16-bit stereo using xtensa HiFi3
	 * SIMD. Therefore with 16-bit stereo we have a frame size of 4 bytes, and
	 * SIMD intrinsic requirement of 8 bytes(2 frames) for HiFi3 and an algorithim
	 * requirement of 3 frames. Hence the common processing block size has to align
	 * with frame(1), intrinsic(2) and algorithm (3) giving us an optimum processing
	 * block size of 6 frames.
	 */
	uint16_t align_frame_cnt;

	/**
	 * the free/available bytes of sink/source right shift align_shift_idx, the result
	 * multiplied by align_frame_cnt is the frame count free/available that can meet
	 * the align requirement.
	 */
	uint16_t align_shift_idx;

	bool overrun_permitted; /**< indicates whether overrun is permitted */
	bool underrun_permitted; /**< indicates whether underrun is permitted */

	uint32_t buffer_fmt; /**< enum sof_ipc_buffer_format */

	uint16_t chmap[SOF_IPC_MAX_CHANNELS];	/**< channel map - SOF_CHMAP_ */

	enum sof_audio_buffer_state state;	/**< audio stream state */
};

/**
 * @brief Number of whole frames available before a circular buffer wraps.
 *
 * Computes (end - began) / channels expressed in frames. The pointer distance
 * is evaluated in bytes so the helper works for any sample width.
 *
 * @param began current position in the circular buffer
 * @param end one past the last sample of the circular buffer
 * @param sample_bytes size of a single sample in bytes (2 for s16, 4 for s32)
 * @param channels number of channels, i.e. samples per frame
 * @return number of frames that can be processed without wrapping
 */
static inline size_t circ_buf_frames_without_wrap(const void *began, const void *end,
						  size_t sample_bytes, size_t channels)
{
 	__ASSERT_NO_MSG(sample_bytes > 0);
 	__ASSERT_NO_MSG(channels > 0);
 	__ASSERT_NO_MSG((const char *)end >= (const char *)began);

	return ((const char *)end - (const char *)began) / sample_bytes / channels;
}

/**
 * @brief Read-only view of source data in a circular buffer.
 *
 * Describes a contiguous fragment of a circular buffer obtained from the source
 * API together with the buffer boundaries needed for wrap handling. All pointers
 * are const because the source data must not be modified.
 */
struct cir_buf_source {
	const void *buf_start;	/**< Start address of the circular buffer. */
	const void *buf_end;	/**< End address of the circular buffer. */
	const void *ptr;	/**< Current read pointer within the buffer. */
};

/**
 * @brief Writable view of sink data in a circular buffer.
 *
 * Describes a contiguous fragment of a circular buffer obtained from the sink
 * API together with the buffer boundaries needed for wrap handling.
 */
struct cir_buf_sink {
	void *buf_start;	/**< Start address of the circular buffer. */
	void *buf_end;		/**< End address of the circular buffer. */
	void *ptr;		/**< Current write pointer within the buffer. */
};

/**
 * @brief Calculates numbers of s16 samples to buffer wrap.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_start Start address of circular buffer.
 * @param buf_samples Total size of circular buffer in samples.
 * @return Number of samples to buffer wrap.
 */
static inline size_t cir_buf_samples_to_wrap_s16(const int16_t *ptr, const int16_t *buf_start,
						 size_t buf_samples)
{
	const int16_t *const buf_end = buf_start + buf_samples;

	__ASSERT_NO_MSG(buf_end >= ptr);

	return buf_end - ptr;
}

/**
 * @brief Calculates numbers of s32 samples to buffer wrap.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_start Start address of circular buffer.
 * @param buf_samples Total size of circular buffer in samples.
 * @return Number of samples to buffer wrap.
 */
static inline size_t cir_buf_samples_to_wrap_s32(const int32_t *ptr, const int32_t *buf_start,
						 size_t buf_samples)
{
	const int32_t *const buf_end = buf_start + buf_samples;

	__ASSERT_NO_MSG(buf_end >= ptr);

	return buf_end - ptr;
}

/**
 * @brief Calculates numbers of s16 samples to buffer wrap when reading a circular
 *	  buffer forward from current pointer towards the buffer end.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_end End address of circular buffer.
 * @return Number of s16 samples between the pointer and the buffer end.
 */
static inline size_t cir_buf_samples_without_wrap_s16(const void *ptr, const void *buf_end)
{
	size_t to_end = (const int16_t *)buf_end - (const int16_t *)ptr;

	__ASSERT_NO_MSG((uintptr_t)buf_end >= (uintptr_t)ptr);
	return to_end;
}

/**
 * @brief Calculates numbers of s32 samples to buffer wrap when reading a circular
 *	  buffer forward from current pointer towards the buffer end.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_end End address of circular buffer.
 * @return Number of s32 samples between the pointer and the buffer end.
 */
static inline size_t cir_buf_samples_without_wrap_s32(const void *ptr, const void *buf_end)
{
	size_t to_end = (const int32_t *)buf_end - (const int32_t *)ptr;

	__ASSERT_NO_MSG((uintptr_t)buf_end >= (uintptr_t)ptr);
	return to_end;
}

/**
 * @brief Calculates number of bytes to buffer wrap when reading a circular
 *	  buffer forward from current pointer towards the buffer end.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_end End address of circular buffer.
 * @return Number of bytes between the pointer and the buffer end.
 */
static inline size_t cir_buf_bytes_without_wrap(const void *ptr, const void *buf_end)
{
	__ASSERT_NO_MSG((uintptr_t)buf_end >= (uintptr_t)ptr);
	return (uintptr_t)buf_end - (uintptr_t)ptr;
}

/**
 * Verifies the pointer and performs rollover when reaching the end of the circular buffer.
 * @param ptr Read pointer that may have moved past the buffer end.
 * @param buf_addr Start address of the circular buffer.
 * @param buf_end End address of the circular buffer.
 * @return Pointer, adjusted if necessary.
 */
static inline void *cir_buf_wrap(const void *ptr, const void *buf_addr, const void *buf_end)
{
	if (ptr >= buf_end)
		ptr = (const char *)buf_addr +
			((const char *)ptr - (const char *)buf_end);

	__ASSERT_NO_MSG((uintptr_t)ptr <= (uintptr_t)buf_end);

	return (void *)ptr;
}

/**
 * Verifies a read pointer and performs rollover when reaching the end of the circular buffer.
 * @param ptr Read pointer that may have moved past the buffer end.
 * @param buf_addr Start address of the circular buffer.
 * @param buf_end End address of the circular buffer.
 * @return Pointer, adjusted if necessary.
 */
static inline const void *source_cir_buf_wrap(const void *ptr, const void *buf_addr,
					      const void *buf_end)
{
	if (ptr >= buf_end)
		ptr = (const char *)buf_addr +
			((const char *)ptr - (const char *)buf_end);

	__ASSERT_NO_MSG((uintptr_t)ptr <= (uintptr_t)buf_end);

	return ptr;
}

/**
 * @brief Calculates number of bytes to buffer wrap when reading a circular
 *	  buffer backwards from current pointer towards the buffer start.
 * @param ptr Read or write pointer of circular buffer.
 * @param buf_start Start address of circular buffer.
 * @return Number of bytes between the buffer start and the pointer.
 */
static inline size_t cir_buf_bytes_without_wrap_rewind(const void *ptr, const void *buf_start)
{
	__ASSERT_NO_MSG((uintptr_t)ptr >= (uintptr_t)buf_start);

	return (uintptr_t)ptr - (uintptr_t)buf_start;
}

/**
 * @brief Verifies the pointer and performs rollover when reading a read-only circular
 *	  buffer backwards past its start address.
 * @param ptr Pointer that may have moved below the buffer start.
 * @param buf_start Start address of the circular buffer.
 * @param buf_end End address of the circular buffer.
 * @return Pointer, wrapped to the end of the buffer if necessary.
 */
static inline const void *source_cir_buf_rewind_wrap(const void *ptr, const void *buf_start,
						     const void *buf_end)
{
	if (ptr < buf_start)
		ptr = (const char *)buf_end - ((const char *)buf_start - (const char *)ptr);

	__ASSERT_NO_MSG((uintptr_t)ptr >= (uintptr_t)buf_start);

	return ptr;
}

/** @}*/

#endif /* __MODULE_AUDIO_AUDIO_STREAM_H__ */
