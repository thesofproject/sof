/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __SOF_LIB_DMA_MEMCPY_H__
#define __SOF_LIB_DMA_MEMCPY_H__

#include <stddef.h>
#include <string.h>

/**
 * @brief Copy memory, using a memory to memory DMA when it is worth it.
 *
 * The part of the copy the DMA can do is done by the DMA, the rest and any
 * copy the DMA cannot do, is too short to gain from the DMA, or fails is done
 * with memcpy(). Copies from user threads always use memcpy(). The data cache is
 * maintained for both buffers, so cached addresses can be used. The buffers
 * must not overlap. Blocks the calling thread until the copy is complete.
 *
 * @param dst destination
 * @param src source
 * @param size number of bytes to copy
 */
#ifdef CONFIG_SOF_DMA_MEMCPY
void dma_memcpy(void *dst, const void *src, size_t size);
#else
static inline void dma_memcpy(void *dst, const void *src, size_t size)
{
	memcpy(dst, src, size);
}
#endif

#endif /* __SOF_LIB_DMA_MEMCPY_H__ */
