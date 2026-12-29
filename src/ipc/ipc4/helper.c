// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
// Author: Rander Wang <rander.wang@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/audio_buffer.h>
#include <sof/audio/ring_buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/debug/telemetry/telemetry.h>
#include <module/module/base.h>
#include <sof/common.h>
#include <sof/ipc/topology.h>
#include <sof/ipc/common.h>
#include <ipc/dai.h>
#include <ipc4/handler.h>
#include <sof/ipc/msg.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/vregion.h>
#include <zephyr/sys/dlist.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <zephyr/llext/symbol.h>

#include <rtos/sof.h>
#include <zephyr/spinlock.h>
#include <ipc4/base-config.h>
#include <ipc/header.h>
#include <ipc4/notification.h>
#include <ipc4/pipeline.h>
#include <ipc4/module.h>
#include <ipc4/error_status.h>
#include <sof/tlv.h>

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <sof/debug/telemetry/telemetry.h>
#include <sof/debug/telemetry/performance_monitor.h>
#include <sof/schedule/ll_schedule.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/kernel.h>

/* The IPC4 helpers that run in kernel mode are in src/kernel/ipc/ipc4/helper-kernel.c */

LOG_MODULE_DECLARE(ipc_user, CONFIG_SOF_LOG_LEVEL);

void ipc_build_stream_posn(struct sof_ipc_stream_posn *posn, uint32_t type,
			   uint32_t id)
{
	memset(posn, 0, sizeof(*posn));
}

void ipc_build_comp_event(struct sof_ipc_comp_event *event, uint32_t type,
			  uint32_t id)
{
}

#if CONFIG_LIBRARY
unsigned char *ipc4_get_comp_new_data(void)
{
	struct ipc *ipc = ipc_get();
	unsigned char *data = (unsigned char *)ipc->comp_data +
		sizeof(struct ipc4_module_init_instance);

	return data;
}
#else
__cold unsigned char *ipc4_get_comp_new_data(void)
{
	assert_can_be_cold();

	return (unsigned char *)MAILBOX_HOSTBOX_BASE;
}
#endif /* CONFIG_LIBRARY */

__cold int ipc4_comp_new_config(struct comp_ipc_config *ipc_config,
				const struct ipc4_module_init_instance *module_init)
{
	uint32_t comp_id = IPC4_COMP_ID(module_init->primary.r.module_id,
					module_init->primary.r.instance_id);

	assert_can_be_cold();

	if (ipc4_get_comp_dev(comp_id)) {
		LOG_ERR("comp 0x%x exists", comp_id);
		return -EEXIST;
	}

	if (module_init->extension.r.core_id >= CONFIG_CORE_COUNT) {
		LOG_ERR("ipc: comp->core = %u", (uint32_t)module_init->extension.r.core_id);
		return -EINVAL;
	}

	memset(ipc_config, 0, sizeof(*ipc_config));
	ipc_config->id = comp_id;
	ipc_config->pipeline_id = module_init->extension.r.ppl_instance_id;
	ipc_config->core = module_init->extension.r.core_id;
	ipc_config->ppl_core = ipc_config->core;
	ipc_config->ipc_config_size = module_init->extension.r.param_block_size * sizeof(uint32_t);
	ipc_config->ipc_extended_init = module_init->extension.r.extended_init;
	if (ipc_config->ipc_config_size > MAILBOX_HOSTBOX_SIZE) {
		LOG_ERR("IPC payload size %u too big for the message window",
		       ipc_config->ipc_config_size);
		return -ENOSPC;
	}

	if (!module_init->extension.r.proc_domain) {
		ipc_config->proc_domain = COMP_PROCESSING_DOMAIN_LL;
	} else if (IS_ENABLED(CONFIG_ZEPHYR_DP_SCHEDULER)) {
		ipc_config->proc_domain = COMP_PROCESSING_DOMAIN_DP;
	} else {
		LOG_ERR("ipc: DP scheduling is disabled, cannot create comp 0x%x", comp_id);
		return -EINVAL;
	}

	/* Reject a module naming a non-existent parent pipeline: otherwise
	 * dev->pipeline stays NULL and a later init path (e.g. the copier)
	 * dereferences it. IPC4_INVALID_PIPELINE_ID is exempt - it marks base FW
	 * modules with no parent pipeline. IPC_COMP_ALL: the pipeline may run on a
	 * different core than this module.
	 */
	if (ipc_config->pipeline_id != IPC4_INVALID_PIPELINE_ID) {
		struct ipc_comp_dev *ppl = ipc_get_comp_by_ppl_id(ipc_get(), COMP_TYPE_PIPELINE,
								  ipc_config->pipeline_id,
								  IPC_COMP_ALL);

		if (!ppl) {
			LOG_ERR("comp 0x%x: parent pipeline %u does not exist", comp_id,
			       (uint32_t)ipc_config->pipeline_id);
			return -EINVAL;
		}

		/* Without cross-core streams a stream is processed entirely on a
		 * single core, so a module cannot live on another core than its
		 * pipeline. With user-space LL, only DP modules can run on another
		 * core: an LL module would need an own LL task on that core, which
		 * is set up by the IDC handlers in kernel mode only.
		 */
		if (ppl->core != ipc_config->core &&
		    (!IS_ENABLED(CONFIG_CROSS_CORE_STREAM) ||
		     (IS_ENABLED(CONFIG_SOF_USERSPACE_LL) &&
		      ipc_config->proc_domain != COMP_PROCESSING_DOMAIN_DP))) {
			LOG_ERR(
			       "comp 0x%x: core %u != pipeline %u core %u, not supported",
			       comp_id, (uint32_t)ipc_config->core,
			       (uint32_t)ipc_config->pipeline_id, (uint32_t)ppl->core);
			return -EINVAL;
		}

		ipc_config->ppl_core = ppl->core;
	}

	return 0;
}

#ifdef CONFIG_SOF_USERSPACE_LL
/**
 * comp_new_ipc4_user - Create component in user-space IPC thread context.
 *
 * Called from the user-space IPC thread. Receives a pre-resolved driver
 * pointer from the kernel handler. Performs IPC4 message parsing, HOSTBOX
 * data read, and calls drv->ops.create() in user-space context.
 *
 * @param ipc4 IPC4 message request (reconstructed from ipc_user pri/ext words)
 * @param drv  Component driver resolved by kernel via ipc4_get_comp_drv()
 * @return Created component device, or NULL on failure
 */
__cold struct comp_dev *comp_new_ipc4_user(struct ipc4_message_request *ipc4,
					   const struct comp_driver *drv)
{
	struct ipc4_module_init_instance module_init;
	struct comp_ipc_config ipc_config;
	struct comp_dev *dev;
	unsigned char *data;

	assert_can_be_cold();

	int ret = memcpy_s(&module_init, sizeof(module_init), ipc4, sizeof(*ipc4));

	if (ret < 0)
		return NULL;

	ret = ipc4_comp_new_config(&ipc_config, &module_init);
	if (ret < 0)
		return NULL;

#ifdef CONFIG_DCACHE_LINE_SIZE
	if (!IS_ENABLED(CONFIG_LIBRARY))
		sys_cache_data_invd_range(
			(__sparse_force void __sparse_cache *)MAILBOX_HOSTBOX_BASE,
			ROUND_UP(ipc_config.ipc_config_size,
				 CONFIG_DCACHE_LINE_SIZE));
#endif
	data = ipc4_get_comp_new_data();

	if (drv->type == SOF_COMP_MODULE_ADAPTER) {
		const struct ipc_config_process spec = {
			.data = data,
			.size = ipc_config.ipc_config_size,
		};

		dev = drv->ops.create(drv, &ipc_config, &spec);
	} else {
		dev = drv->ops.create(drv, &ipc_config, data);
	}
	if (!dev)
		return NULL;

	sys_dlist_init(&dev->bsource_list);
	sys_dlist_init(&dev->bsink_list);

	return dev;
}
#endif /* CONFIG_SOF_USERSPACE_LL */

/* Called from ipc4_set_pipeline_state(), so cannot be cold */
struct ipc_comp_dev *ipc_get_comp_by_ppl_id(struct ipc *ipc, uint16_t type,
					    uint32_t ppl_id,
					    uint32_t ignore_remote)
{
	struct ipc_comp_dev *icd;
	sys_dnode_t *clist;

	SYS_DLIST_FOR_EACH_NODE(&ipc->comp_list, clist) {
		icd = container_of(clist, struct ipc_comp_dev, list);
		if (icd->type != type)
			continue;

		/* For IPC4, ipc_comp_dev.id field is equal to Pipeline ID
		 * in case of type COMP_TYPE_PIPELINE - can check directly here
		 */
		if (type == COMP_TYPE_PIPELINE) {
			if (icd->id == ppl_id)
				return icd;
		} else {
			if ((!cpu_is_me(icd->core)) && ignore_remote)
				continue;
			if (ipc_comp_pipe_id(icd) == ppl_id)
				return icd;
		}
	}
	return NULL;
}

/*
 * This function currently only decodes the payload and prints out
 * data it finds, but it does not store it anywhere.
 */
__cold static int ipc4_create_pipeline_payload_decode(char *data,
						      struct create_pipeline_params *pparams)
{
	const struct ipc4_pipeline_ext_payload *hdr =
		(struct ipc4_pipeline_ext_payload *)data;
	const struct ipc4_pipeline_ext_object *obj;
#ifdef CONFIG_DCACHE_LINE_SIZE
	size_t cache_line_size = CONFIG_DCACHE_LINE_SIZE;
	size_t hdr_cache_size = ROUND_UP(sizeof(*hdr), cache_line_size);
#endif
	bool last_object;
	size_t size;

#ifdef CONFIG_DCACHE_LINE_SIZE
	if (!IS_ENABLED(CONFIG_LIBRARY))
		sys_cache_data_invd_range((__sparse_force void __sparse_cache *)data,
					  hdr_cache_size);
#endif
	size = hdr->payload_words * sizeof(uint32_t);
	last_object = !hdr->data_obj_array;

	if (size < sizeof(*hdr)) {
		LOG_ERR("Payload size too small: %u : %#x", hdr->payload_words,
		       *((uint32_t *)hdr));
		return -EINVAL;
	}
	if (size > MAILBOX_HOSTBOX_SIZE) {
		LOG_ERR("Payload size too large: %u : %#x", hdr->payload_words,
		       *((uint32_t *)hdr));
		return -EINVAL;
	}
	LOG_INF("payload size %u array %u: %#x", hdr->payload_words, hdr->data_obj_array,
		*((uint32_t *)hdr));

#ifdef CONFIG_DCACHE_LINE_SIZE
	if (!IS_ENABLED(CONFIG_LIBRARY) && ROUND_UP(size, cache_line_size) > hdr_cache_size)
		sys_cache_data_invd_range((__sparse_force void __sparse_cache *)
					  ((char *)data + hdr_cache_size),
					  ROUND_UP(size, cache_line_size) - hdr_cache_size);
#endif

	obj = (const struct ipc4_pipeline_ext_object *)(hdr + 1);
	while (!last_object) {
		const struct ipc4_pipeline_ext_object *next_obj;

		/* Check if there is space for the object header */
		if ((char *)(obj + 1) - data > size) {
			LOG_ERR("obj header overflow, %u > %zu",
			       (char *)(obj + 1) - data, size);
			return -EINVAL;
		}

		/* Calculate would be next object position and check if current object fits */
		next_obj = (const struct ipc4_pipeline_ext_object *)
			(((const uint32_t *)(obj + 1)) + obj->object_words);
		if ((char *)next_obj - data > size) {
			LOG_ERR("object size overflow, %u > %zu",
			       (char *)next_obj - data, size);
			return -EINVAL;
		}

		switch (obj->object_id) {
		case IPC4_GLB_PIPE_EXT_OBJ_ID_MEM_DATA:
		{
			/* Get mem_data struct that follows the obj struct */
			const struct ipc4_pipeline_ext_obj_mem_data *mem_data =
				(const struct ipc4_pipeline_ext_obj_mem_data *)(obj + 1);

			if (obj->object_words * sizeof(uint32_t) < sizeof(*mem_data)) {
				LOG_ERR("mem_data object does not fit %zu < %zu",
				       obj->object_words * sizeof(uint32_t), sizeof(*mem_data));
				break;
			}
			pparams->mem_data = mem_data;
			LOG_INF(
				"init_ext_obj_mem_data domain %u stack %u heap %u",
				mem_data->domain_id, mem_data->stack_bytes,
				mem_data->heap_bytes);
			break;
		}
		default:
			LOG_WRN("Unknown ext init object id %u of %u words",
				obj->object_id, obj->object_words);
		}
		/* Read the last object flag from obj header */
		last_object = obj->last_object;
		/* Move to next object */
		obj = next_obj;
	}

	return 0;
}

__cold static int ipc4_create_pipeline(struct ipc4_pipeline_create *pipe_desc,
				       struct create_pipeline_params *pparams)
{
	struct ipc_comp_dev *ipc_pipe;
	struct pipeline *pipe;
	struct ipc *ipc = ipc_get();
	struct k_heap *heap = sof_sys_user_heap_get();

	assert_can_be_cold();

	/* check whether pipeline id is already taken or in use */
	ipc_pipe = ipc_get_pipeline_by_id(ipc, pipe_desc->primary.r.instance_id);
	if (ipc_pipe) {
		LOG_ERR("ipc: comp id is already taken, pipe_desc->instance_id = %u",
		       (uint32_t)pipe_desc->primary.r.instance_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	/* create the pipeline */
	pipe = pipeline_new(heap, pipe_desc->primary.r.instance_id,
			    pipe_desc->primary.r.ppl_priority, 0, pparams);
	if (!pipe) {
		LOG_ERR("ipc: pipeline_new() failed");
		return IPC4_OUT_OF_MEMORY;
	}

	pipe->time_domain = SOF_TIME_DOMAIN_TIMER;
	pipe->period = LL_TIMER_PERIOD_US;

	/* sched_id is set in FW so initialize it to a invalid value */
	pipe->sched_id = 0xFFFFFFFF;

	pipe->core = pipe_desc->extension.r.core_id;

	/* allocate the IPC pipeline container */
	ipc_pipe = sof_heap_alloc(heap, SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
				  sizeof(struct ipc_comp_dev), 0);
	if (!ipc_pipe) {
		pipeline_free(pipe);
		return IPC4_OUT_OF_MEMORY;
	}
	memset(ipc_pipe, 0, sizeof(*ipc_pipe));

	ipc_pipe->pipeline = pipe;
	ipc_pipe->type = COMP_TYPE_PIPELINE;
	ipc_pipe->id = pipe_desc->primary.r.instance_id;
	ipc_pipe->core = pipe_desc->extension.r.core_id;
	ipc_pipe->pipeline->attributes = pipe_desc->extension.r.attributes;

	/* add new pipeline to the list */
	sys_dlist_append(&ipc->comp_list, &ipc_pipe->list);
	telemetry_notify_pipeline_change();

	return IPC4_SUCCESS;
}

#if CONFIG_LIBRARY
static inline char *ipc4_get_pipe_create_data(void)
{
	struct ipc *ipc = ipc_get();
	char *data = (char *)ipc->comp_data + sizeof(struct ipc4_pipeline_create);

	return data;
}
#else
__cold static inline char *ipc4_get_pipe_create_data(void)
{
	assert_can_be_cold();

	return (char *)MAILBOX_HOSTBOX_BASE;
}
#endif

/* Only called from ipc4_new_pipeline(), which is __cold */
__cold int ipc_pipeline_new(struct ipc *ipc, ipc_pipe_new *_pipe_desc)
{
	struct ipc4_pipeline_create *pipe_desc = ipc_from_pipe_new(_pipe_desc);
	struct create_pipeline_params pparams = { 0 };
	bool valid_pparams = false;
	assert_can_be_cold();

	LOG_DBG("ipc: pipeline id = %u", (uint32_t)pipe_desc->primary.r.instance_id);

	if (pipe_desc->extension.r.core_id >= CONFIG_CORE_COUNT) {
		LOG_ERR("invalid pipeline core ID: %u",
		       (uint32_t)pipe_desc->extension.r.core_id);
		return IPC4_INVALID_CORE_ID;
	}

	/* pass IPC to target core */
	if (!cpu_is_me(pipe_desc->extension.r.core_id))
		return ipc4_process_on_core(pipe_desc->extension.r.core_id, false);

	if (pipe_desc->extension.r.payload) {
		char *data;
		int ret;

		data = ipc4_get_pipe_create_data();

		ret = ipc4_create_pipeline_payload_decode(data, &pparams);
		if (ret == 0)
			valid_pparams = true;
	}

	return ipc4_create_pipeline(pipe_desc, valid_pparams ? &pparams : NULL);
}

/* frees a module on another core, from the IPC user thread with user-space LL */
__cold int ipc_comp_free_remote(struct comp_dev *dev)
{
	struct idc_msg msg = { IDC_MSG_FREE, IDC_MSG_FREE_EXT(dev->ipc_config.id),
		dev->ipc_config.core,};

	assert_can_be_cold();

	return idc_send_msg(&msg, IDC_BLOCKING);
}

__cold static int ipc_pipeline_module_free(uint32_t pipeline_id, uint32_t ppl_core)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *icd;
	int ret;

	assert_can_be_cold();

	icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_COMPONENT, pipeline_id, IPC_COMP_ALL);
	if (!icd)
		return IPC4_SUCCESS;

#ifdef CONFIG_SOF_USERSPACE_LL
	/*
	 * Lock the pipeline core's LL scheduler. Not the core of the first
	 * module, which can be a remote one: freeing a remote module takes
	 * the LL lock of its core on that core.
	 */
	user_ll_lock_sched(ppl_core);
#endif

	while (icd) {
		struct comp_buffer *buffer;
		struct comp_buffer *safe;

		/* free sink buffer allocated by current component in bind function */
		comp_dev_for_each_consumer_safe(icd->cd, buffer, safe) {
			pipeline_disconnect(icd->cd, buffer, PPL_CONN_DIR_COMP_TO_BUFFER);
			struct comp_dev *sink = comp_buffer_get_sink_component(buffer);

			/* free the buffer only when the sink module has also been disconnected */
			if (!sink)
				buffer_free(buffer);
		}

		/* free source buffer allocated by current component in bind function */
		comp_dev_for_each_producer_safe(icd->cd, buffer, safe) {
			pipeline_disconnect(icd->cd, buffer, PPL_CONN_DIR_BUFFER_TO_COMP);
			struct comp_dev *source = comp_buffer_get_source_component(buffer);

			/* free the buffer only when the source module has also been disconnected */
			if (!source)
				buffer_free(buffer);
		}

		if (!cpu_is_me(icd->core))
			ret = ipc_comp_free_remote(icd->cd);
		else
			ret = ipc_comp_free(ipc, icd->id);

		if (ret) {
#ifdef CONFIG_SOF_USERSPACE_LL
			user_ll_unlock_sched(ppl_core);
#endif
			return IPC4_INVALID_RESOURCE_STATE;
		}

		icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_COMPONENT, pipeline_id, IPC_COMP_ALL);
	}

#ifdef CONFIG_SOF_USERSPACE_LL
	user_ll_unlock_sched(ppl_core);
#endif

	return IPC4_SUCCESS;
}

/* Only called from ipc4_delete_pipeline(), which is __cold */
__cold int ipc_pipeline_free(struct ipc *ipc, uint32_t comp_id)
{
	struct ipc_comp_dev *ipc_pipe;
	int ret;

	assert_can_be_cold();

	/* check whether pipeline exists */
	ipc_pipe = ipc_get_pipeline_by_id(ipc, comp_id);
	if (!ipc_pipe)
		return IPC4_INVALID_RESOURCE_ID;

	/* Pass IPC to target core */
	if (!cpu_is_me(ipc_pipe->core))
		return ipc4_process_on_core(ipc_pipe->core, false);

	ret = ipc_pipeline_module_free(ipc_pipe->pipeline->pipeline_id, ipc_pipe->core);
	if (ret != IPC4_SUCCESS) {
		LOG_ERR("module free () failed");
		return ret;
	}

	/* Unlink from ipc->comp_list before freeing pipeline so concurrent
	 * readers never observe a freed pipeline pointer.
	 */
	struct pipeline *pipe = ipc_pipe->pipeline;

	ipc_pipe->pipeline = NULL;
	sys_dlist_remove(&ipc_pipe->list);

	/* free buffer, delete all tasks and free pipeline */
	ret = pipeline_free(pipe);
	if (ret < 0) {
		LOG_ERR("pipeline_free() failed");
		sof_heap_free(sof_sys_user_heap_get(), ipc_pipe);
		return IPC4_INVALID_RESOURCE_STATE;
	}

	sof_heap_free(sof_sys_user_heap_get(), ipc_pipe);
	telemetry_notify_pipeline_change();

	return IPC4_SUCCESS;
}

__cold static struct comp_buffer *ipc4_create_buffer(struct comp_dev *src, bool cross_core,
						bool is_shared, uint32_t buf_size,
						uint32_t src_queue, uint32_t dst_queue,
						struct mod_alloc_ctx *alloc)
{
	struct sof_ipc_buffer ipc_buf;

	assert_can_be_cold();

	memset(&ipc_buf, 0, sizeof(ipc_buf));
	ipc_buf.size = buf_size;
	ipc_buf.comp.id = IPC4_COMP_ID(src_queue, dst_queue);
	ipc_buf.comp.pipeline_id = src->ipc_config.pipeline_id;

	/* The buffer belongs to the core on which it is created. For a same-core bind
	 * ipc4_process_on_core() has already migrated us to the src core (== dst core),
	 * while a cross-core bind is always processed on the primary core. cpu_get_id()
	 * is privileged and so avoided here.
	 */
	ipc_buf.comp.core = cross_core ? PLATFORM_PRIMARY_CORE_ID : src->ipc_config.core;
	__ASSERT_NO_MSG(IS_ENABLED(CONFIG_SOF_USERSPACE_LL) || ipc_buf.comp.core == cpu_get_id());

#if CONFIG_PIPELINE_2_0
	if (!buf_size) {
		struct comp_buffer *buffer = buffer_alloc_empty(alloc, 0, is_shared);

		if (buffer) {
			buffer->stream.runtime_stream_params.id = ipc_buf.comp.id;
			buffer->stream.runtime_stream_params.pipeline_id = ipc_buf.comp.pipeline_id;
			buffer->core = ipc_buf.comp.core;
		}
		return buffer;
	}
#endif

	return buffer_new(alloc, &ipc_buf, is_shared);
}

#if CONFIG_CROSS_CORE_STREAM
/*
 * Disabling interrupts to block next LL cycle works much faster comparing using
 * of condition variable and mutex. Since same core binding is the most typical
 * case, let's use slower cond_var blocking mechanism only for not so typical
 * cross-core binding.
 *
 * Note, disabling interrupts to block LL for cross-core binding case will not work
 * as .bind() handlers are called on corresponding cores using IDC tasks. IDC requires
 * interrupts to be enabled. Only disabling timer interrupt instead of all interrupts
 * might work. However, as CPU could go to some power down mode while waiting for
 * blocking IDC call response, it's not clear how safe is to assume CPU can wakeup
 * without timer interrupt. It depends on blocking IDC waiting implementation. That
 * is why additional cond_var mechanism to block LL was introduced which does not
 * disable any interrupts.
 */

#if CONFIG_SOF_USERSPACE_LL
/*
 * Cores, whose LL threads can access the two modules or the buffer between
 * them: the cores of the modules and of their pipelines. The pipeline core
 * differs from the module core for DP modules on another core.
 */
__cold static uint32_t ll_block_cores(struct comp_dev *src, struct comp_dev *dst)
{
	assert_can_be_cold();

	return BIT(src->ipc_config.core) | BIT(dst->ipc_config.core) |
	       BIT(comp_ppl_core(src)) | BIT(comp_ppl_core(dst));
}

/*
 * The LL thread holds its scheduler lock for the whole LL cycle, so taking
 * the lock both blocks the next cycle and waits for the current one to
 * finish. Take the locks in ascending core order to avoid deadlocks.
 *
 * Remote bind / unbind requests are sent to the other cores, while holding
 * the locks. Reserve their cross-core request slots first: a request from
 * an LL thread, in flight to such a core, may need one of the locks.
 */
__cold static void ll_lock_cores(uint32_t cores)
{
	int core;

	assert_can_be_cold();

	ipc_user_xcore_reserve(cores & ~BIT(cpu_get_id()));

	for (core = 0; core < CONFIG_CORE_COUNT; core++)
		if (cores & BIT(core))
			user_ll_lock_sched(core);
}

__cold static void ll_unlock_cores(uint32_t cores)
{
	int core;

	assert_can_be_cold();

	for (core = CONFIG_CORE_COUNT - 1; core >= 0; core--)
		if (cores & BIT(core))
			user_ll_unlock_sched(core);

	ipc_user_xcore_release(cores & ~BIT(cpu_get_id()));
}

#define ll_block(src, dst, flags) \
	do { \
		ll_lock_cores(ll_block_cores(src, dst)); \
		ARG_UNUSED(flags); \
	} while (0)

#define ll_unblock(src, dst, flags) \
	do { \
		ll_unlock_cores(ll_block_cores(src, dst)); \
		ARG_UNUSED(flags); \
	} while (0)
#else
#define ll_block(src, dst, flags) \
	do { \
		if ((src)->ipc_config.core != (dst)->ipc_config.core) \
			domain_block(sof_get()->platform_timer_domain); \
		else \
			(flags) = ll_sch_lock((src)->ipc_config.core); \
	} while (0)

#define ll_unblock(src, dst, flags) \
	do { \
		if ((src)->ipc_config.core != (dst)->ipc_config.core) \
			domain_unblock(sof_get()->platform_timer_domain); \
		else \
			ll_sch_unlock((src)->ipc_config.core, flags); \
	} while (0)
#endif /* CONFIG_SOF_USERSPACE_LL */

/* Calling both ll_block() and ll_wait_finished_on_core() makes sure LL will not start its
 * next cycle and its current cycle on specified core has finished.
 */
__cold static int ll_wait_finished_on_core(struct comp_dev *dev)
{
#if CONFIG_SOF_USERSPACE_LL
	/* ll_block() has already waited for the LL cycle to finish */
	return 0;
#else
	/* To make sure (blocked) LL has finished its current cycle, it is
	 * enough to send any blocking IDC to the core. Since IDC task has lower
	 * priority then LL thread and cannot preempt it, execution of IDC task
	 * happens when LL thread is not active waiting for its next cycle.
	 */

	int ret;
	struct ipc4_base_module_cfg dummy;

	assert_can_be_cold();

	if (cpu_is_me(dev->ipc_config.core))
		return 0;

	/* Any blocking IDC that does not change component state could be utilized */
	ret = comp_ipc4_get_attribute_remote(dev, COMP_ATTR_BASE_CONFIG, &dummy);
	if (ret < 0) {
		LOG_ERR("comp_ipc4_get_attribute_remote() failed for module %#x",
		       dev_comp_id(dev));
		return ret;
	}

	return 0;
#endif
}

#else /* CONFIG_CROSS_CORE_STREAM */

/* note: cross-core streams are disabled so src and dst are on the same core */
#define ll_block(src, dst, flags)	((flags) = ll_sch_lock((src)->ipc_config.core))
#define ll_unblock(src, dst, flags)	ll_sch_unlock((src)->ipc_config.core, flags)

#endif /* CONFIG_CROSS_CORE_STREAM */

/* Only called from ipc4_bind_module_instance(), which is __cold */
#if CONFIG_ZEPHYR_DP_SCHEDULER && CONFIG_PIPELINE_2_0
/*
 * Check whether an LL component uses the Sink/Source API exclusively so it can
 * bind directly to a DP module's ring_buffer without a primary comp_buffer
 * payload or per-tick shadow copy in module_adapter_copy_ring_buffers().
 */
static bool ipc4_ll_comp_supports_direct_ring_buffer(const struct comp_dev *ll)
{
	if (!ll || !ll->drv || ll->ipc_config.proc_domain != COMP_PROCESSING_DOMAIN_LL)
		return false;

	if (ll->drv->type != SOF_COMP_MODULE_ADAPTER)
		return false;

	/* Copiers (host/DAI/IPC/generic) access comp_buffer->stream directly */
	if (ll->drv->adapter_ops && ll->drv->adapter_ops->endpoint_ops)
		return false;

	switch (ll->ipc_config.type) {
	case SOF_COMP_HOST:
	case SOF_COMP_DAI:
	case SOF_COMP_KPB:
	case SOF_COMP_SMART_AMP:
		return false;
	default:
		return true;
	}
}
#endif

__cold int ipc4_comp_connect(struct ipc *ipc, const struct ipc4_module_bind_unbind *bu)
{
	struct bind_info bind_data;
	struct comp_buffer *buffer;
	struct comp_dev *source;
	struct comp_dev *sink;
	struct ipc4_base_module_cfg source_src_cfg;
	struct ipc4_base_module_cfg sink_src_cfg;
	uint32_t flags = 0;
	uint32_t ibs = 0;
	uint32_t obs = 0;
	uint32_t buf_size;
	int src_id, sink_id;
	int ret;

	assert_can_be_cold();

	src_id = IPC4_COMP_ID(bu->primary.r.module_id, bu->primary.r.instance_id);
	sink_id = IPC4_COMP_ID(bu->extension.r.dst_module_id, bu->extension.r.dst_instance_id);
	source = ipc4_get_comp_dev(src_id);
	sink = ipc4_get_comp_dev(sink_id);

	if (!source || !sink) {
		LOG_ERR("failed to find src %x, or dst %x", src_id, sink_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	struct mod_alloc_ctx *alloc;

#if CONFIG_ZEPHYR_DP_SCHEDULER
	bool src_is_dp = source->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP;
	bool sink_is_dp = sink->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP;
#ifdef CONFIG_DP_TO_DP_BIND
	bool dp_to_dp = src_is_dp && sink_is_dp;
#else
	if (src_is_dp && sink_is_dp) {
		LOG_ERR("DP to DP binding is not supported: can't bind %x to %x",
			src_id, sink_id);
		return IPC4_INVALID_REQUEST;
	}
#endif
	struct comp_dev *dp;

	if (sink_is_dp)
		dp = sink;
	else if (src_is_dp)
		dp = source;
	else
		dp = NULL;

	alloc = dp && dp->mod ? dp->mod->priv.resources.alloc : NULL;

#if CONFIG_SOF_USERSPACE_APPLICATION
	/*
	 * The buffers of a DP module come from its region. Once its pipeline is
	 * complete, only the interim heap of the region is left, which only the
	 * DP thread uses: refuse binds to a DP module in a completed pipeline.
	 * DP-to-DP binds allocate their own dedicated shared vregion, so they
	 * do not allocate from either DP module's region.
	 * This can run on another core than the pipeline, so do not read its
	 * cached state but the flag in the coherent module memory.
	 */
	if (dp && dp->mod && dp->mod->priv.resources.interim
#ifdef CONFIG_DP_TO_DP_BIND
	    && !dp_to_dp
#endif
	    ) {
		LOG_ERR("can't bind %x to %x: DP module pipeline %u already complete",
		       src_id, sink_id, dp->ipc_config.pipeline_id);
		return IPC4_INVALID_REQUEST;
	}
#endif
#else /* CONFIG_ZEPHYR_DP_SCHEDULER */
	alloc = NULL;
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

#ifdef CONFIG_SOF_USERSPACE_LL
	if (!alloc)
		alloc = ipc->ll_alloc;
#endif
	bool cross_core_bind = source->ipc_config.core != sink->ipc_config.core;
	/*
	 * The buffers must be shared, if LL threads of different cores access
	 * them. Besides the module cores, these include the pipeline cores: the
	 * LL thread of the pipeline core copies the data between the buffer
	 * and the queue of a DP module on another core.
	 */
	uint32_t cores = BIT(source->ipc_config.core) | BIT(sink->ipc_config.core) |
			 BIT(comp_ppl_core(source)) | BIT(comp_ppl_core(sink));
	bool shared_buffer = (cores & (cores - 1)) != 0;

#if !CONFIG_CROSS_CORE_STREAM
	/* reject early: the remote attribute/bind calls below are privileged */
	if (cross_core_bind) {
		LOG_ERR("Cross-core binding is disabled: can't bind %x to %x",
		       src_id, sink_id);
		return IPC4_INVALID_REQUEST;
	}
#endif

	/* If both components are on same core -- process IPC on that core,
	 * otherwise stay on core 0
	 */
	if (!cpu_is_me(source->ipc_config.core) && !cross_core_bind)
		return ipc4_process_on_core(source->ipc_config.core, false);

	if (source->drv->type == SOF_COMP_MODULE_ADAPTER) {
		struct processing_module *srcmod = comp_mod(source);
		struct module_config *srccfg = &srcmod->priv.cfg;

		/* get obs from the base config extension if the src queue ID is non-zero */
		if (bu->extension.r.src_queue && bu->extension.r.src_queue < srccfg->nb_output_pins)
			obs = srccfg->output_pins[bu->extension.r.src_queue].obs;
	}

	/* get obs from base config if src queue ID is 0 or if base config extn is missing */
	if (!obs) {
		/* these might call comp_ipc4_get_attribute_remote() if necessary */
		ret = comp_get_attribute(source, COMP_ATTR_BASE_CONFIG, &source_src_cfg);

		if (ret < 0) {
			LOG_ERR("failed to get base config for src module %#x",
			       dev_comp_id(source));
			return IPC4_FAILURE;
		}
		obs = source_src_cfg.obs;
	}

	if (sink->drv->type == SOF_COMP_MODULE_ADAPTER) {
		struct processing_module *dstmod = comp_mod(sink);
		struct module_config *dstcfg = &dstmod->priv.cfg;

		/* get ibs from the base config extension if the sink queue ID is non-zero */
		if (bu->extension.r.dst_queue && bu->extension.r.dst_queue < dstcfg->nb_input_pins)
			ibs = dstcfg->input_pins[bu->extension.r.dst_queue].ibs;
	}
	/* get ibs from base config if sink queue ID is 0 or if base config extn is missing */
	if (!ibs) {
		ret = comp_get_attribute(sink, COMP_ATTR_BASE_CONFIG, &sink_src_cfg);
		if (ret < 0) {
			LOG_ERR("failed to get base config for sink module %#x",
			       dev_comp_id(sink));
			return IPC4_FAILURE;
		}

		ibs = sink_src_cfg.ibs;
	}

#if CONFIG_ZEPHYR_DP_SCHEDULER
	struct processing_module *srcmod = comp_mod(source);
	struct processing_module *dstmod = comp_mod(sink);
	uint32_t rb_in_size = 0;
	uint32_t rb_out_size = 0;
#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
	struct vregion *dp_vreg = NULL;
	bool src_vreg_mapped = false;
	bool dst_vreg_mapped = false;
#endif

	if (src_is_dp || sink_is_dp) {
		struct module_data *src_module_data = srcmod ? &srcmod->priv : NULL;
		struct module_data *dst_module_data = dstmod ? &dstmod->priv : NULL;
		uint32_t dst_in_buff_size =
			dst_module_data ? dst_module_data->mpd.in_buff_size : 0;
		uint32_t src_out_buff_size =
			src_module_data ? src_module_data->mpd.out_buff_size : 0;

		rb_in_size = MAX(ibs, dst_in_buff_size);
		rb_out_size = MAX(obs, src_out_buff_size);
	}
#if CONFIG_PIPELINE_2_0
	bool direct_ll_dp = false;

	if (src_is_dp != sink_is_dp) {
		struct comp_dev *ll = src_is_dp ? sink : source;

		/*
		 * For DP -> LL, require both endpoints' pipelines to run on the
		 * same LL core so per-tick pacing budget updates stay LL-local.
		 */
		if (ipc4_ll_comp_supports_direct_ring_buffer(ll) &&
		    (!src_is_dp || comp_ppl_core(source) == comp_ppl_core(sink)))
			direct_ll_dp = true;
	}
#endif
#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */

	/* create a buffer
	 * in case of LL -> LL or legacy shadow-copy LL -> DP
	 *	The ibs / obs should be equal between components. However, some modules
	 *	(like kpb) produce different data sizes on output pins. Unfortunately, only
	 *	one ibs/obs can be specified in the modules configuration. To avoid creating
	 *	too small a buffer, we choose the maximum value between ibs and obs.
	 *
	 *	size = 2*max(obs of source module, ibs of destination module)
	 *	(obs and ibs is single buffer size)
	 * in case of legacy shadow-copy DP -> LL
	 *	size = 2*ibs of destination (LL) module. DP queue will handle obs of DP module
	 * in case of DP -> DP or direct LL <-> DP
	 *	data flows directly through the shared ring_buffer, so no primary stream
	 *	payload is allocated (buf_size = 0)
	 */
#if CONFIG_ZEPHYR_DP_SCHEDULER && CONFIG_PIPELINE_2_0
	if (direct_ll_dp)
		buf_size = 0;
	else
#endif
#ifdef CONFIG_DP_TO_DP_BIND
	if (dp_to_dp)
		buf_size = 0;
	else
#endif
	if (source->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL)
		buf_size = MAX(ibs, obs) * 2;
	else
		buf_size = ibs * 2;

#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
	if (dp_to_dp) {
		size_t max_ibs_obs = MAX(rb_in_size, rb_out_size);
		size_t meta_size = ROUND_UP(sizeof(struct mod_alloc_ctx), PLATFORM_DCACHE_ALIGN) +
				   ROUND_UP(sizeof(struct comp_buffer), PLATFORM_DCACHE_ALIGN) +
				   ROUND_UP(sizeof(struct ring_buffer), PLATFORM_DCACHE_ALIGN);
		size_t data_size;
		size_t vreg_size;
		uintptr_t vreg_start;
		uint32_t vreg_flags = IS_ENABLED(CONFIG_SOF_VREGION_USER_HEAP) ?
				      VREGION_FLAG_USER_HEAP : 0;

		if (!srcmod || !dstmod) {
			LOG_ERR("missing DP module descriptor for %#x -> %#x", src_id, sink_id);
			return IPC4_INVALID_RESOURCE_STATE;
		}

		if (max_ibs_obs > (SIZE_MAX - meta_size - PLATFORM_DCACHE_ALIGN) / 3) {
			LOG_ERR("DP-to-DP buffer size overflow for %#x -> %#x", src_id, sink_id);
			return IPC4_OUT_OF_MEMORY;
		}

		data_size = ROUND_UP(3 * max_ibs_obs, PLATFORM_DCACHE_ALIGN);
		vreg_size = meta_size + data_size;

		dp_vreg = vregion_create_map(&vreg_start, &vreg_size, vreg_flags);
		if (!dp_vreg) {
			LOG_ERR("failed to create shared DP vregion (%zu bytes) for %#x -> %#x",
				vreg_size, src_id, sink_id);
			return IPC4_OUT_OF_MEMORY;
		}

		alloc = vregion_user_alloc_coherent_align(dp_vreg, sizeof(*alloc), 0);
		if (!alloc) {
			LOG_ERR("failed to allocate shared DP alloc ctx for %#x -> %#x",
				src_id, sink_id);
			vregion_put(dp_vreg);
			return IPC4_OUT_OF_MEMORY;
		}

		memset(alloc, 0, sizeof(*alloc));
		alloc->vreg = dp_vreg;
	}
#endif

	buffer = ipc4_create_buffer(source, cross_core_bind, shared_buffer, buf_size,
				    bu->extension.r.src_queue, bu->extension.r.dst_queue, alloc);
	if (!buffer) {
		LOG_ERR("failed to allocate buffer to bind %#x to %#x", src_id, sink_id);
#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
		if (dp_vreg)
			vregion_put(dp_vreg);
#endif
		return IPC4_OUT_OF_MEMORY;
	}

#if CONFIG_ZEPHYR_DP_SCHEDULER
	if (alloc)
		vregion_get(alloc->vreg);
#endif

	/*
	 * set min_free_space and min_available in sink/src api of created buffer.
	 * buffer is connected like:
	 *	source_module -> (sink_ifc) BUFFER (source_ifc) -> sink_module
	 *
	 *	source_module needs to set its OBS (out buffer size)
	 *		as min_free_space in buffer's sink ifc
	 *	sink_module needs to set its IBS (input buffer size)
	 *		as min_available in buffer's source ifc
	 */
	sink_set_min_free_space(audio_buffer_get_sink(&buffer->audio_buffer), obs);
	source_set_min_available(audio_buffer_get_source(&buffer->audio_buffer), ibs);

#if CONFIG_ZEPHYR_DP_SCHEDULER
	struct ring_buffer *ring_buffer = NULL;

	if (src_is_dp || sink_is_dp) {
		bool is_shared = audio_buffer_is_shared(&buffer->audio_buffer);
		uint32_t buf_id = buf_get_id(buffer);

		/*
		 * Handle cases where the size of the ring buffer depends on the
		 * in_buff_size/out_buff_size advertised by the module. E.g. in the case of the
		 * compressed decoder module, the in/out_buff_size is determined during module
		 * init based on the decoder implementation. Also note that the size passed here
		 * is only for the ring buffer. The size of intermediate buffer created above is
		 * unchanged.
		 */
#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
		if (dp_vreg)
			ring_buffer = ring_buffer_create_ctx(alloc,
							     user_get_buffer_memory_region(dp->drv),
							     rb_in_size, rb_out_size,
							     is_shared, buf_id);
		else
#endif
			ring_buffer = ring_buffer_create(dp, rb_in_size, rb_out_size,
							 is_shared, buf_id);
		if (!ring_buffer) {
			buffer_free(buffer);
#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
			if (dp_vreg)
				vregion_put(dp_vreg);
#endif
			return IPC4_OUT_OF_MEMORY;
		}

#ifdef CONFIG_DP_TO_DP_BIND
		/*
		 * Keep the DP module vregion alive for the lifetime of this ring_buffer
		 * (dropped in ring_buffer_free()) since source and sink DP modules can be
		 * torn down independently.
		 */
		if (ring_buffer->audio_buffer.alloc &&
		    ring_buffer->audio_buffer.alloc->vreg)
			vregion_get(ring_buffer->audio_buffer.alloc->vreg);

		if (dp_to_dp) {
			/*
			 * DP-to-DP binding: both source and sink are DP modules.
			 * A single shared ring_buffer is attached on both sides
			 * of the comp_buffer, so source DP writes directly to it
			 * and sink DP reads directly from it without copying.
			 */
			audio_buffer_attach_secondary_buffer(&buffer->audio_buffer, true,
							     &ring_buffer->audio_buffer);
			audio_buffer_attach_secondary_buffer(&buffer->audio_buffer, false,
							     &ring_buffer->audio_buffer);

#if CONFIG_SOF_USERSPACE_APPLICATION
			if (dp_vreg) {
				ret = scheduler_dp_vregion_map(srcmod, dp_vreg);
				if (ret < 0) {
					LOG_ERR("failed to map shared DP vregion to src %#x: %d",
						src_id, ret);
					buffer_free(buffer);
					vregion_put(dp_vreg);
					return IPC4_FAILURE;
				}
				src_vreg_mapped = true;

				ret = scheduler_dp_vregion_map(dstmod, dp_vreg);
				if (ret < 0) {
					LOG_ERR("failed to map shared DP vregion to sink %#x: %d",
						sink_id, ret);
					scheduler_dp_vregion_unmap(srcmod, dp_vreg);
					buffer_free(buffer);
					vregion_put(dp_vreg);
					return IPC4_FAILURE;
				}
				dst_vreg_mapped = true;

				/*
				 * Release creator's initial reference; comp_buffer,
				 * ring_buffer, and both DP task records hold the rest.
				 */
				vregion_put(dp_vreg);
			}
#endif
		} else
#endif
#if CONFIG_PIPELINE_2_0
		if (direct_ll_dp) {
			/*
			 * Direct LL <-> DP binding: attach the ring_buffer on both sides
			 * of the metadata-only comp_buffer so the LL module accesses it
			 * directly via sof_sink / sof_source with no intermediate copy.
			 * On DP -> LL edges, enable per-LL-cycle pacing to preserve
			 * dp_startup_delay and 1x IBS consumption per LL tick.
			 */
			if (src_is_dp)
				ring_buffer_enable_ll_pacing(ring_buffer);

			audio_buffer_attach_secondary_buffer(&buffer->audio_buffer, true,
							     &ring_buffer->audio_buffer);
			audio_buffer_attach_secondary_buffer(&buffer->audio_buffer, false,
							     &ring_buffer->audio_buffer);

			LOG_INF("direct %s ring_buffer %#x -> %#x (%zu B)",
				src_is_dp ? "DP->LL" : "LL->DP", src_id, sink_id,
				ring_buffer->data_buffer_size);
		} else
#endif
		{
			/* legacy shadow-copy path for non-sink/source LL neighbors */
			audio_buffer_attach_secondary_buffer(&buffer->audio_buffer, dp == source,
							     &ring_buffer->audio_buffer);
		}
	}

#endif /* CONFIG_ZEPHYR_DP_SCHEDULER */
	/*
	 * Connect and bind the buffer to both source and sink components with LL processing been
	 * blocked on corresponding core(s) to prevent IPC or IDC task getting preempted which
	 * could result in buffers being only half connected when a pipeline task gets executed.
	 */
	ll_block(source, sink, flags);

#if CONFIG_CROSS_CORE_STREAM
	if (cross_core_bind) {
		/* Make sure LL has finished on both cores */
		if (!cpu_is_me(source->ipc_config.core))
			if (ll_wait_finished_on_core(source) < 0)
				goto free;
		if (!cpu_is_me(sink->ipc_config.core))
			if (ll_wait_finished_on_core(sink) < 0)
				goto free;
	}
#endif

	ret = comp_buffer_connect(source, source->ipc_config.core, buffer,
				  PPL_CONN_DIR_COMP_TO_BUFFER);
	if (ret < 0) {
		LOG_ERR("failed to connect src %#x to internal buffer", src_id);
		goto free;
	}

	ret = comp_buffer_connect(sink, sink->ipc_config.core, buffer,
				  PPL_CONN_DIR_BUFFER_TO_COMP);
	if (ret < 0) {
		LOG_ERR("failed to connect internal buffer to sink %#x", sink_id);
		goto e_sink_connect;
	}

	/* these might call comp_ipc4_bind_remote() if necessary */
	bind_data.ipc4_data = bu;
	bind_data.bind_type = COMP_BIND_TYPE_SINK;
	bind_data.sink = audio_buffer_get_sink(&buffer->audio_buffer);
	ret = comp_bind(source, &bind_data);
	if (ret < 0)
		goto e_src_bind;

	bind_data.bind_type = COMP_BIND_TYPE_SOURCE;
	bind_data.source = audio_buffer_get_source(&buffer->audio_buffer);
	ret = comp_bind(sink, &bind_data);
	if (ret < 0)
		goto e_sink_bind;

	/* update direction for sink component if it is not set already */
	if (!sink->direction_set && source->direction_set) {
		sink->direction = source->direction;
		sink->direction_set = true;
	}

	/* update direction for source component if it is not set already */
	if (!source->direction_set && sink->direction_set) {
		source->direction = sink->direction;
		source->direction_set = true;
	}

	ll_unblock(source, sink, flags);

	return IPC4_SUCCESS;

e_sink_bind:
	/*
	 * The source is already bound. Disconnect first, as
	 * ipc4_comp_disconnect() does, so its unbind does not keep the
	 * buffer in the source's sinks[].
	 */
	pipeline_disconnect(sink, buffer, PPL_CONN_DIR_BUFFER_TO_COMP);
	pipeline_disconnect(source, buffer, PPL_CONN_DIR_COMP_TO_BUFFER);
	bind_data.bind_type = COMP_BIND_TYPE_SINK;
	bind_data.sink = audio_buffer_get_sink(&buffer->audio_buffer);
	comp_unbind(source, &bind_data);
	goto free;
e_src_bind:
	pipeline_disconnect(sink, buffer, PPL_CONN_DIR_BUFFER_TO_COMP);
e_sink_connect:
	pipeline_disconnect(source, buffer, PPL_CONN_DIR_COMP_TO_BUFFER);
free:
	ll_unblock(source, sink, flags);
#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
	if (dp_vreg) {
		if (dst_vreg_mapped)
			scheduler_dp_vregion_unmap(dstmod, dp_vreg);
		if (src_vreg_mapped)
			scheduler_dp_vregion_unmap(srcmod, dp_vreg);
	}
#endif
	buffer_free(buffer);
	return IPC4_INVALID_RESOURCE_STATE;
}

/* when both module instances are part of the same pipeline Unbind IPC would
 * be ignored since FW does not support changing internal topology of pipeline
 * during run-time. The only way to change pipeline topology is to delete the whole
 * pipeline and create it in modified form.
 */
/* Only called from ipc4_unbind_module_instance(), which is __cold */
__cold int ipc4_comp_disconnect(struct ipc *ipc, const struct ipc4_module_bind_unbind *bu)
{
	struct comp_buffer *buffer = NULL;
	struct comp_buffer *buf;
	struct comp_dev *src, *sink;
	uint32_t src_id, sink_id, buffer_id;
	uint32_t flags = 0;
	int ret, ret1;
	bool cross_core_unbind;
	struct bind_info unbind_data;

	assert_can_be_cold();

	src_id = IPC4_COMP_ID(bu->primary.r.module_id, bu->primary.r.instance_id);
	sink_id = IPC4_COMP_ID(bu->extension.r.dst_module_id, bu->extension.r.dst_instance_id);
	src = ipc4_get_comp_dev(src_id);
	sink = ipc4_get_comp_dev(sink_id);
	if (!src || !sink) {
		LOG_ERR("failed to find src %x, or dst %x", src_id, sink_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	cross_core_unbind = src->ipc_config.core != sink->ipc_config.core;

	/* Pass IPC to target core if both modules has the same target core,
	 * otherwise stay on core 0
	 */
	if (!cpu_is_me(src->ipc_config.core) && !cross_core_unbind)
		return ipc4_process_on_core(src->ipc_config.core, false);

	buffer_id = IPC4_COMP_ID(bu->extension.r.src_queue, bu->extension.r.dst_queue);
	comp_dev_for_each_consumer(src, buf) {
		bool found = buf_get_id(buf) == buffer_id;
		if (found) {
			buffer = buf;
			break;
		}
	}

	if (!buffer)
		return IPC4_INVALID_RESOURCE_ID;

	/*
	 * The buffer was located on the source's consumer list, but the sink was
	 * resolved solely from the host-supplied dst_module_id/dst_instance_id.
	 * Make sure the buffer is actually connected to that sink, otherwise an
	 * incorrect dst would leave the real sink bound to a buffer we are about
	 * to free, while unbinding an unrelated component instead.
	 */
	if (comp_buffer_get_sink_component(buffer) != sink) {
		LOG_ERR("buffer %#x is not connected to sink %#x", buffer_id, sink_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	/*
	 * Disconnect and unbind buffer from source/sink components and continue to free the buffer
	 * even in case of errors. Block LL processing during disconnect and unbinding to prevent
	 * IPC or IDC task getting preempted which could result in buffers being only half connected
	 * when a pipeline task gets executed.
	 */
	ll_block(src, sink, flags);

	if (cross_core_unbind) {
#if CONFIG_CROSS_CORE_STREAM
		/* Make sure LL has finished on both cores */
		if (!cpu_is_me(src->ipc_config.core))
			if (ll_wait_finished_on_core(src) < 0) {
				ll_unblock(src, sink, flags);
				return IPC4_FAILURE;
			}
		if (!cpu_is_me(sink->ipc_config.core))
			if (ll_wait_finished_on_core(sink) < 0) {
				ll_unblock(src, sink, flags);
				return IPC4_FAILURE;
			}
#else
		LOG_ERR("Cross-core binding is disabled");
		ll_unblock(src, sink, flags);
		return IPC4_FAILURE;
#endif /* CONFIG_CROSS_CORE_STREAM */
	}

	pipeline_disconnect(src, buffer, PPL_CONN_DIR_COMP_TO_BUFFER);
	pipeline_disconnect(sink, buffer, PPL_CONN_DIR_BUFFER_TO_COMP);
	/* these might call comp_ipc4_bind_remote() if necessary */
	unbind_data.ipc4_data = bu;
	unbind_data.bind_type = COMP_BIND_TYPE_SINK;
	unbind_data.sink = audio_buffer_get_sink(&buffer->audio_buffer);
	ret = comp_unbind(src, &unbind_data);

	unbind_data.bind_type = COMP_BIND_TYPE_SOURCE;
	unbind_data.source = audio_buffer_get_source(&buffer->audio_buffer);
	ret1 = comp_unbind(sink, &unbind_data);

	ll_unblock(src, sink, flags);

#if defined(CONFIG_DP_TO_DP_BIND) && CONFIG_SOF_USERSPACE_APPLICATION
	if (src->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP &&
	    sink->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP &&
	    buffer->audio_buffer.alloc && buffer->audio_buffer.alloc->vreg) {
		struct vregion *dp_vreg = buffer->audio_buffer.alloc->vreg;

		scheduler_dp_vregion_unmap(comp_mod(src), dp_vreg);
		scheduler_dp_vregion_unmap(comp_mod(sink), dp_vreg);
	}
#endif

	buffer_free(buffer);

	if (ret || ret1)
		return IPC4_INVALID_RESOURCE_ID;

	return IPC4_SUCCESS;
}

__cold static int ipc4_update_comps_direction(struct ipc *ipc, uint32_t ppl_id)
{
	struct ipc_comp_dev *icd;
	sys_dnode_t *clist;
	struct comp_buffer *src_buf;
	struct comp_dev *src_comp;

	assert_can_be_cold();

	SYS_DLIST_FOR_EACH_NODE(&ipc->comp_list, clist) {
		icd = container_of(clist, struct ipc_comp_dev, list);
		if (icd->type != COMP_TYPE_COMPONENT)
			continue;

		if (dev_comp_pipe_id(icd->cd) != ppl_id)
			continue;

		if (icd->cd->direction_set)
			continue;

		if (sys_dlist_is_empty(&icd->cd->bsource_list))
			continue;

		src_buf = comp_dev_get_first_data_producer(icd->cd);
		src_comp = comp_buffer_get_source_component(src_buf);

		/* The host may free a source module without unbinding it first, which
		 * leaves the buffer attached to this component without a source.
		 */
		if (!src_comp)
			return -EINVAL;

		if (src_comp->direction_set) {
			icd->cd->direction = src_comp->direction;
			icd->cd->direction_set = true;
			continue;
		}

		return -EINVAL;
	}
	return 0;
}

int ipc4_pipeline_complete(struct ipc *ipc, uint32_t comp_id, uint32_t cmd)
{
	struct ipc_comp_dev *ipc_pipe;
	int ret;

	ipc_pipe = ipc_get_pipeline_by_id(ipc, comp_id);
	if (!ipc_pipe)
		return -EINVAL;

	/* Pass IPC to target core */
	if (!cpu_is_me(ipc_pipe->core))
		return ipc_process_on_core(ipc_pipe->core, false);

	/* Note: SOF driver cares to bind modules one by one from input to output gateway, so
	 * direction is always assigned in bind phase. We do not expect this call change anything.
	 * OED driver does not guarantee this approach, hence some module may be bound inside
	 * pipeline w/o connection to gateway, so direction is not configured in binding phase.
	 * Need to update direction for such modules when pipeline is completed.
	 */
	if (cmd != SOF_IPC4_PIPELINE_STATE_RESET) {
		ret = ipc4_update_comps_direction(ipc, comp_id);
		if (ret < 0)
			return ret;
	}

	return ipc_pipeline_complete(ipc, comp_id);
}

struct comp_dev *ipc4_get_comp_dev(uint32_t comp_id)
{
	struct ipc_comp_dev *icd = ipc_get_comp_by_id(ipc_get(), comp_id);

	return icd ? icd->cd : NULL;
}
EXPORT_SYMBOL(ipc4_get_comp_dev);

__cold int ipc4_add_comp_dev_as(struct comp_dev *dev, uint32_t id, uint32_t core)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *icd;

	assert_can_be_cold();

	/* check id for duplicates */
	icd = ipc_get_comp_by_id(ipc, id);
	if (icd) {
		LOG_ERR("ipc: duplicate component ID");
		return IPC4_INVALID_RESOURCE_ID;
	}

	/* allocate the IPC component container */
	icd = sof_heap_alloc(sof_sys_user_heap_get(), SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
			     sizeof(struct ipc_comp_dev), 0);
	if (!icd) {
		LOG_ERR("alloc failed");
		return IPC4_OUT_OF_MEMORY;
	}
	memset(icd, 0, sizeof(*icd));

	icd->cd = dev;
	icd->type = COMP_TYPE_COMPONENT;
	icd->core = core;
	icd->id = id;

	LOG_DBG("add comp 0x%x", icd->id);
	/* add new component to the list */
	sys_dlist_append(&ipc->comp_list, &icd->list);
	telemetry_notify_pipeline_change();

	return IPC4_SUCCESS;
};

__cold int ipc4_add_comp_dev(struct comp_dev *dev)
{
	return ipc4_add_comp_dev_as(dev, dev->ipc_config.id, dev->ipc_config.core);
}

int ipc4_find_dma_config(struct ipc_config_dai *dai, uint8_t *data_buffer, uint32_t size)
{
#if CONFIG_ACE_VERSION_2_0_OR_LATER
	uint32_t *dma_config_id = GET_IPC_DMA_CONFIG_ID(data_buffer, size);

	if (*dma_config_id != GTW_DMA_CONFIG_ID)
		return IPC4_INVALID_REQUEST;

	dai->host_dma_config[0] = GET_IPC_DMA_CONFIG(data_buffer, size);
#endif
	return IPC4_SUCCESS;
}

#if CONFIG_COMP_CHAIN_DMA
/* Only called from ipc4_process_chain_dma(), which is __cold */
__cold int ipc4_chain_manager_create(const struct comp_driver *drv,
				     const struct ipc4_chain_dma *cdma)
{
	struct comp_dev *dev;

	assert_can_be_cold();

	if (!drv)
		return -EINVAL;

	dev = drv->ops.create(drv, NULL, cdma);
	if (!dev)
		return -EINVAL;

	/* differentiate instance by unique ids assignment */
	const uint32_t comp_id = IPC4_COMP_ID(cdma->primary.r.host_dma_id
					      + IPC4_MAX_MODULE_COUNT, 0);
	dev->ipc_config.id = comp_id;
	dev->ipc_config.pipeline_id = cdma->primary.r.host_dma_id + IPC4_MAX_MODULE_COUNT;

	return ipc4_add_comp_dev(dev);
}

/* Only called from ipc4_process_chain_dma(), which is __cold */
__cold int ipc4_chain_dma_state(struct comp_dev *dev, const struct ipc4_chain_dma *cdma)
{
	const bool allocate = cdma->primary.r.allocate;
	const bool enable = cdma->primary.r.enable;
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *icd;
	sys_dnode_t *clist, *_tmp;
	int ret;

	assert_can_be_cold();

	if (!dev)
		return -EINVAL;

	if (allocate) {
		if (enable)
			ret = comp_trigger(dev, COMP_TRIGGER_START);
		else
			ret = comp_trigger(dev, COMP_TRIGGER_PAUSE);
	} else {
		if (enable)
			return -EINVAL;

		/* remove chain part */
		ret = comp_trigger(dev, COMP_TRIGGER_PAUSE);
		if (ret < 0)
			return ret;

		SYS_DLIST_FOR_EACH_NODE_SAFE(&ipc->comp_list, clist, _tmp) {
			icd = container_of(clist, struct ipc_comp_dev, list);
			if (icd->cd != dev)
				continue;
			sys_dlist_remove(&icd->list);
			sof_heap_free(sof_sys_user_heap_get(), icd);
			break;
		}
		comp_free(dev);
	}
	return ret;
}
#endif /* CONFIG_COMP_CHAIN_DMA */

/* Unlike the above ipc4_find_dma_config(), this can find multiple DMA configs.
 * For example, a UAOL copier may use two DMA channels: one for audio and one
 * for clock feedback. This function can only work when all data in data_buffer
 * is in TLV format; however, this is not always the case for all gateway types.
 * Therefore, the above ipc4_find_dma_config() is still used as it can skip non-TLV
 * blob data at the beginning of data_buffer.
 */
__cold int ipc4_find_all_dma_configs_tlvs_only(struct ipc_config_dai *dai,
					       uint8_t *data_buffer, size_t size)
{
	uintptr_t end_addr = (uintptr_t)data_buffer + size;
	struct sof_tlv *tlvs;
	struct ipc_dma_config *dma_cfg;
	int count = 0;

	assert_can_be_cold();

	for (tlvs = (struct sof_tlv *)data_buffer;
	     tlvs && (uintptr_t)tlvs + sizeof(*tlvs) <= end_addr;
	     tlvs = tlv_next(tlvs)) {
		/*
		 * tlvs->length is host-controlled: computing
		 * "tlvs->value + tlvs->length" can overflow the pointer and
		 * wrap below end_addr, bypassing this check and letting
		 * tlv_next() advance to a wild address. Compare against the
		 * remaining space instead. The loop condition guarantees the
		 * TLV header fits, so end_addr - tlvs->value does not underflow.
		 */
		if (tlvs->length > end_addr - (uintptr_t)tlvs->value) {
			LOG_ERR("Unexpected TLV length %u: exceeds buffer size", tlvs->length);
			return IPC4_INVALID_REQUEST;
		}

		dma_cfg = tlv_value_ptr_get(tlvs, GTW_DMA_CONFIG_ID);
		if (!dma_cfg)
			continue;

		if (count >= GTW_DMA_DEVICE_MAX_COUNT) {
			LOG_ERR("Unexpected DMA config count %d, max %d",
			       count, GTW_DMA_DEVICE_MAX_COUNT);
			return IPC4_INVALID_REQUEST;
		}

		dai->host_dma_config[count++] = dma_cfg;
	}

	if (count == 0) {
		LOG_ERR("No DMA config found");
		return IPC4_INVALID_REQUEST;
	}

	return IPC4_SUCCESS;
}

__cold int ipc4_find_dma_config_multiple(struct ipc_config_dai *dai, uint8_t *data_buffer,
					 uint32_t size, uint32_t device_id, int dma_cfg_idx)
{
	uintptr_t end_addr = (uintptr_t)data_buffer + size;
	struct ipc_dma_config *dma_cfg;
	struct sof_tlv *tlvs;

	assert_can_be_cold();

	for (tlvs = (struct sof_tlv *)data_buffer; tlvs && (uintptr_t)tlvs < end_addr;
	     tlvs = tlv_next(tlvs)) {
		/* Reject a host TLV that overruns the buffer or wraps tlv_next(). */
		uintptr_t remaining = end_addr - (uintptr_t)tlvs;

		if (remaining < sizeof(*tlvs) || tlvs->length > remaining - sizeof(*tlvs))
			return IPC4_INVALID_REQUEST;

		dma_cfg = tlv_value_ptr_get(tlvs, GTW_DMA_CONFIG_ID);
		if (!dma_cfg)
			continue;

		uint32_t device_count = dma_cfg->channel_map.device_count;

		if (device_count > GTW_DMA_DEVICE_MAX_COUNT) {
			LOG_ERR("device_count %u exceeds max %u",
			       device_count, GTW_DMA_DEVICE_MAX_COUNT);
			return IPC4_INVALID_REQUEST;
		}

		/* To be able to retrieve proper DMA config we need to check if
		 * device_id value (which is alh_id) is equal to device_address.
		 * They both contain SNDW master id and PDI. If they match then
		 * proper config is found.
		 */
		for (uint32_t i = 0; i < device_count; i++) {
			if (dma_cfg->channel_map.map[i].device_address == device_id) {
				dai->host_dma_config[dma_cfg_idx] = dma_cfg;
				return IPC4_SUCCESS;
			}
		}
	}

	return IPC4_INVALID_REQUEST;
}

void ipc4_audio_format_to_stream_params(const struct ipc4_audio_format *audio_fmt,
					struct sof_ipc_stream_params *params)
{
	enum sof_ipc_frame frame_fmt, valid_fmt;
	int i;

	memset(params, 0, sizeof(struct sof_ipc_stream_params));
	params->channels = audio_fmt->channels_count;
	params->rate = audio_fmt->sampling_frequency;
	params->sample_container_bytes = audio_fmt->depth / 8;
	params->sample_valid_bytes = audio_fmt->valid_bit_depth / 8;
	params->buffer_fmt = audio_fmt->interleaving_style;

	audio_stream_fmt_conversion(audio_fmt->depth, audio_fmt->valid_bit_depth,
				    &frame_fmt, &valid_fmt, audio_fmt->s_type);
	params->frame_fmt = frame_fmt;

	for (i = 0; i < SOF_IPC_MAX_CHANNELS; i++)
		params->chmap[i] = (audio_fmt->ch_map >> i * 4) & 0xf;
}

void ipc4_base_module_cfg_to_stream_params(const struct ipc4_base_module_cfg *base_cfg,
					   struct sof_ipc_stream_params *params)
{
	/* this clears params: set the buffer size after it */
	ipc4_audio_format_to_stream_params(&base_cfg->audio_fmt, params);
	params->buffer.size = base_cfg->obs * 2;
}
EXPORT_SYMBOL(ipc4_base_module_cfg_to_stream_params);

void ipc4_update_buffer_format(struct comp_buffer *buf_c,
			       const struct ipc4_audio_format *fmt)
{
	enum sof_ipc_frame valid_fmt, frame_fmt;
	int i;

	audio_stream_set_channels(&buf_c->stream, fmt->channels_count);
	audio_stream_set_rate(&buf_c->stream, fmt->sampling_frequency);
	audio_stream_fmt_conversion(fmt->depth, fmt->valid_bit_depth,
				    &frame_fmt, &valid_fmt, fmt->s_type);

	audio_stream_set_frm_fmt(&buf_c->stream, frame_fmt);
	audio_stream_set_valid_fmt(&buf_c->stream, valid_fmt);
	audio_stream_set_buffer_fmt(&buf_c->stream, fmt->interleaving_style);

	for (i = 0; i < SOF_IPC_MAX_CHANNELS; i++)
		audio_buffer_set_chmap(&buf_c->audio_buffer, i, (fmt->ch_map >> i * 4) & 0xf);

	audio_buffer_set_hw_params_configured(&buf_c->audio_buffer);
}
EXPORT_SYMBOL(ipc4_update_buffer_format);

void ipc4_update_source_format(struct sof_source *source,
			       const struct ipc4_audio_format *fmt)
{
	enum sof_ipc_frame valid_fmt, frame_fmt;

	source_set_channels(source, fmt->channels_count);
	source_set_rate(source, fmt->sampling_frequency);
	audio_stream_fmt_conversion(fmt->depth, fmt->valid_bit_depth,
				    &frame_fmt, &valid_fmt, fmt->s_type);

	source_set_frm_fmt(source, frame_fmt);
	source_set_valid_fmt(source, valid_fmt);
	source_set_buffer_fmt(source, fmt->interleaving_style);
}
EXPORT_SYMBOL(ipc4_update_source_format);

void ipc4_update_sink_format(struct sof_sink *sink,
			     const struct ipc4_audio_format *fmt)
{
	enum sof_ipc_frame valid_fmt, frame_fmt;

	sink_set_channels(sink, fmt->channels_count);
	sink_set_rate(sink, fmt->sampling_frequency);
	audio_stream_fmt_conversion(fmt->depth, fmt->valid_bit_depth,
				    &frame_fmt, &valid_fmt, fmt->s_type);

	sink_set_frm_fmt(sink, frame_fmt);
	sink_set_valid_fmt(sink, valid_fmt);
	sink_set_buffer_fmt(sink, fmt->interleaving_style);
}
EXPORT_SYMBOL(ipc4_update_sink_format);
