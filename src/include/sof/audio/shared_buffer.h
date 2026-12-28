/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 */

/**
 * @file sof/audio/shared_buffer.h
 * @brief Pipeline 2.0 D$-hot ping-pong shared buffer and retention buffer APIs.
 * @ingroup audio_buffer_api
 */

#ifndef __SOF_AUDIO_SHARED_BUFFER_H__
#define __SOF_AUDIO_SHARED_BUFFER_H__

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>

/** \addtogroup audio_buffer_api
 *  @{
 */

#define SHARED_BUFFER_NUM_SLOTS 2

struct comp_buffer;

/**
 * \brief Pipeline-owned ping-pong memory pool shared across same-core LL→LL edges.
 *
 * Allocates two cache-line-aligned linear slots (Slot 0 and Slot 1) sized
 * ALIGN_UP(slot_size, PLATFORM_DCACHE_ALIGN) each, so sequential LL stages
 * alternate Slot 0 → Slot 1 → Slot 0 → Slot 1 and stay hot in L1 D$.
 */
struct shared_buffer_pool {
	struct mod_alloc_ctx *alloc;		/**< Allocation context (or NULL for sys heap) */
	uint8_t *base;				/**< Contiguous backing allocation */
	uint8_t *slots[SHARED_BUFFER_NUM_SLOTS];/**< Cache-line-aligned Slot 0 and Slot 1 */
	struct comp_buffer *slot_owner[SHARED_BUFFER_NUM_SLOTS]; /**< Live buffer owning slot */
	size_t slot_size;			/**< Usable capacity per slot in bytes */
	size_t slot_stride;			/**< DCACHE-aligned stride between slots */
	uint32_t next_slot_idx;			/**< Alternating slot cursor (0/1) for chain bind */
	uint8_t slot_users[SHARED_BUFFER_NUM_SLOTS]; /**< Edges attached to each slot */
	uint32_t slot_conflict_count;		/**< Count of prevented partial-drain slot clashes */
};

/**
 * \brief Shared linear buffer (with optional tail-retention clipboard).
 */
struct shared_buffer {
	struct sof_audio_buffer audio_buffer;		/**< Base audio buffer class */
	struct sof_audio_stream_params stream_params;	/**< Runtime audio stream parameters */
	struct shared_buffer_pool *pool;		/**< Owning ping-pong pool */
	uint8_t slot_idx;				/**< Assigned ping-pong slot (0 or 1) */
	size_t avail;					/**< Live unread bytes in slot */
	size_t read_pos;				/**< Current consumer read offset in slot */

	/* Optional retention clipboard (BUFFER_TYPE_SHARED_BUFFER_RETENTION) */
	uint8_t *clipboard;				/**< Per-edge retained tail bytes (or NULL) */
	size_t retention_max;				/**< Maximum retained bytes supported */
	size_t retained;				/**< Currently stashed bytes in clipboard */
};

/**
 * \brief Create a pipeline-owned ping-pong shared buffer pool.
 * \param[in] alloc Optional module allocation context (NULL uses system user heap).
 * \param[in] slot_size Minimum usable size of each ping-pong slot in bytes.
 * \return Pointer to new shared_buffer_pool, or NULL on allocation failure.
 */
struct shared_buffer_pool *shared_buffer_pool_create(struct mod_alloc_ctx *alloc,
						     size_t slot_size);

/**
 * \brief Grow a shared buffer pool's slot size before streaming starts.
 * \param[in,out] pool Pool to resize.
 * \param[in] new_slot_size New minimum usable size per slot in bytes.
 * \return 0 on success, negative error code on failure.
 */
int shared_buffer_pool_resize(struct shared_buffer_pool *pool, size_t new_slot_size);

/**
 * \brief Free a shared buffer pool and its backing memory.
 * \param[in,out] pool Pool to free (NULL safe).
 */
void shared_buffer_pool_free(struct shared_buffer_pool *pool);

/**
 * \brief Return the pointer to a ping-pong slot in the pool.
 */
static inline uint8_t *shared_buffer_pool_slot(const struct shared_buffer_pool *pool,
					       uint8_t slot_idx)
{
	return pool->slots[slot_idx & 1U];
}

/**
 * \brief Check whether more than one edge is attached to a ping-pong slot of the pool.
 */
static inline bool shared_buffer_pool_slot_is_shared(const struct shared_buffer_pool *pool,
						     uint8_t slot_idx)
{
	return pool->slot_users[slot_idx & 1U] > 1;
}

/**
 * \brief Create a shared_buffer (or shared_buffer_retention when retention_max > 0).
 * \param[in] alloc Optional allocation context.
 * \param[in] pool Owning pipeline ping-pong pool.
 * \param[in] slot_idx Ping-pong slot index (0 or 1).
 * \param[in] min_available Consumer IBS in bytes.
 * \param[in] min_free_space Producer OBS in bytes.
 * \param[in] retention_max Max bytes retained between LL cycles (0 for pure shared_buffer).
 * \param[in] id Buffer identifier.
 * \return Pointer to newly allocated shared_buffer, or NULL on failure.
 */
struct shared_buffer *shared_buffer_create(struct mod_alloc_ctx *alloc,
					   struct shared_buffer_pool *pool,
					   uint8_t slot_idx,
					   size_t min_available,
					   size_t min_free_space,
					   size_t retention_max,
					   uint32_t id);

/** @}*/

#endif /* __SOF_AUDIO_SHARED_BUFFER_H__ */
