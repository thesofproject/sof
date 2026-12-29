// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/audio/buffer.h>
#if CONFIG_PIPELINE_2_0
#include <sof/audio/shared_buffer.h>
#endif
#include <sof/audio/component_ext.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/ipc/msg.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/lib/cold.h>
#include <sof/lib/vregion.h>
#include <zephyr/llext/symbol.h>
#include <rtos/alloc.h>
#include <sof/lib/uuid.h>
#include <sof/compiler_attributes.h>
#include <zephyr/sys/dlist.h>
#include <sof/lib/mailbox.h>
#include <zephyr/spinlock.h>
#include <rtos/string.h>
#include <ipc/header.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <ipc4/module.h>
#include <ipc4/pipeline.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(pipe, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(pipe);

/* unused with Zephyr, generates no output */

/* number of pipeline stream metadata objects we export in mailbox */
#define PPL_POSN_OFFSETS \
	(MAILBOX_STREAM_SIZE / sizeof(struct sof_ipc_stream_posn))

/* lookup table to determine busy/free pipeline metadata objects */
struct pipeline_posn {
	bool posn_offset[PPL_POSN_OFFSETS];	/**< available offsets */
#ifndef CONFIG_SOF_USERSPACE_LL
	struct k_spinlock lock;			/**< lock mechanism */
#endif
};
/* the pipeline position lookup table */
static APP_SYSUSER_BSS struct pipeline_posn pipeline_posn_shared;

#ifdef CONFIG_SOF_USERSPACE_LL
/* Mutex pointer in user-accessible partition so user-space threads
 * can read the pointer for syscalls.
 */
static APP_SYSUSER_BSS struct k_mutex *pipeline_posn_mutex;
#endif

/**
 * \brief Retrieves pipeline position structure.
 * \return Pointer to pipeline position structure.
 */
static inline struct pipeline_posn *pipeline_posn_get(void)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	return &pipeline_posn_shared;
#else
	return sof_get()->pipeline_posn;
#endif
}

/*
 * Position table locking. User-space LL cannot use a spinlock (disabling
 * interrupts is privileged), so it uses a mutex; the config split is kept
 * here so the callers below stay identical for both configurations.
 */
#ifdef CONFIG_SOF_USERSPACE_LL
typedef int pipeline_posn_key_t;

static inline pipeline_posn_key_t pipeline_posn_lock(struct pipeline_posn *posn)
{
	(void)posn;
	k_mutex_lock(pipeline_posn_mutex, K_FOREVER);
	return 0;
}

static inline void pipeline_posn_unlock(struct pipeline_posn *posn, pipeline_posn_key_t key)
{
	(void)posn;
	(void)key;
	k_mutex_unlock(pipeline_posn_mutex);
}
#else
typedef k_spinlock_key_t pipeline_posn_key_t;

static inline pipeline_posn_key_t pipeline_posn_lock(struct pipeline_posn *posn)
{
	return k_spin_lock(&posn->lock);
}

static inline void pipeline_posn_unlock(struct pipeline_posn *posn, pipeline_posn_key_t key)
{
	k_spin_unlock(&posn->lock, key);
}
#endif

/**
 * \brief Retrieves first free pipeline position offset.
 * \param[in,out] posn_offset Pipeline position offset to be set.
 * \return Error code.
 */
static inline int pipeline_posn_offset_get(uint32_t *posn_offset)
{
	struct pipeline_posn *pipeline_posn = pipeline_posn_get();
	int ret = -EINVAL;
	uint32_t i;
	pipeline_posn_key_t key = pipeline_posn_lock(pipeline_posn);

	for (i = 0; i < PPL_POSN_OFFSETS; ++i) {
		if (!pipeline_posn->posn_offset[i]) {
			*posn_offset = i * sizeof(struct sof_ipc_stream_posn);
			pipeline_posn->posn_offset[i] = true;
			ret = 0;
			break;
		}
	}

	pipeline_posn_unlock(pipeline_posn, key);

	return ret;
}

/**
 * \brief Frees pipeline position offset.
 * \param[in] posn_offset Pipeline position offset to be freed.
 */
static inline void pipeline_posn_offset_put(uint32_t posn_offset)
{
	struct pipeline_posn *pipeline_posn = pipeline_posn_get();
	int i = posn_offset / sizeof(struct sof_ipc_stream_posn);
	pipeline_posn_key_t key = pipeline_posn_lock(pipeline_posn);

	pipeline_posn->posn_offset[i] = false;

	pipeline_posn_unlock(pipeline_posn, key);
}

__cold void pipeline_posn_init(struct sof *sof)
{
	assert_can_be_cold();

	sof->pipeline_posn = &pipeline_posn_shared;
#ifdef CONFIG_SOF_USERSPACE_LL
	pipeline_posn_mutex = k_object_alloc(K_OBJ_MUTEX);
	if (!pipeline_posn_mutex) {
		LOG_ERR("pipeline posn mutex alloc failed");
		k_panic();
	}
	k_mutex_init(pipeline_posn_mutex);
	/* runs at boot in kernel mode, see pipeline_posn_grant_access() */
	sof->pipeline_posn_mutex = pipeline_posn_mutex;
#endif
}

/* create new pipeline - returns pipeline id or negative error */
__cold struct pipeline *pipeline_new(struct k_heap *heap, uint32_t pipeline_id, uint32_t priority,
				     uint32_t comp_id, struct create_pipeline_params *pparams)
{
	struct mod_alloc_ctx *alloc;
	struct sof_ipc_stream_posn posn;
	struct pipeline *p;
	int ret;

	assert_can_be_cold();

	LOG_INF("pipeline new pipe_id %d priority %d",
		     pipeline_id, priority);

	alloc = sof_heap_alloc(heap, SOF_MEM_FLAG_USER, sizeof(*alloc), 0);
	if (!alloc) {
		LOG_ERR("Failed to allocate pipeline alloc context");
		return NULL;
	}

	memset(alloc, 0, sizeof(*alloc));
	alloc->heap = heap;

	/*
	 * Create vregion for pipeline and its modules if size info is available.
	 * With user-space LL, the IPC user threads run its interim heap.
	 */
	if (IS_ENABLED(CONFIG_SOF_VREGIONS) &&
	    pparams && pparams->mem_data && pparams->mem_data->heap_bytes) {
		uint32_t vreg_flags = IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP) ?
			VREGION_FLAG_USER_HEAP : 0;
		size_t buf_size = pparams->mem_data->heap_bytes;
		uintptr_t vreg_start;

		alloc->vreg = vregion_create_map(&vreg_start, &buf_size, vreg_flags);
		if (!alloc->vreg)
			LOG_ERR("Failed to create pipeline vregion of %u bytes, using heap",
				    pparams->mem_data->heap_bytes);
	}

	/* allocate new pipeline */
	p = sof_ctx_zalloc(alloc, SOF_MEM_FLAG_USER, sizeof(*p), 0);
	if (!p) {
		LOG_ERR("Out of Memory");
		goto free_alloc;
	}

	/* init pipeline */
	p->alloc = alloc;
	p->comp_id = comp_id;
	p->priority = priority;
	p->pipeline_id = pipeline_id;
	p->status = COMP_STATE_INIT;
	p->trigger.cmd = COMP_TRIGGER_NO_ACTION;

	ret = pipeline_posn_offset_get(&p->posn_offset);
	if (ret < 0) {
		LOG_ERR_PIPE(p, "pipeline_posn_offset_get failed %d",
			 ret);
		goto free;
	}

	/* just for retrieving valid ipc_msg header */
	ipc_build_stream_posn(&posn, SOF_IPC_STREAM_TRIG_XRUN, p->comp_id);

	if (posn.rhdr.hdr.size) {
		p->msg = ipc_msg_init(heap, posn.rhdr.hdr.cmd, posn.rhdr.hdr.size);
		if (!p->msg) {
			LOG_ERR_PIPE(p, "ipc_msg_init failed");
			goto free;
		}
	}

	return p;
free:
	sof_ctx_free(alloc, p);
free_alloc:
	vregion_put(alloc->vreg);
	sof_heap_free(heap, alloc);
	return NULL;
}

static void buffer_set_comp(struct comp_buffer *buffer, struct comp_dev *comp,
			    int dir)
{
	if (dir == PPL_CONN_DIR_COMP_TO_BUFFER)
		comp_buffer_set_source_component(buffer, comp);
	else
		comp_buffer_set_sink_component(buffer, comp);
}

#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * User-space LL: callers (IPC handlers) already hold the per-core LL
 * lock via user_ll_lock_sched()/ll_block() while modifying pipeline
 * connections, which provides mutual exclusion with the LL thread. No
 * additional lock is taken here; instead assert that the lock is held.
 * That's the lock of the pipeline core, whose LL thread walks the buffer
 * lists of the pipeline modules. Not of the buffer core: cross-core
 * buffers belong to the primary core.
 */
#define PPL_LOCK_DECLARE
#define PPL_LOCK(comp) user_ll_assert_locked(comp_ppl_core(comp))
#define PPL_UNLOCK()
#else
/*
 * Kernel-space LL. When modifying pipeline connections, block IRQs
 * and prevent LL from running. No locking needed when iterating
 * the pipeline in the LL thread.
 */
#define PPL_LOCK_DECLARE uint32_t key; int ll_core
#define PPL_LOCK(comp) do { ll_core = comp_ppl_core(comp); key = ll_sch_lock(ll_core); } while (0)
#define PPL_UNLOCK() ll_sch_unlock(ll_core, key)
#endif

__cold int pipeline_connect(struct comp_dev *comp, struct comp_buffer *buffer,
			    int dir)
{
	sys_dlist_t *comp_list;
	int ret;
	PPL_LOCK_DECLARE;

	assert_can_be_cold();

	if (dir == PPL_CONN_DIR_COMP_TO_BUFFER)
		LOG_INF_COMP(comp, "connect buffer %d as sink", buf_get_id(buffer));
	else
		LOG_INF_COMP(comp, "connect buffer %d as source", buf_get_id(buffer));

	PPL_LOCK(comp);

	comp_list = comp_buffer_list(comp, dir);
	ret = buffer_attach(buffer, comp_list, dir);
	if (ret < 0) {
		LOG_ERR_COMP(comp, "buffer %d already connected dir %d",
			 buf_get_id(buffer), dir);
		PPL_UNLOCK();
		return ret;
	}
	buffer_set_comp(buffer, comp, dir);

	PPL_UNLOCK();

	return 0;
}

__cold void pipeline_disconnect(struct comp_dev *comp, struct comp_buffer *buffer, int dir)
{
	sys_dlist_t *comp_list;
	PPL_LOCK_DECLARE;

	assert_can_be_cold();

	if (dir == PPL_CONN_DIR_COMP_TO_BUFFER)
		LOG_DBG_COMP(comp, "disconnect buffer %d as sink", buf_get_id(buffer));
	else
		LOG_DBG_COMP(comp, "disconnect buffer %d as source", buf_get_id(buffer));

	PPL_LOCK(comp);

	comp_list = comp_buffer_list(comp, dir);
	buffer_detach(buffer, comp_list, dir);
	buffer_set_comp(buffer, NULL, dir);

	PPL_UNLOCK();
}

/* pipelines must be inactive */
__cold int pipeline_free(struct pipeline *p)
{
	struct mod_alloc_ctx *alloc = p->alloc;

	assert_can_be_cold();

	LOG_DBG_PIPE(p, "entry");

	/*
	 * pipeline_free should always be called only after all the widgets in the pipeline have
	 * been freed.
	 */

	/* remove from any scheduling */
	pipeline_comp_ll_task_free(p);

#if CONFIG_PIPELINE_2_0
	shared_buffer_pool_free(p->shared_pool);
	p->shared_pool = NULL;
#endif

	ipc_msg_free(p->msg);

	pipeline_posn_offset_put(p->posn_offset);

	/* now free the pipeline */
	sof_ctx_free(alloc, p);

	/* free alloc context and vregion, the modules are gone */
	vregion_user_heap_remove(alloc->vreg);
	if (vregion_put(alloc->vreg))
		LOG_WRN("pipeline vregion still in use");
	sof_heap_free(alloc->heap, alloc);

	return 0;
}

static int pipeline_comp_set_eos(struct comp_dev *current,
				 struct comp_buffer *calling_buf,
				 struct pipeline_walk_context *ctx, int dir)
{
	if (ctx->comp_data != (void *)current->pipeline)
		return 0;

	current->expect_eos = *(bool *)ctx->buff_data;

	return pipeline_for_each_comp(current, ctx, dir);
}

void pipeline_set_eos(struct pipeline *p, bool eos)
{
	struct pipeline_walk_context walk_ctx = {
		.comp_func = pipeline_comp_set_eos,
		.comp_data = p,
		.buff_data = &eos,
	};
	struct comp_dev *start;
	int dir;

	if (!p->source_comp || !p->sink_comp)
		return;

	if (p->source_comp->direction == SOF_IPC_STREAM_PLAYBACK) {
		dir = PPL_DIR_UPSTREAM;
		start = p->sink_comp;
	} else {
		dir = PPL_DIR_DOWNSTREAM;
		start = p->source_comp;
	}

	walk_ctx.comp_func(start, NULL, &walk_ctx, dir);
}

static int pipeline_comp_complete(struct comp_dev *current,
				  struct comp_buffer *calling_buf,
				  struct pipeline_walk_context *ctx, int dir)
{
	struct pipeline_data *ppl_data = ctx->comp_data;

	LOG_DBG_PIPE(ppl_data->p, "current->comp.id = 0x%x, dir = %u",
		 dev_comp_id(current), dir);

	if (!comp_is_single_pipeline(current, ppl_data->start)) {
		LOG_DBG_PIPE(ppl_data->p, "current is from another pipeline");
		return 0;
	}

	/* complete component init */
	current->pipeline = ppl_data->p;
	/* LL module has its period always eq period of the pipeline
	 * DP period is set to 0 as sink format may not yet been set
	 * It will be calculated during module prepare operation
	 * either by the module or to default value based on module's OBS
	 */
	if (current->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL) {
		current->period = ppl_data->p->period;
	} else {
		struct processing_module *mod = comp_mod(current);

		if (mod && mod->priv.resources.alloc) {
			vregion_set_interim(mod->priv.resources.alloc->vreg);
			mod->priv.resources.interim = true;
		}
	}

	current->priority = ppl_data->p->priority;

	return pipeline_for_each_comp(current, ctx, dir);
}

#if CONFIG_PIPELINE_2_0
static bool pipeline_comp_type_allows_shared_buffer(enum sof_comp_type type)
{
	switch (type) {
	case SOF_COMP_HOST:
	case SOF_COMP_DAI:
	case SOF_COMP_ASRC:
	case SOF_COMP_SRC:
	case SOF_COMP_KPB:
	case SOF_COMP_MUX:
	case SOF_COMP_DEMUX:
	case SOF_COMP_MIXER:
	case SOF_COMP_SMART_AMP:
		return false;
	default:
		return true;
	}
}

static bool pipeline_comp_allows_shared_buffer(const struct comp_dev *dev)
{
	if (!dev || !dev->drv || dev->ipc_config.proc_domain != COMP_PROCESSING_DOMAIN_LL)
		return false;

	/*
	 * Exclude all endpoint/copier modules (including generic non-gateway
	 * IPC4 copiers, which perform partial-period MIN(avail, free) copies
	 * against DMA-paced neighbors and may leave unread bytes across ticks)
	 * and multi-pin modules (e.g. mixin/mixout, mixer, mux/demux, where
	 * mixin writes pending_frames past w_ptr before mixout calls produce()).
	 * Also exclude modules which ask for it, like SRC and ASRC, which leave
	 * input data unread or produce a varying amount of data.
	 */
	if (dev->drv->type == SOF_COMP_MODULE_ADAPTER) {
		const struct processing_module *mod = comp_mod(dev);

		if (dev->drv->adapter_ops && dev->drv->adapter_ops->endpoint_ops)
			return false;
		if (mod && (mod->max_sources > 1 || mod->max_sinks > 1 || mod->no_shared_buffer))
			return false;
	}

	/*
	 * Check both drv->type (needed on IPC4 where ipc_config.type is 0 for
	 * non-copier drivers such as KPB) and ipc_config.type (IPC3 / gateways).
	 */
	return pipeline_comp_type_allows_shared_buffer(dev->drv->type) &&
	       pipeline_comp_type_allows_shared_buffer(dev->ipc_config.type);
}

static inline bool list_has_single_item(const sys_dlist_t *head)
{
	return !sys_dlist_is_empty(head) && !sys_dlist_has_multiple_nodes(head);
}

static void pipeline_setup_shared_buffer_pool(struct pipeline *p, struct comp_dev *source)
{
	struct comp_buffer *edges[16];
	struct comp_dev *curr = source;
	unsigned int num_edges = 0;
	size_t max_slot_size = 0;
	unsigned int i;

	while (curr && num_edges < ARRAY_SIZE(edges)) {
		if (!list_has_single_item(&curr->bsink_list))
			break;

		struct comp_buffer *buf = comp_dev_get_first_data_consumer(curr);
		struct comp_dev *next = comp_buffer_get_sink_component(buf);

		if (!next || next->pipeline != p || curr->pipeline != p)
			break;

		if (curr->ipc_config.core == p->core &&
		    next->ipc_config.core == p->core &&
		    list_has_single_item(&next->bsource_list) &&
		    audio_stream_get_addr(&buf->stream) &&
		    !buf->audio_buffer.is_shared &&
		    !buf->audio_buffer.secondary_buffer_sink &&
		    !buf->audio_buffer.secondary_buffer_source &&
		    pipeline_comp_allows_shared_buffer(curr) &&
		    pipeline_comp_allows_shared_buffer(next)) {
			size_t obs = sink_get_min_free_space(audio_buffer_get_sink(&buf->audio_buffer));
			size_t ibs = source_get_min_available(audio_buffer_get_source(&buf->audio_buffer));
			size_t buf_sz = audio_stream_get_size(&buf->stream);

			/*
			 * Always enable offset-0 reset on full drain for eligible LL edges
			 * (including 1-edge pipelines) to keep active data in the first few
			 * L1 D$ lines.
			 */
			buf->reset_on_drain = true;

			/*
			 * Only share ping-pong slots across edges with matched full-drain
			 * OBS/IBS cadence and standard (non-deep-buffered) inter-module sizing.
			 */
			if ((!obs || !ibs || obs == ibs) &&
			    (!obs || !ibs || buf_sz <= 2 * MAX(obs, ibs))) {
				edges[num_edges++] = buf;
				max_slot_size = MAX(max_slot_size, buf_sz);
			}
		}

		curr = next;
	}

	if (num_edges < 2 || !max_slot_size)
		return;

	p->shared_pool = shared_buffer_pool_create(p->alloc, max_slot_size);
	if (!p->shared_pool)
		return;

	for (i = 0; i < num_edges; i++)
		comp_buffer_attach_shared_pool(edges[i], p->shared_pool, i & 1U);

	LOG_INF_PIPE(p, "shared_buffer_pool: %u LL edges sharing 2x%zu B D$-aligned slots",
		     num_edges, p->shared_pool->slot_stride);
}
#endif /* CONFIG_PIPELINE_2_0 */

int pipeline_complete(struct pipeline *p, struct comp_dev *source,
		      struct comp_dev *sink)
{
	struct pipeline_data data;
	struct pipeline_walk_context walk_ctx = {
		.comp_func = pipeline_comp_complete,
		.comp_data = &data,
	};

	int ret;

	LOG_DBG_PIPE(p, "pipeline complete");

	/* check whether pipeline is already completed */
	if (p->status != COMP_STATE_INIT) {
		LOG_ERR_PIPE(p, "Pipeline already completed");
		return -EINVAL;
	}

	data.start = source;
	data.p = p;

	/* now walk downstream from source component and
	 * complete component task and pipeline initialization
	 */
	ret = walk_ctx.comp_func(source, NULL, &walk_ctx, PPL_DIR_DOWNSTREAM);

	p->source_comp = source;
	p->sink_comp = sink;

#if CONFIG_PIPELINE_2_0
	if (!ret)
		pipeline_setup_shared_buffer_pool(p, source);
#endif

	if (p->alloc->vreg) {
		int heap_ret;

		vregion_set_interim(p->alloc->vreg);

		/*
		 * Like a region too small for a kernel interim heap, a too small
		 * one is not fatal here. But without a free entry in the table of
		 * the user-mode heaps, the interim range of the region could not
		 * be used at all, also by the kernel: fail the completion.
		 */
		heap_ret = vregion_user_heap_add(p->alloc->vreg);
		if (heap_ret == -ENOSPC) {
			LOG_ERR_PIPE(p, "no user-mode heap left for the region");
			return heap_ret;
		}
		if (heap_ret < 0)
			LOG_WRN_PIPE(p, "no interim heap");
	}

	p->status = COMP_STATE_READY;

	return ret;
}

static int pipeline_comp_reset(struct comp_dev *current,
			       struct comp_buffer *calling_buf,
			       struct pipeline_walk_context *ctx, int dir)
{
	struct pipeline *p = ctx->comp_data;
	struct pipeline *p_current = current->pipeline;
	int is_same_sched = pipeline_is_same_sched_comp(p_current, p);
	int is_single_ppl;
	int err;

	LOG_DBG_PIPE(p_current, "current->comp.id = 0x%x, dir = %u",
		 dev_comp_id(current), dir);

	if (!p->source_comp) {
		LOG_ERR_PIPE(p, "source_comp is NULL");
		return -EINVAL;
	}

	is_single_ppl = comp_is_single_pipeline(current, p->source_comp);

	/*
	 * Reset should propagate to the connected pipelines, which need to be
	 * scheduled together, except for IPC4, where each pipeline receives
	 * commands from the host separately
	 */
	if (!is_single_ppl && IS_ENABLED(CONFIG_IPC_MAJOR_4))
		return 0;

	/* Propagate reset across pipelines only in the same direction
	 * and with the same scheduling behavior
	 */
	if (!is_single_ppl && !is_same_sched && !comp_same_dir(current, dir))
		return 0;

	/* two cases for a component still being active here:
	 * 1. trigger function failed to handle stop event
	 * 2. trigger functon skipped due to error of other component's trigger function
	 */
	if (current->state == COMP_STATE_ACTIVE) {
		LOG_WRN_PIPE(current->pipeline, "component is in active state, try to stop it");
		err = comp_trigger(current, COMP_TRIGGER_STOP);
		if (err)
			LOG_ERR_PIPE(current->pipeline, "failed to recover");
	}

	err = comp_reset(current);
	if (err < 0 || err == PPL_STATUS_PATH_STOP)
		return err;

	return pipeline_for_each_comp(current, ctx, dir);
}

static inline void buffer_reset_params(struct comp_buffer *buffer, void *data)
{
	audio_buffer_reset_params(&buffer->audio_buffer);
}

/* reset the whole pipeline */
int pipeline_reset(struct pipeline *p, struct comp_dev *host)
{
	struct pipeline_walk_context walk_ctx = {
		.comp_func = pipeline_comp_reset,
		.comp_data = p,
		.buff_func = buffer_reset_params,
		.skip_incomplete = true,
	};
	int ret;

	LOG_DBG_PIPE(p, "pipe reset");

	ret = walk_ctx.comp_func(host, NULL, &walk_ctx, host->direction);
	if (ret < 0) {
		LOG_ERR_PIPE(p, "ret = %d, host->comp.id = 0x%x",
			 ret, dev_comp_id(host));
	} else {
		 /* pipeline is reset to default state */
		p->status = COMP_STATE_READY;
	}

	return ret;
}

/* Generic method for walking the graph upstream or downstream.
 * It requires function pointer for recursion.
 */
int pipeline_for_each_comp(struct comp_dev *current,
			   struct pipeline_walk_context *ctx, int dir)
{
	sys_dlist_t *buffer_list = comp_buffer_list(current, dir);
	sys_dnode_t *clist;

	/* run this operation further */
	SYS_DLIST_FOR_EACH_NODE(buffer_list, clist) {
		struct comp_buffer *buffer = buffer_from_list(clist, dir);
		struct comp_dev *buffer_comp;
		int err = 0;

		if (ctx->incoming == buffer)
			continue;

		/* don't go back to the buffer which already walked */

		if (buffer->audio_buffer.walking)
			continue;

		buffer_comp = buffer_get_comp(buffer, dir);

		/* execute operation on buffer */
		if (ctx->buff_func)
			ctx->buff_func(buffer, ctx->buff_data);

		/* don't go further if this component is not connected */
		if (buffer_comp &&
		    (!ctx->skip_incomplete || buffer_comp->pipeline) &&
		    ctx->comp_func) {
			buffer->audio_buffer.walking = true;

			err = ctx->comp_func(buffer_comp, buffer,
					     ctx, dir);

			buffer->audio_buffer.walking = false;
		}

		if (err < 0 || err == PPL_STATUS_PATH_STOP)
			return err;
	}

	return 0;
}

/* visit connected pipeline to find the dai comp */
struct comp_dev *pipeline_get_dai_comp(uint32_t pipeline_id, int dir)
{
	struct ipc_comp_dev *crt;
	struct ipc *ipc = ipc_get();

	crt = ipc_get_ppl_comp(ipc, pipeline_id, dir);
	while (crt) {
		struct comp_buffer *buffer;
		struct comp_dev *comp;
		sys_dlist_t *blist = comp_buffer_list(crt->cd, dir);

		/* if buffer list is empty then we have found a DAI */
		if (sys_dlist_is_empty(blist))
			return crt->cd;

		buffer = buffer_from_list(sys_dlist_peek_head(blist), dir);
		comp = buffer_get_comp(buffer, dir);

		/* A half-connected buffer has no peer component on this side, or
		 * buffer_comp is in another pipeline and it is not complete.
		 */
		if (!comp || !comp->pipeline)
			return NULL;

		crt = ipc_get_ppl_comp(ipc, comp->pipeline->pipeline_id, dir);
	}

	return NULL;
}

#if CONFIG_IPC_MAJOR_4
/* Playback only: visit connected pipeline to find the dai comp and latency.
 * This function walks down through a pipelines chain looking for the target dai component.
 * Calculates the delay of each pipeline by determining the number of buffered blocks.
 */
struct comp_dev *pipeline_get_dai_comp_latency(uint32_t pipeline_id, uint32_t *latency)
{
	struct ipc_comp_dev *ipc_sink;
	struct ipc_comp_dev *ipc_source;
	struct comp_dev *source;
	struct ipc *ipc = ipc_get();

	*latency = 0;

	/* Walks through the ipc component list and get source endpoint component of the given
	 * pipeline.
	 */
	ipc_source = ipc_get_ppl_src_comp(ipc, pipeline_id);
	if (!ipc_source)
		return NULL;
	source = ipc_source->cd;

	/* Walks through the ipc component list and get sink endpoint component of the given
	 * pipeline. This function returns the first sink. We assume that dai is connected to pin 0.
	 */
	ipc_sink = ipc_get_ppl_sink_comp(ipc, pipeline_id);
	while (ipc_sink) {
		struct comp_buffer *buffer;
		uint64_t input_data, output_data;
		struct ipc4_base_module_cfg input_base_cfg = {.ibs = 0};
		struct ipc4_base_module_cfg output_base_cfg = {.obs = 0};
		int ret;

		/* Calculate pipeline latency */
		input_data = comp_get_total_data_processed(source, 0, true);
		output_data = comp_get_total_data_processed(ipc_sink->cd, 0, false);

		ret = comp_get_attribute(source, COMP_ATTR_BASE_CONFIG, &input_base_cfg);
		if (ret < 0)
			return NULL;

		ret = comp_get_attribute(ipc_sink->cd, COMP_ATTR_BASE_CONFIG, &output_base_cfg);
		if (ret < 0)
			return NULL;

		if (input_data && output_data && input_base_cfg.ibs && output_base_cfg.obs) {
			uint64_t in_blocks = input_data / input_base_cfg.ibs;
			uint64_t out_blocks = output_data / output_base_cfg.obs;

			/* The latency is a count of blocks buffered between the
			 * source and the sink and cannot be negative. The sink may
			 * legitimately lead the source, e.g. when the dai is started
			 * before the host because they are in different pipelines,
			 * so clamp instead of letting the unsigned subtraction wrap
			 * into a huge value.
			 */
			if (in_blocks > out_blocks)
				*latency += in_blocks - out_blocks;
		}

		/* If the component doesn't have a sink buffer, it can be a dai. */
		if (sys_dlist_is_empty(&ipc_sink->cd->bsink_list))
			return dev_comp_type(ipc_sink->cd) == SOF_COMP_DAI ? ipc_sink->cd : NULL;

		/* Get a component connected to our sink buffer - hop to a next pipeline */
		buffer = buffer_from_list(
			sys_dlist_peek_head(comp_buffer_list(ipc_sink->cd, PPL_DIR_DOWNSTREAM)),
			PPL_DIR_DOWNSTREAM);
		source = buffer_get_comp(buffer, PPL_DIR_DOWNSTREAM);

		/* buffer_comp is in another pipeline and it is not complete */
		if (!source || !source->pipeline)
			return NULL;

		/* As pipeline data is allocated in cached space, continue calculation for next
		 * connected pipeline only if that pipeline is on same core.
		 * This is a workaround, the real solution would be to use something like
		 * process_on_core() to continue calculation on required core. However, as this
		 * "latency feature" seems never used anyway, this workaround could be enough.
		 */
		if (!cpu_is_me(source->ipc_config.core))
			return NULL;

		/* Get a next sink component */
		ipc_sink = ipc_get_ppl_sink_comp(ipc, source->pipeline->pipeline_id);
	}

	return NULL;
}
EXPORT_SYMBOL(pipeline_get_dai_comp_latency);

#endif
