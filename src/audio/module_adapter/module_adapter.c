// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Intel Corporation. All rights reserved.
//
// Author: Marcin Rajwa <marcin.rajwa@linux.intel.com>

/**
 * \file
 * \brief Module Adapter: Processing component aimed to work with external module libraries
 * \author Marcin Rajwa <marcin.rajwa@linux.intel.com>
 */

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/ipc-config.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/pipeline.h>
#include <sof/lib/cold.h>
#include <sof/lib/vregion.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/common.h>
#include <sof/ut.h>
#include <sof/schedule/schedule.h>
#if CONFIG_IPC_MAJOR_4
#include <ipc4/base_fw.h>
#include <ipc4/header.h>
#include <ipc4/module.h>
#endif
#include <zephyr/kernel.h>
#include <limits.h>
#include <stdint.h>

LOG_MODULE_REGISTER(module_adapter, CONFIG_SOF_LOG_LEVEL);

/*
 * \brief Create a module adapter component.
 * \param[in] drv - component driver pointer.
 * \param[in] config - component ipc descriptor pointer.
 * \param[in] spec - passdowned data from driver.
 * \param[in] mod_priv - Pointer to private data for processing module.
 *
 * \return: a pointer to newly created module adapter component on success. NULL on error.
 */
struct comp_dev *module_adapter_new(const struct comp_driver *drv,
				    const struct comp_ipc_config *config, const void *spec)
{
	return module_adapter_new_ext(drv, config, spec, NULL, NULL);
}

__cold static struct vregion *module_adapter_dp_heap_new(const struct comp_ipc_config *config,
							 const struct module_ext_init_data *ext_init)
{
	size_t buf_size = CONFIG_SOF_USERSPACE_DP_DEFAULT_HEAP_SIZE;
	uintptr_t vreg_start;

	assert_can_be_cold();

#if CONFIG_IPC_MAJOR_4
	if (config->ipc_extended_init && ext_init && ext_init->dp_data) {
		/*
		 * The request is in the host mailbox, which user threads can
		 * write: read the size once, so that the check holds for it.
		 */
		uint32_t heap_bytes = ext_init->dp_data->heap_bytes;

		if (heap_bytes > MB(64)) {
			LOG_ERR("Bad heap size %u bytes for %#x", heap_bytes, config->id);
			return NULL;
		}

		if (heap_bytes) {
			buf_size = heap_bytes;
			LOG_INF("%zu byte heap size requested in IPC for %#x", buf_size,
				config->id);
		}
	}
#endif
	/* the DP thread runs the interim heap of the region */
	return vregion_create_map(&vreg_start, &buf_size,
				  IS_ENABLED(CONFIG_SOF_VREGION_OWNER_HEAP) ?
				  VREGION_FLAG_OWNER_HEAP : 0);
}

/*
 * With SOF_USERSPACE_APPLICATION a DP module with a region keeps its component
 * in a page of the DP area of the LL region, which the LL and IPC user threads
 * write and which the module maps read-only, see zephyr_ll_dp_page_alloc(). Its
 * DP task owns the page: the kernel frees it with the task.
 */
static bool module_adapter_dp_dev_page(const struct comp_ipc_config *config)
{
#if CONFIG_SOF_USERSPACE_APPLICATION && CONFIG_SOF_ZEPHYR_LL_DP_AREA_SIZE
	return config->proc_domain == COMP_PROCESSING_DOMAIN_DP && IS_ENABLED(CONFIG_SOF_VREGIONS) &&
	       !IS_ENABLED(CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP);
#else
	return false;
#endif
}

__cold static
struct processing_module *module_adapter_mem_alloc(const struct comp_driver *drv,
						   const struct comp_ipc_config *config,
						   const struct module_ext_init_data *ext_init,
						   struct mod_alloc_ctx *ppl_alloc,
						   struct vregion **dp_vreg,
						   struct comp_dev **devp)
{
	struct k_heap *mod_heap;
	struct vregion *mod_vreg;
	struct processing_module *mod;
	struct mod_alloc_ctx *alloc;
	struct comp_dev *dev;
	bool use_ppl_alloc = ppl_alloc && config->proc_domain == COMP_PROCESSING_DOMAIN_LL;
	/*
	 * For DP shared modules the struct processing_module object must be
	 * accessible from all cores. Unfortunately at this point there's no
	 * information of components the module will be bound to. So we need to
	 * allocate shared memory for each DP module.
	 * To be removed when pipeline 2.0 is ready.
	 */
	uint32_t flags = config->proc_domain == COMP_PROCESSING_DOMAIN_DP ?
		SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT : SOF_MEM_FLAG_USER;

	assert_can_be_cold();

	if (use_ppl_alloc) {
		/* LL modules share the pipeline's alloc context */
		mod_heap = ppl_alloc->heap;
		mod_vreg = ppl_alloc->vreg;
		vregion_get(mod_vreg);
	} else if (config->proc_domain == COMP_PROCESSING_DOMAIN_DP && IS_ENABLED(CONFIG_SOF_VREGIONS) &&
	    IS_ENABLED(CONFIG_USERSPACE) && !IS_ENABLED(CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP)) {
		mod_vreg = module_adapter_dp_heap_new(config, ext_init);
		if (!mod_vreg) {
			LOG_ERR("Failed to allocate DP module heap / vregion");
			return NULL;
		}
#ifdef CONFIG_SOF_USERSPACE_LL
		mod_heap = sof_sys_user_heap_get();
#else
		mod_heap = NULL;
#endif
	} else {
#ifdef CONFIG_SOF_USERSPACE_LL
		mod_heap = sof_sys_user_heap_get();
		LOG_DBG("using ll user heap for module");
#else
		mod_heap = drv->user_heap;
#endif
		mod_vreg = NULL;
	}

	if (!mod_vreg)
		mod = sof_heap_alloc(mod_heap, flags, sizeof(*mod), 0);
	else if (flags & SOF_MEM_FLAG_COHERENT)
		mod = vregion_user_alloc_coherent_align(mod_vreg, sizeof(*mod), 0);
	else
		mod = vregion_user_alloc_align(mod_vreg, sizeof(*mod), 0);

	if (!mod) {
		LOG_ERR("failed to allocate memory for module");
		goto emod;
	}

	if (use_ppl_alloc) {
		alloc = ppl_alloc;
	} else {
		/*
		 * A DP module keeps its allocation context in its own vregion,
		 * so it is released with the vregion, and the kernel, which
		 * creates DP modules, does not allocate it from the LL user heap.
		 */
		if (!mod_vreg)
			alloc = sof_heap_alloc(mod_heap, flags, sizeof(*alloc), 0);
		else if (flags & SOF_MEM_FLAG_COHERENT)
			alloc = vregion_user_alloc_coherent_align(mod_vreg, sizeof(*alloc), 0);
		else
			alloc = vregion_user_alloc_align(mod_vreg, sizeof(*alloc), 0);
		if (!alloc)
			goto ealloc;

		alloc->heap = mod_heap;
		alloc->vreg = mod_vreg;
		alloc->uheap = NULL;
	}

	memset(mod, 0, sizeof(*mod));
	mod->priv.resources.alloc = alloc;
	mod_resource_init(mod);

	/*
	 * Would be difficult to optimize the allocation to use cache. Only if
	 * the whole currently active topology is running on the primary core,
	 * then it can be cached. Effectively it can be only cached in
	 * single-core configurations.
	 */
	if (module_adapter_dp_dev_page(config))
		dev = zephyr_ll_dp_page_alloc();
	else if (mod_vreg)
		dev = vregion_user_alloc_coherent_align(mod_vreg, sizeof(*dev), 0);
	else
		dev = sof_heap_alloc(mod_heap, SOF_MEM_FLAG_COHERENT, sizeof(*dev), 0);

	if (!dev) {
		LOG_ERR("failed to allocate memory for comp_dev");
		goto edev;
	}

	memset(dev, 0, sizeof(*dev));
	comp_init(drv, dev, sizeof(*dev));
	dev->ipc_config = *config;
	mod->dev = dev;
	dev->mod = mod;

#if CONFIG_SOF_USERSPACE_LL
	/* an LL module in LL memory, its resources are used in user mode */
	if (k_is_user_context() && config->proc_domain != COMP_PROCESSING_DOMAIN_DP &&
	    mod_res_user_add(mod) < 0) {
		LOG_ERR("failed to register the module resources");
		goto eres;
	}
#endif

	/* the region of a DP module, from here and not from module memory */
	*dp_vreg = use_ppl_alloc ? NULL : mod_vreg;
	*devp = dev;

	return mod;

#if CONFIG_SOF_USERSPACE_LL
eres:
	if (module_adapter_dp_dev_page(config))
		zephyr_ll_dp_page_free(dev);
	else if (mod_vreg)
		vregion_user_free(mod_vreg, dev);
	else
		sof_heap_free(mod_heap, dev);
#endif
edev:
	if (!use_ppl_alloc && !mod_vreg)
		sof_heap_free(mod_heap, alloc);
ealloc:
	if (mod_vreg)
		vregion_user_free(mod_vreg, mod);
	else
		sof_heap_free(mod_heap, mod);
emod:
	vregion_put(mod_vreg);

	return NULL;
}

/* the module shares the allocation context of its pipeline */
static bool module_adapter_ppl_alloc(const struct processing_module *mod,
				     const struct comp_dev *dev)
{
	return dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL && dev->pipeline &&
	       dev->pipeline->alloc == mod->priv.resources.alloc;
}

/*
 * Free the module memory. dev is the component of the module, or NULL if it
 * is gone already: the DP task of a DP module owns its component page, see
 * module_adapter_dp_dev_page().
 */
__cold static void module_adapter_mem_free(struct processing_module *mod, struct comp_dev *dev,
					   bool ppl_alloc)
{
	struct mod_alloc_ctx *alloc = mod->priv.resources.alloc;

	assert_can_be_cold();

	/* after the last module resource call */
	mod_res_user_remove(mod);

	/*
	 * In principle it shouldn't even be needed to free individual objects
	 * on the module heap since we're freeing the heap itself too
	 */
#if CONFIG_IPC_MAJOR_4
	sof_ctx_free(alloc, mod->priv.cfg.input_pins);
#endif
	if (dev)
		sof_ctx_free(alloc, dev);
	sof_ctx_free(alloc, mod);

	if (ppl_alloc) {
		/* alloc belongs to pipeline, just release vregion reference */
		vregion_put(alloc->vreg);
	} else if (alloc->vreg) {
		/*
		 * This is the DP userspace case. The alloc ctx is in the
		 * vregion and is freed with it when the last reference, which
		 * can be held by a buffer of the module, is put. Do not access
		 * it after this.
		 */
		vregion_put(alloc->vreg);
	} else {
		sof_heap_free(alloc->heap, alloc);
	}
}

#if CONFIG_IPC_MAJOR_4
/*
 * Set the stream parameters of a DP module that has a region. The kernel
 * creates DP modules after their DP thread has started, and the resource pool
 * and the module object are in memory that the DP thread can write. So take
 * the memory from the lifetime allocator of the region directly, not with
 * mod_alloc(), and fill it before publishing it. It is released with the
 * region: neither reset nor free release it, and the parameters, which only
 * depend on the base configuration, are never set again.
 */
__cold static int module_adapter_dp_params(struct processing_module *mod, struct vregion *vreg,
					   struct sof_ipc_stream_params *params)
{
	struct sof_ipc_stream_params *stream_params;

	assert_can_be_cold();

	module_adapter_set_params(mod, params);

	/* IPC4 has no extended data here */
	if (params->ext_data_length)
		return -EINVAL;

	stream_params = vregion_lifetime_alloc_align(vreg, sizeof(*stream_params), 0, false);
	if (!stream_params)
		return -ENOMEM;

	*stream_params = *params;
	mod->stream_params = stream_params;

	return 0;
}
#endif

/* The stream parameters of DP modules are set once, see module_adapter_dp_params() */
static bool module_adapter_params_kept(struct processing_module *mod)
{
	return IS_ENABLED(CONFIG_SOF_USERSPACE_APPLICATION) &&
	       mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP;
}

/*
 * \brief Create a module adapter component.
 * \param[in] drv - component driver pointer.
 * \param[in] config - component ipc descriptor pointer.
 * \param[in] const_spec - passdowned data from driver.
 * \param[in] mod_priv - Pointer to private data for processing module.
 *
 * \return: a pointer to newly created module adapter component on success. NULL on error.
 *
 * Note: Use the ext version if you need to set the module's private data before calling
 *	 the create method.
 * Note 2: ATM runs in privileged / kernel mode for DP modules
 */
__cold struct comp_dev *module_adapter_new_ext(const struct comp_driver *drv,
					       const struct comp_ipc_config *config,
					       const void *const_spec, void *mod_priv,
					       struct userspace_context *user_ctx)
{
	int ret;
	bool module_initialised = false;
	struct module_config *dst;
	struct ipc_config_process spec =
		*((const struct ipc_config_process *) const_spec);
#if CONFIG_IPC_MAJOR_4
	struct module_ext_init_data ext_data = { 0 };
#endif

	assert_can_be_cold();

	LOG_DBG("start");

	if (!config) {
		LOG_ERR("NULL config! drv = %p", drv);
		return NULL;
	}
#if CONFIG_IPC_MAJOR_4
	if (config->ipc_extended_init) {
		ret = module_ext_init_decode(drv, &ext_data, &spec);
		if (ret != 0)
			return NULL;
	}
#endif
	const struct module_ext_init_data *ext_init =
#if CONFIG_IPC_MAJOR_4
		&ext_data;
#else
		NULL;
#endif

	struct mod_alloc_ctx *ppl_alloc = NULL;
#if CONFIG_IPC_MAJOR_4
	struct ipc_comp_dev *ipc_pipe;
	struct ipc *ipc = ipc_get();

	/* resolve the pipeline pointer early to pass its alloc to mem_alloc */
	ipc_pipe = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_PIPELINE, config->pipeline_id,
					  IPC_COMP_IGNORE_REMOTE);
	if (ipc_pipe && ipc_pipe->pipeline)
		ppl_alloc = ipc_pipe->pipeline->alloc;
#endif

	struct vregion *dp_vreg;
	struct comp_dev *dev;
	struct processing_module *mod = module_adapter_mem_alloc(drv, config, ext_init, ppl_alloc,
								 &dp_vreg, &dev);
	if (!mod)
		return NULL;

	module_set_private_data(mod, mod_priv);
#if CONFIG_USERSPACE
	mod->user_ctx = user_ctx;
#endif /* CONFIG_USERSPACE */

	dst = &mod->priv.cfg;
	/*
	 * NOTE: dst->ext_data points to stack variable and contains
	 *       pointers to IPC payload mailbox, so its only valid in
	 *       functions that are called from this function. This is
	 *       why the pointer is set to NULL before this function
	 *       exits.
	 */
#if CONFIG_IPC_MAJOR_4
	dst->ext_data = &ext_data;
#endif

#if CONFIG_IPC_MAJOR_4
	/*
	 * Set the pipeline pointer if ipc_pipe is valid. Do this
	 * early so that we can use module_adapter_mem_free() in error
	 * handling.
	 */
	if (ipc_pipe) {
		dev->pipeline = ipc_pipe->pipeline;

		/* LL modules have the same period as the pipeline */
		if (dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL)
			dev->period = ipc_pipe->pipeline->period;
	}
#endif

#if CONFIG_ZEPHYR_DP_SCHEDULER
	/* create a task for DP processing */
	if (config->proc_domain == COMP_PROCESSING_DOMAIN_DP) {
		/* the objects created here, the module memory is user-writable */
		const struct scheduler_dp_module dpm = {
			.mod = mod,
			.dev = dev,
			.drv = drv,
			.vreg = dp_vreg,
			.comp_id = config->id,
			.core = config->core,
		};

		/* All data allocated, create a thread */
		ret = pipeline_comp_dp_task_init(&dpm, ext_init);
		if (ret) {
			LOG_ERR("DP task creation failed with error %d.", ret);
			goto err;
		}
	}
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

	ret = module_adapter_init_data(dev, dst, config, &spec, dp_vreg);
	if (ret) {
		LOG_ERR_COMP(dev, "%d: module init data failed",
			 ret);
		goto err;
	}

	/* Modules must modify them if they support more than 1 source/sink */
	mod->max_sources = 1;
	mod->max_sinks = 1;

	/* Init processing module */
	ret = module_init(mod);
	if (ret) {
		LOG_ERR_COMP(dev, "%d: module initialization failed", ret);
		goto err;
	}

	module_initialised = true;

#if CONFIG_SOF_USERSPACE_APPLICATION
	/*
	 * The stream direction that the init operation of a DP module set, see
	 * sof/audio/module_adapter/module/period.h. The module domain can write
	 * it, so take it once and check it.
	 */
	if (mod->dp_direction_set) {
		uint32_t direction = mod->dp_direction;

		if (direction != SOF_IPC_STREAM_PLAYBACK && direction != SOF_IPC_STREAM_CAPTURE) {
			LOG_ERR_COMP(dev, "invalid direction %u", direction);
			ret = -EINVAL;
			goto err;
		}

		dev->direction = direction;
		dev->direction_set = true;
	}
#endif

	module_adapter_reset_data(dst);

	dev->state = COMP_STATE_READY;

#if CONFIG_IPC_MAJOR_4
	struct sof_ipc_stream_params params;

	/*
	 * retrieve the stream params based on the module base cfg. There's no need to initialize
	 * params here because it will be filled in based on the module base_cfg.
	 */
	if (dp_vreg)
		ret = module_adapter_dp_params(mod, dp_vreg, &params);
	else
		ret = module_adapter_params(dev, &params);
	if (ret) {
		LOG_ERR_COMP(dev, "%d: module params failed", ret);
		goto err;
	}

	/* set component period frames */
	component_set_nearest_period_frames(dev, params.rate);
#endif

#if CONFIG_IPC_MAJOR_4
	dst->ext_data = NULL;
#endif
	LOG_DBG_COMP(dev, "done");
	return dev;

err:
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (dp_vreg) {
		/*
		 * The DP thread may have run module code, which can write the
		 * module, the component and the task memory. So use only kernel
		 * state. After module_init() has succeeded, let the DP thread run
		 * the module's .free() and release the module resources, as
		 * module_free() does for a DP module, but with the kernel record
		 * of the module only. Then free the task from its kernel record,
		 * and drop the reference of the module to its region, which frees
		 * all module memory. Module code in the DP thread can not set the
		 * pipeline pointers cleared below. The task record frees the
		 * component page, if the task was created.
		 */
		if (scheduler_dp_task_abort(dev, module_initialised, NULL) &&
		    module_adapter_dp_dev_page(config))
			zephyr_ll_dp_page_free(dev);
		vregion_put(dp_vreg);
		return NULL;
	}
#endif
	/* A module's .init() can take ownership of state that outlives the module
	 * allocation context released below, for example the FPI sync group a host
	 * copier joins in copier_host_create(). Once module_init() has succeeded the
	 * only thing that undoes that is the module's own .free(), so run it before
	 * tearing the rest down, and while the DP thread is still alive.
	 */
	if (module_initialised)
		module_free(mod);
#if CONFIG_ZEPHYR_DP_SCHEDULER
	if (dev->task)
		schedule_task_free(dev->task);
#endif
	/* When module_init is called in this function, it can store this dev in its pipeline.
	 * This happens in the case of the copier (copier_dai_init and copier_host_create).
	 * The pointers remain set even after a failure. The dev is freed below on this
	 * creation-failure path before it was added to the IPC component list, so ipc_comp_free()'s
	 * back-pointer cleanup will never run for it. Clear the stale references now to prevent
	 * a later use-after-free when the pipeline is prepared or triggered.
	 */
	if (dev->pipeline) {
		if (dev->pipeline->source_comp == dev)
			dev->pipeline->source_comp = NULL;
		if (dev->pipeline->sink_comp == dev)
			dev->pipeline->sink_comp = NULL;
		if (dev->pipeline->sched_comp == dev)
			dev->pipeline->sched_comp = NULL;
	}
	module_adapter_mem_free(mod, dev, module_adapter_ppl_alloc(mod, dev));
	return NULL;
}

#if CONFIG_SOF_USERSPACE_APPLICATION
/*
 * Set the period and period frames that the prepare operation of a DP module
 * set, see sof/audio/module_adapter/module/period.h. The module domain can
 * write them, so take each value once and check it.
 */
static int module_adapter_dp_set_period(struct comp_dev *dev, struct processing_module *mod)
{
	if (mod->dp_period_set)
		dev->period = mod->dp_period;

	if (mod->dp_frames_set) {
		uint32_t rate = mod->dp_frames_rate;
		uint64_t frames = comp_nearest_period_frames(rate, dev->period);

		if (frames > UINT32_MAX) {
			LOG_ERR_COMP(dev, "invalid period frames, rate %u period %u us",
				 rate, dev->period);
			return -EINVAL;
		}

		dev->frames = frames;
	}

	return 0;
}
#endif

#if CONFIG_ZEPHYR_DP_SCHEDULER
static void module_adapter_calculate_dp_period(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	unsigned int period = UINT32_MAX;

	for (int i = 0; i < mod->num_of_sinks; i++) {
		unsigned int frame_bytes = sink_get_frame_bytes(mod->sinks[i]);
		unsigned int rate = sink_get_rate(mod->sinks[i]);

		/* Skip virtual/event-only detect sinks with no audio format so WoV
		 * pipelines prepare without dividing by zero (period comes from
		 * source or dev->period during INIT -> PREPARE).
		 */
		if (!frame_bytes || !rate)
			continue;

		/* calculate time required the module to provide OBS data portion - a period
		 * use 64bit integers to avoid overflows
		 */
		unsigned int sink_period = 1000000ULL * sink_get_min_free_space(mod->sinks[i]) /
					   (frame_bytes * rate);
		/* note the minimal period for the module */
		if (period > sink_period)
			period = sink_period;

	}

	/* Sinkless modules derive their deadline from one input buffer. */
	if (period == UINT32_MAX && mod->num_of_sources > 0) {
		size_t frame_bytes = source_get_frame_bytes(mod->sources[0]);
		unsigned int rate = source_get_rate(mod->sources[0]);

		if (frame_bytes && rate)
			period = 1000000ULL * source_get_min_available(mod->sources[0]) /
				 (frame_bytes * rate);
		else
			period = 0;
	}

	dev->period = period;
}
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

/*
 * \brief Prepare the module
 * \param[in] dev - component device pointer.
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_prepare(struct comp_dev *dev)
{
	int ret;
	struct processing_module *mod = comp_mod(dev);
	struct comp_buffer *sink;

	LOG_DBG_COMP(dev, "start");
#if CONFIG_IPC_MAJOR_4
	/* allocate stream_params and retrieve the params from the basecfg if needed */
	if (!mod->stream_params) {
		struct sof_ipc_stream_params params;

		if (module_adapter_params_kept(mod)) {
			LOG_ERR_COMP(dev, "no stream params");
			return -EINVAL;
		}

		ret = module_adapter_params(dev, &params);
		if (ret) {
			LOG_ERR_COMP(dev, "module params failed: %d", ret);
			return ret;
		}
	}
#endif
#if CONFIG_IPC_MAJOR_4
	/*
	 * A DP module has no period when it is created, so its period frames
	 * are zero then. The period calculated in an earlier prepare is kept,
	 * so set the frames here when preparing again.
	 */
	if (dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP && dev->period) {
		uint32_t rate = mod->priv.cfg.base_cfg.audio_fmt.sampling_frequency;
		uint64_t frames = comp_nearest_period_frames(rate, dev->period);

		/* the module can write its base config, so check the result */
		if (frames > UINT32_MAX) {
			LOG_ERR_COMP(dev, "invalid period frames, rate %u period %u us",
				     rate, dev->period);
			return -EINVAL;
		}

		dev->frames = frames;
	}
#endif
#if CONFIG_SOF_USERSPACE_APPLICATION
	mod->dp_period_set = false;
	mod->dp_frames_set = false;
#endif
	/* Prepare module */
	ret = module_adapter_sink_src_prepare(dev);
	if (ret) {
		if (ret != PPL_STATUS_PATH_STOP)
			LOG_ERR_COMP(dev, "error %d: module prepare failed", ret);
		return ret;
	}

#if CONFIG_SOF_USERSPACE_APPLICATION
	ret = module_adapter_dp_set_period(dev, mod);
	if (ret)
		return ret;
#endif

#if CONFIG_ZEPHYR_DP_SCHEDULER
	/* set the period for the DP module unless it has already been calculated by the
	 * module itself during prepare
	 * It may happen i.e. for modules like phrase detect that do not produce audio data
	 * but events and therefore don't have any deadline for processing
	 * Second example is a module with variable data rate on output (like MPEG encoder)
	 */
	if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
		/* legacy comp_driver consumers don't set their input buffer params at bind */
		comp_dev_for_each_consumer(dev, sink) {
			if (!audio_stream_get_rate(&sink->stream) && mod->stream_params)
				buffer_set_params(sink, mod->stream_params, BUFFER_UPDATE_FORCE);
		}

		/* calculate DP period if a module didn't */
		if (!dev->period)
			module_adapter_calculate_dp_period(dev);

		if (dev->period < LL_TIMER_PERIOD_US) {
			LOG_ERR_COMP(dev, "DP Module period too short (%u us), must be at least 1LL cycle (%llu us)",
				 dev->period, LL_TIMER_PERIOD_US);
			return -EINVAL;
		}

		/* align down period to LL cycle time */
		dev->period /= LL_TIMER_PERIOD_US;
		dev->period *= LL_TIMER_PERIOD_US;
		LOG_INF_COMP(dev, "DP Module period set to %u us", dev->period);
	}
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

	/*
	 * check if the component is already active. This could happen in the case of mixer when
	 * one of the sources is already active
	 */
	if (dev->state == COMP_STATE_ACTIVE)
		return PPL_STATUS_PATH_STOP;

	/* Are we already prepared? */
	ret = comp_set_state(dev, COMP_TRIGGER_PREPARE);
	if (ret < 0)
		return ret;

	if (ret == COMP_STATUS_STATE_ALREADY_SET) {
		LOG_WRN_COMP(dev, "module has already been prepared");
		return PPL_STATUS_PATH_STOP;
	}

	/* nothing more to do for HOST/DAI type modules */
	if (dev->ipc_config.type == SOF_COMP_HOST || dev->ipc_config.type == SOF_COMP_DAI)
		return 0;

	/* Get period_bytes first on prepare(). At this point the stream parameter from sink buffer
	 * shall be settled, provided that the pipeline is built correctly (bind IPC received).
	 * Hence check for NULL.
	 */
	sink = comp_dev_get_first_data_consumer(dev);

	/* A sinkless module still needs at least one source. */
	if (!sink && !comp_dev_get_first_data_producer(dev)) {
		LOG_ERR_COMP(dev, "no source or sink buffer connected");
		return -EINVAL;
	}

	mod->period_bytes = sink ? audio_stream_period_bytes(&sink->stream, dev->frames) : 0;
	LOG_DBG_COMP(dev, "got period_bytes = %u", mod->period_bytes);

	return 0;
}

int module_adapter_params(struct comp_dev *dev, struct sof_ipc_stream_params *params)
{
	struct sof_ipc_stream_params *stream_params;
	int ret;
	struct processing_module *mod = comp_mod(dev);

	module_adapter_set_params(mod, params);

#if CONFIG_IPC_MAJOR_3
	/*
	 * The host sets the stream channel count on IPC3. Modules size their
	 * per-channel state with CONFIG_PLATFORM_MAX_CHANNELS and index it by
	 * this value (e.g. drc pre_delay_buffers[], asrc ibuf[]/obuf[]), so a
	 * larger count runs past those arrays. module_adapter_init_data()
	 * applies the same bound on IPC4.
	 */
	if (params->channels > CONFIG_PLATFORM_MAX_CHANNELS) {
		LOG_ERR_COMP(dev, "invalid channels count %u", params->channels);
		return -EINVAL;
	}

	ret = comp_verify_params(dev, mod->verify_params_flags, params);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "comp_verify_params() failed.");
		return ret;
	}
#endif

	/* allocate stream_params each time */
	mod_free(mod, mod->stream_params);
	mod->stream_params = NULL;

	/* fill the new copy through a local pointer, module memory may be shared */
	stream_params = mod_alloc(mod, sizeof(*stream_params) + params->ext_data_length);
	if (!stream_params)
		return -ENOMEM;

	ret = memcpy_s(stream_params, sizeof(struct sof_ipc_stream_params),
		       params, sizeof(struct sof_ipc_stream_params));
	if (ret < 0)
		goto err;

	if (params->ext_data_length) {
		ret = memcpy_s((uint8_t *)stream_params->data,
			       params->ext_data_length,
			       (uint8_t *)params->data,
			       params->ext_data_length);
		if (ret < 0)
			goto err;
	}

	mod->stream_params = stream_params;

	return 0;

err:
	mod_free(mod, stream_params);
	return ret;
}

#if CONFIG_PIPELINE_2_0
static int module_adapter_copy_ring_buffers(struct comp_dev *dev)
{
	/*
	 * copy data from component audio streams to ring_buffer
	 * DP module processing itself will take place in DP thread
	 * This is an adapter, to be removed when pipeline2.0 is ready
	 */
	struct processing_module *mod = comp_mod(dev);
	struct comp_buffer *buffer;
	int err;

	comp_dev_for_each_producer(dev, buffer) {
		/* input - we need to copy data from audio_stream (as source)
		 * to ring_buffer (as sink)
		 */
		err = audio_buffer_sync_secondary_buffer(&buffer->audio_buffer, SIZE_MAX);

		if (err) {
			LOG_ERR_COMP(dev, "LL to DP copy error status: %d", err);
			return err;
		}
	}

	if (mod->dp_startup_delay) {
		/*
		 * Ensure direct DP -> LL ring_buffers hold consumer-visible data
		 * at 0 bytes while startup delay is active (including after pause).
		 */
		comp_dev_for_each_consumer(dev, buffer) {
			if (buffer->audio_buffer.secondary_buffer_sink &&
			    buffer->audio_buffer.secondary_buffer_sink ==
			    buffer->audio_buffer.secondary_buffer_source)
				audio_buffer_sync_secondary_buffer(&buffer->audio_buffer, 0);
		}
		return 0;
	}

	comp_dev_for_each_consumer(dev, buffer) {
		/* output - we need to copy data from ring_buffer (as source)
		 * to audio_stream (as sink), or refresh the per-LL-cycle budget
		 * on a direct DP -> LL ring_buffer.
		 *
		 * a trick is needed there:
		 * DP may produce a huge chunk of output data (i.e. 10 LL cycles), and the
		 * following module should be able to consume it in 1 cycle chunks, one by one
		 *
		 * unfortunately LL modules are designed to drain input buffer
		 * That leads to issues when DP provide huge data portion
		 *
		 * FIX: copy (or expose on direct ring_buffer) only the following module's
		 * IBS in each LL cycle. Prefer the active source API's min_available
		 * (which captures dst_in_buff_size and runtime prepare updates) and fall
		 * back to the primary audio_buffer's IBS if cleared to 0.
		 */
		struct sof_source *following_mod_data_source =
				audio_buffer_get_source(&buffer->audio_buffer);
		size_t limit = source_get_min_available(following_mod_data_source);

		if (!limit)
			limit = source_get_min_available(&buffer->audio_buffer._source_api);

		err = audio_buffer_sync_secondary_buffer(&buffer->audio_buffer, limit);

		if (err) {
			LOG_ERR_COMP(dev, "DP to LL copy error status: %d", err);
			return err;
		}
	}
	return 0;
}
#else /* CONFIG_PIPELINE_2_0 */
static inline int module_adapter_copy_ring_buffers(struct comp_dev *dev)
{
	return -ENOTSUP;
}
#endif /* CONFIG_PIPELINE_2_0 */

static int module_adapter_sink_source_copy(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	int ret;
	int i = 0;

	LOG_DBG_COMP(dev, "start");

	/* reset number of processed bytes */
	for (i = 0; i < mod->num_of_sources; i++)
		source_reset_num_of_processed_bytes(mod->sources[i]);

	for (i = 0; i < mod->num_of_sinks; i++)
		sink_reset_num_of_processed_bytes(mod->sinks[i]);

	ret = module_process_sink_src(mod, mod->sources, mod->num_of_sources,
				      mod->sinks, mod->num_of_sinks);

	if (ret)
		LOG_ERR_COMP(dev, "process failed with error: %d", ret);

	/* count number of processed data. To be removed in pipeline 2.0 */
	for (i = 0; i < mod->num_of_sources; i++)
		mod->total_data_consumed += source_get_num_of_processed_bytes(mod->sources[i]);

	for (i = 0; i < mod->num_of_sinks; i++)
		mod->total_data_produced += sink_get_num_of_processed_bytes(mod->sinks[i]);

	LOG_DBG_COMP(dev, "done");

	return ret;
}

int module_adapter_copy(struct comp_dev *dev)
{
	LOG_DBG_COMP(dev, "start");

	struct processing_module *mod = comp_mod(dev);

	if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP)
		return module_adapter_copy_ring_buffers(dev);

	return module_adapter_sink_source_copy(dev);
}

int module_adapter_trigger(struct comp_dev *dev, int cmd)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	LOG_DBG_COMP(dev, "cmd %d", cmd);

	/* handle host/DAI gateway modules separately */
	if (dev->ipc_config.type == SOF_COMP_HOST || dev->ipc_config.type == SOF_COMP_DAI)
		return interface->endpoint_ops->trigger(dev, cmd);

#if CONFIG_IPC_MAJOR_3
	/*
	 * If the module doesn't support pause, keep it active along with the rest of the
	 * downstream modules
	 */
	if (cmd == COMP_TRIGGER_PAUSE && mod->no_pause) {
		dev->state = COMP_STATE_ACTIVE;
		return PPL_STATUS_PATH_STOP;
	}
#endif

	if (interface->trigger) {
		uint16_t state = dev->state;
		int ret;

#if CONFIG_SOF_USERSPACE_APPLICATION
		if (dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
			/* run the DP module's trigger in its thread */
			union scheduler_dp_thread_ipc_param param = {
				.pipeline_state.trigger_cmd = cmd,
			};

			ret = scheduler_dp_thread_ipc(mod, SCHEDULER_DP_THREAD_TRIGGER, &param);
		} else {
			ret = interface->trigger(mod, cmd);
		}
#else
		ret = interface->trigger(mod, cmd);
#endif
		if (ret)
			return ret;

		/*
		 * The module adapter sets the component state, not the module,
		 * whose code may run in another domain. A module that still sets
		 * it itself keeps its result.
		 */
		if (dev->state != state)
			return 0;

		return comp_set_state(dev, cmd);
	}

	return module_adapter_set_state(mod, dev, cmd);
}

int module_adapter_reset(struct comp_dev *dev)
{
	int ret;
	struct processing_module *mod = comp_mod(dev);

	LOG_DBG_COMP(dev, "resetting");

	ret = module_reset(mod);
	if (ret) {
		if (ret != PPL_STATUS_PATH_STOP)
			LOG_ERR_COMP(dev, "failed with error: %d", ret);
		return ret;
	}

	mod->total_data_consumed = 0;
	mod->total_data_produced = 0;

	if (!module_adapter_params_kept(mod)) {
		mod_free(mod, mod->stream_params);
		mod->stream_params = NULL;
	}

	LOG_DBG_COMP(dev, "done");

	return comp_set_state(dev, COMP_TRIGGER_RESET);
}

__cold void module_adapter_free(struct comp_dev *dev)
{
	int ret;
	struct processing_module *mod = comp_mod(dev);
	/* before the DP thread runs the module's .free() and the task is freed */
	bool user_dp = module_is_user_dp(mod);
	/* the DP task frees the component page with the task, see below */
	bool dev_page = module_adapter_dp_dev_page(&dev->ipc_config);
	bool ppl_alloc = module_adapter_ppl_alloc(mod, dev);

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "start");

	ret = module_free(mod);
	if (ret)
		LOG_ERR_COMP(dev, "failed with error: %d", ret);

	/* frees the component page of a DP module: dev is gone after this */
	if (dev->task)
		schedule_task_free(dev->task);

	/* the DP thread released the resources of a DP module, see module_free() */
	if (!user_dp) {
		mod_free(mod, mod->stream_params);
		mod_free_all(mod);
	}

	module_adapter_mem_free(mod, dev_page ? NULL : dev, ppl_alloc);
}

size_t module_adapter_heap_usage(struct processing_module *mod, size_t *hwm)
{
	struct module_resources *res = &mod->priv.resources;

	if (hwm)
		*hwm = res->heap_high_water_mark;

	return res->heap_usage;
}

/*
 * \brief Get DAI hw params
 * \param[in] dev - component device pointer
 * \param[in] params - pointer to stream params
 * \param[in] dir - stream direction
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_get_hw_params(struct comp_dev *dev, struct sof_ipc_stream_params *params,
				 int dir)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->dai_get_hw_params)
		return interface->endpoint_ops->dai_get_hw_params(dev, params, dir);

	return -EOPNOTSUPP;
}

/*
 * \brief Get stream position
 * \param[in] dev - component device pointer
 * \param[in] posn - pointer to stream position
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_position(struct comp_dev *dev, struct sof_ipc_stream_posn *posn)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->position)
		return interface->endpoint_ops->position(dev, posn);

	return -EOPNOTSUPP;
}

/*
 * \brief DAI timestamp configure
 * \param[in] dev - component device pointer
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_ts_config_op(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->dai_ts_config)
		return interface->endpoint_ops->dai_ts_config(dev);

	return -EOPNOTSUPP;
}

/*
 * \brief DAI timestamp start
 * \param[in] dev - component device pointer
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_ts_start_op(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->dai_ts_start)
		return interface->endpoint_ops->dai_ts_start(dev);

	return -EOPNOTSUPP;
}

/*
 * \brief DAI timestamp stop
 * \param[in] dev - component device pointer
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
int module_adapter_ts_stop_op(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->dai_ts_stop)
		return interface->endpoint_ops->dai_ts_stop(dev);

	return -EOPNOTSUPP;
}

/*
 * \brief Get DAI timestamp
 * \param[in] dev - component device pointer
 * \param[in] tsd - Timestamp data pointer
 *
 * \return integer representing either:
 *	0 - success
 *	value < 0 - failure.
 */
#if !CONFIG_LIBRARY
int module_adapter_ts_get_op(struct comp_dev *dev, struct dai_ts_data *tsd)
#else
int module_adapter_ts_get_op(struct comp_dev *dev, struct timestamp_data *tsd)
#endif
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->dai_ts_get)
		return interface->endpoint_ops->dai_ts_get(dev, tsd);

	return -EOPNOTSUPP;
}
