// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2023 Intel Corporation. All rights reserved.
//

#include <sof/audio/sink_source_utils.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/common.h>
#include <zephyr/sys/__assert.h>
#include <sof/lib/string.h>
#include <zephyr/llext/symbol.h>
#include <sof/math/numbers.h>
#include <limits.h>

int release_source_and_commit_sink(struct sof_source *source, size_t free_size,
	struct sof_sink *sink, size_t commit_size)
{
	int src_ret;
	int sink_ret;

	src_ret = source_release_data(source, free_size);
	sink_ret = sink_commit_buffer(sink, (src_ret ? 0 : commit_size));

	return src_ret ? src_ret : sink_ret;
}
EXPORT_SYMBOL(release_source_and_commit_sink);

int source_to_sink_copy(struct sof_source *source,
			struct sof_sink *sink, bool free, size_t size)
{
	uint8_t const *src_ptr;
	uint8_t const *src_begin;
	uint8_t const *src_end;
	uint8_t *dst_ptr;
	uint8_t *dst_begin;
	uint8_t *dst_end;
	size_t src_size, dst_size;
	int ret;

	if (!size)
		return 0;
	if (size > source_get_data_available(source))
		return -EFBIG;
	if (size > sink_get_free_size(sink))
		return -ENOSPC;

	ret = source_get_data(source, size,
			      (void const **)&src_ptr,
			      (void const **)&src_begin,
			      &src_size);
	if (ret)
		return ret;

	ret = sink_get_buffer(sink, size,
			      (void **)&dst_ptr,
			      (void **)&dst_begin,
			      &dst_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	src_end = src_begin + src_size;
	dst_end = dst_begin + dst_size;
	while (size) {
		uint32_t src_to_buf_overlap = (uintptr_t)src_end - (uintptr_t)src_ptr;
		uint32_t dst_to_buf_overlap = (uintptr_t)dst_end - (uintptr_t)dst_ptr;
		uint32_t to_copy = MIN(src_to_buf_overlap, dst_to_buf_overlap);

		to_copy = MIN(to_copy, size);
		ret = memcpy_s(dst_ptr, dst_to_buf_overlap, src_ptr, to_copy);
		__ASSERT_NO_MSG(!ret);

		size -= to_copy;
		src_ptr += to_copy;
		dst_ptr += to_copy;
		if (to_copy == src_to_buf_overlap)
			src_ptr = src_begin;
		if (to_copy == dst_to_buf_overlap)
			dst_ptr = dst_begin;
	}

	source_release_data(source, free ? INT_MAX : 0);
	sink_commit_buffer(sink, INT_MAX);
	return 0;
}
EXPORT_SYMBOL(source_to_sink_copy);

int sink_fill_with_silence(struct sof_sink *sink, size_t size)
{
	uint8_t *dst_ptr;
	uint8_t *dst_begin;
	uint8_t *dst_end;
	size_t dst_size;
	int ret;

	if (!size)
		return 0;
	if (size > sink_get_free_size(sink))
		return -ENOSPC;

	ret = sink_get_buffer(sink, size, (void **)&dst_ptr, (void **)&dst_begin, &dst_size);
	if (ret)
		return ret;

	dst_end = dst_begin + dst_size;
	while (size) {
		uint32_t dst_to_buf_overlap = (uintptr_t)dst_end - (uintptr_t)dst_ptr;
		uint32_t to_fill = MIN(dst_to_buf_overlap, size);

		ret = memset_s(dst_ptr, dst_to_buf_overlap, 0, to_fill);
		__ASSERT_NO_MSG(!ret);

		size -= to_fill;
		dst_ptr += to_fill;
		if (to_fill == dst_to_buf_overlap)
			dst_ptr = dst_begin;
	}

	sink_commit_buffer(sink, INT_MAX);
	return 0;
}
EXPORT_SYMBOL(sink_fill_with_silence);

int source_drop_data(struct sof_source *source, size_t size)
{
	uint8_t const *src_ptr;
	uint8_t const *src_begin;
	size_t src_size;
	int ret;

	if (!size)
		return 0;
	if (size > source_get_data_available(source))
		return -EFBIG;

	ret = source_get_data(source, size,
			      (void const **)&src_ptr,
			      (void const **)&src_begin,
			      &src_size);
	if (ret)
		return ret;

	source_release_data(source, INT_MAX);
	return 0;
}
EXPORT_SYMBOL(source_drop_data);
