// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>

#include <sof/common.h>
#include <sof/lib/string.h>

#include <stddef.h>
#include <stdint.h>

int memcpy_s(void *dest, size_t dest_size,
	     const void *src, size_t count)
{
	return arch_memcpy_s(dest, dest_size, src, count);
}

int memset_s(void *dest, size_t dest_size, int data, size_t count)
{
	return arch_memset_s(dest, dest_size, data, count);
}

#if !__XCC__ || !XCHAL_HAVE_HIFI3
void *__vec_memcpy(void *dst, const void *src, size_t len)
{
	return memcpy(dst, src, len);
}

void *__vec_memset(void *dest, int data, size_t src_size)
{
	return memset(dest, data, src_size);
}
#endif
