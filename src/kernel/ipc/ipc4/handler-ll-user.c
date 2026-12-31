// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2021 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
// Author: Rander Wang <rander.wang@linux.intel.com>
/*
 * IPC (InterProcessor Communication) provides a method of two way
 * communication between the host processor and the DSP. The IPC used here
 * utilises a shared mailbox and door bell between the host and DSP.
 *
 */

#include <sof/audio/buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/pipeline.h>
#include <sof/common.h>
#include <sof/ipc/topology.h>
#include <sof/ipc/common.h>
#include <sof/ipc/msg.h>
#include <sof/kernel/ipc/driver.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/memory.h>
#include <sof/kernel/llext_manager.h>
#include <sof/math/numbers.h>
#include <sof/tlv.h>
#include <zephyr/logging/log.h>
#include <ipc4/error_status.h>
#include <ipc/header.h>
#include <ipc4/module.h>
#include <ipc4/pipeline.h>
#include <ipc4/notification.h>
#include <ipc4/handler.h>
#include <ipc/trace.h>
#include <user/trace.h>

#include <zephyr/sys/atomic.h>
#include <zephyr/kernel.h>
#include <sof/lib_manager.h>

#include <zephyr/pm/policy.h>

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


#include "handler-route.h"
#include <sof/kernel/ipc/ipc4_route.h>

/*
 * IPC4 message routing with the LL scheduler in user space
 * (CONFIG_SOF_USERSPACE_LL). The routers in handler-user-kernel.c run in the
 * kernel IPC thread and call these functions for the messages that create,
 * configure, connect and delete pipelines and modules. They do what needs
 * kernel mode (target core lookup, multicore sequencing, driver lookup and
 * module loading) and forward the message to the user-space IPC thread of the
 * target core, which runs the handlers in src/ipc/ipc4/handler-user.c. With
 * the LL scheduler in kernel space, handler-ll-kernel.c calls those handlers
 * directly instead.
 */

LOG_MODULE_DECLARE(ipc, CONFIG_SOF_LOG_LEVEL);

/*
 * Kernel-only record of the pipelines and modules that the IPC user threads
 * created, to route the messages that name them. The component list is on
 * the LL user heap, which the LL and IPC user threads can write, so kernel
 * code must not walk it. An entry is reserved before a creation request is
 * forwarded, kept if the IPC user thread reports success, and dropped when
 * it reports a deletion. A user thread can at most make the kernel route a
 * message to another core or see another pipeline state, which only affects
 * the user threads. The IPC handlers are serialized but can run on any core,
 * so the table is used through its uncached alias.
 */
#define IPC4_ROUTE_PPL		BIT(31)
#define IPC4_ROUTE_PPL_NONE	UINT16_MAX

struct ipc4_route {
	uint32_t key;		/* component ID, or IPC4_ROUTE_PPL | pipeline ID */
	uint16_t ppl_id;	/* module: its pipeline, IPC4_ROUTE_PPL_NONE if none */
	uint8_t core;
	uint8_t flags;
};

#define IPC4_ROUTE_USED		BIT(0)
/* pipeline: may be running, set to RUNNING and not paused or reset since */
#define IPC4_ROUTE_ACTIVE	BIT(1)
/* pipeline: pause or reset accepted, inactive once the request completes */
#define IPC4_ROUTE_STOPPING	BIT(2)

static struct ipc4_route ipc4_routes_mem[CONFIG_SOF_IPC4_USER_ROUTES]
	__aligned(PLATFORM_DCACHE_ALIGN);

/*
 * The table was zeroed at boot through its cached alias. Drop those cache
 * lines before it is used through the uncached alias, or their write-back
 * would overwrite entries.
 */
static int ipc4_routes_init(void)
{
	sys_cache_data_flush_and_invd_range(ipc4_routes_mem, sizeof(ipc4_routes_mem));
	return 0;
}
SYS_INIT(ipc4_routes_init, PRE_KERNEL_2, 0);

static struct ipc4_route *ipc4_routes(void)
{
	return sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)ipc4_routes_mem);
}

static struct ipc4_route *ipc4_route_find(uint32_t key)
{
	struct ipc4_route *r = ipc4_routes();
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_IPC4_USER_ROUTES; i++)
		if ((r[i].flags & IPC4_ROUTE_USED) && r[i].key == key)
			return r + i;

	return NULL;
}

/* An entry for @key, the existing one or a new one, NULL if the table is full */
static struct ipc4_route *ipc4_route_get(uint32_t key, unsigned int core, uint32_t ppl_id)
{
	struct ipc4_route *r = ipc4_route_find(key);
	unsigned int i;

	if (!r) {
		struct ipc4_route *t = ipc4_routes();

		for (i = 0; i < CONFIG_SOF_IPC4_USER_ROUTES; i++)
			if (!(t[i].flags & IPC4_ROUTE_USED)) {
				r = t + i;
				break;
			}
	}

	if (!r) {
		LOG_ERR("no IPC route entry left for %#x", key);
		return NULL;
	}

	r->key = key;
	r->core = core;
	r->ppl_id = ppl_id;
	r->flags = IPC4_ROUTE_USED;

	return r;
}

static void ipc4_route_put(struct ipc4_route *r)
{
	if (r)
		r->flags = 0;
}

/* Core of a pipeline, or a negative error code if it is not known */
static int ipc4_route_ppl_core(uint32_t ppl_id)
{
	struct ipc4_route *r = ipc4_route_find(IPC4_ROUTE_PPL | ppl_id);

	return r ? r->core : -ENOENT;
}

bool ipc4_route_any_ppl_active(void)
{
	struct ipc4_route *r = ipc4_routes();
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_IPC4_USER_ROUTES; i++)
		if ((r[i].flags & IPC4_ROUTE_ACTIVE) && (r[i].key & IPC4_ROUTE_PPL))
			return true;

	return false;
}

bool ipc4_route_ppl_exists(uint32_t ppl_id)
{
	return ipc4_route_find(IPC4_ROUTE_PPL | ppl_id) != NULL;
}

static void ipc4_route_ppl_state(uint32_t ppl_id, uint32_t ppl_state)
{
	struct ipc4_route *r = ipc4_route_find(IPC4_ROUTE_PPL | ppl_id);

	if (!r)
		return;

	switch (ppl_state) {
	case SOF_IPC4_PIPELINE_STATE_RUNNING:
		r->flags |= IPC4_ROUTE_ACTIVE;
		r->flags &= ~IPC4_ROUTE_STOPPING;
		break;
	case SOF_IPC4_PIPELINE_STATE_PAUSED:
	case SOF_IPC4_PIPELINE_STATE_RESET:
		/* the pipeline task may still have to act, see ipc4_route_state_done() */
		r->flags |= IPC4_ROUTE_STOPPING;
		break;
	default:
		/* EOS does not stop a pipeline, it still drains */
		break;
	}
}

static void ipc4_route_ppls_state(const uint32_t *ppl_id, unsigned int ppl_count,
				  uint32_t ppl_state)
{
	unsigned int i;

	for (i = 0; i < ppl_count; i++)
		ipc4_route_ppl_state(ppl_id[i], ppl_state);
}

void ipc4_route_state_done(bool success)
{
	struct ipc4_route *r = ipc4_routes();
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_IPC4_USER_ROUTES; i++) {
		if (!(r[i].flags & IPC4_ROUTE_STOPPING))
			continue;

		if (success)
			r[i].flags &= ~IPC4_ROUTE_ACTIVE;
		r[i].flags &= ~IPC4_ROUTE_STOPPING;
	}
}

/* Drop a pipeline and the modules on it: deleting a pipeline frees them */
static void ipc4_route_ppl_drop(uint32_t ppl_id)
{
	struct ipc4_route *r = ipc4_routes();
	unsigned int i;

	for (i = 0; i < CONFIG_SOF_IPC4_USER_ROUTES; i++)
		if ((r[i].flags & IPC4_ROUTE_USED) &&
		    (r[i].key == (IPC4_ROUTE_PPL | ppl_id) ||
		     (!(r[i].key & IPC4_ROUTE_PPL) && r[i].ppl_id == ppl_id)))
			r[i].flags = 0;
}

/*
 * Determine the target core for an IPC4 module message.
 * Falls back to current core when no component is bound yet.
 */
static unsigned int ipc4_user_target_core_module(struct ipc4_message_request *ipc4)
{
	/*
	 * Also works for struct ipc4_module_large_config, struct ipc4_module_bind_unbind,
	 * struct ipc4_module_delete_instance
	 */
	struct ipc4_module_config *config = (struct ipc4_module_config *)ipc4;
	uint32_t module_id = config->primary.r.module_id;

	if (module_id) {
		uint32_t instance_id = config->primary.r.instance_id;
		struct ipc4_route *r = ipc4_route_find(IPC4_COMP_ID(module_id, instance_id));

		if (r)
			return r->core;
	}

	return cpu_get_id();
}

/*
 * Handle a multi-pipeline SET_PIPELINE_STATE, where the pipelines are on
 * different cores. The user-space IPC thread can't use IDC to reach the
 * other cores, so the kernel runs the prepare phase on all pipelines and
 * then the trigger phase on all pipelines, forwarding each step to the
 * user-space IPC thread of the core, owning the pipeline.
 */
__cold static int ipc4_user_set_pipeline_state_multicore(struct ipc4_message_request *ipc4,
							 const uint32_t *ppl_id,
							 unsigned int ppl_count)
{
	static const uint32_t phases[] = {
		IDC_PPL_STATE_PHASE_PREPARE,
		IDC_PPL_STATE_PHASE_TRIGGER,
	};
	struct ipc_user *pdata = ipc_user_get();
	struct ipc4_pipeline_set_state state;
	unsigned int i, j;
	int ret, core;

	assert_can_be_cold();

	for (j = 0; j < ARRAY_SIZE(phases); j++) {
		for (i = 0; i < ppl_count; i++) {
			core = ipc4_route_ppl_core(ppl_id[i]);
			if (core < 0) {
				LOG_ERR("ipc: comp %d not found", ppl_id[i]);
				return IPC4_INVALID_RESOURCE_ID;
			}

			/* Forward as a single-pipeline request */
			state.primary.dat = ipc4->primary.dat;
			state.extension.dat = ipc4->extension.dat;
			state.primary.r.ppl_id = ppl_id[i];
			state.extension.r.multi_ppl = 0;

			/*
			 * A trigger to RUNNING may start the pipeline even if it
			 * fails or does not finish in time: record it before.
			 */
			if (phases[j] == IDC_PPL_STATE_PHASE_TRIGGER &&
			    state.primary.r.ppl_state == SOF_IPC4_PIPELINE_STATE_RUNNING)
				ipc4_route_ppl_state(ppl_id[i], state.primary.r.ppl_state);

			pdata->ppl_phase = phases[j];
			ret = ipc_user_forward_cmd(state.primary.dat, state.extension.dat, core);
			pdata->ppl_phase = 0;
			if (ret != 0)
				return ret;

			if (phases[j] == IDC_PPL_STATE_PHASE_TRIGGER)
				ipc4_route_ppl_state(ppl_id[i], state.primary.r.ppl_state);
		}
	}

	return IPC4_SUCCESS;
}

#if CONFIG_COMP_CHAIN_DMA
/*
 * Host DMA channels of the started chain DMAs, kernel-only. A running chain
 * DMA blocks the runtime idle state, and the PM policy can only be changed
 * in kernel mode, so the lock is taken here and not by the component.
 */
static uint32_t chain_dma_pm_locked;
#endif

__cold int ipc4_route_chain_dma(struct ipc4_message_request *ipc4)
{
	assert_can_be_cold();

#if CONFIG_COMP_CHAIN_DMA
	const struct ipc4_chain_dma *cdma = (const struct ipc4_chain_dma *)ipc4;
	const bool start = cdma->primary.r.allocate && cdma->primary.r.enable;
	const uint32_t chan = BIT(cdma->primary.r.host_dma_id);
	bool locked_here = false;
	int ret;

	/* hold the lock from before the user thread starts the DMA */
	if (start && !(chain_dma_pm_locked & chan)) {
		chain_dma_pm_locked |= chan;
		pm_policy_state_lock_get(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES);
		locked_here = true;
	}

	/*
	 * The kernel only looks up the driver: the IPC user thread creates
	 * and controls the component, like for the other pipeline messages.
	 */
	ipc_user_get()->init_drv = ipc4_chain_dma_drv();
	ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat, cpu_get_id());

	/*
	 * A timed-out command can still run in the user thread later, so keep
	 * the lock: it is only released once the DMA is known to be stopped.
	 * A later pause or free of the chain releases it.
	 */
	if (ret == -EAGAIN)
		return ret;

	/*
	 * A failed start leaves the DMA stopped, unless the chain was started
	 * before. Pause and free stop a started chain also when they fail.
	 */
	if ((start && ret && locked_here) ||
	    (!cdma->primary.r.enable && (chain_dma_pm_locked & chan))) {
		chain_dma_pm_locked &= ~chan;
		pm_policy_state_lock_put(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES);
	}

	return ret;
#else
	return IPC4_UNAVAILABLE;
#endif
}

int ipc4_route_create_pipeline(struct ipc4_message_request *ipc4)
{
	const struct ipc4_pipeline_create *create =
		(const struct ipc4_pipeline_create *)ipc4;
	uint32_t ppl_id = create->primary.r.instance_id;
	unsigned int core = create->extension.r.core_id;
	struct ipc4_route *r = NULL;
	int ret;

	if (core >= CONFIG_CORE_COUNT)
		return IPC4_INVALID_RESOURCE_ID;

	/*
	 * An existing entry can be left from a timed out request that failed
	 * later. It is only rewritten if the pipeline is created now.
	 */
	if (!ipc4_route_ppl_exists(ppl_id)) {
		r = ipc4_route_get(IPC4_ROUTE_PPL | ppl_id, core, IPC4_ROUTE_PPL_NONE);
		if (!r)
			return IPC4_OUT_OF_MEMORY;
	}

	ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat, core);
	if (!ret)
		ipc4_route_get(IPC4_ROUTE_PPL | ppl_id, core, IPC4_ROUTE_PPL_NONE);
	else if (ret != -EAGAIN)
		/* a timed out request may still complete, keep the entry then */
		ipc4_route_put(r);

	return ret;
}

int ipc4_route_delete_pipeline(struct ipc4_message_request *ipc4)
{
	const struct ipc4_pipeline_delete *del = (const struct ipc4_pipeline_delete *)ipc4;
	uint32_t ppl_id = del->primary.r.instance_id;
	int core = ipc4_route_ppl_core(ppl_id);
	int ret;

	if (core < 0)
		return IPC4_INVALID_RESOURCE_ID;

	ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat, core);
	/* also if the pipeline is already gone, deleted by a timed out request */
	if (!ret || ret == IPC4_INVALID_RESOURCE_ID)
		ipc4_route_ppl_drop(ppl_id);

	return ret;
}

int ipc4_route_set_pipeline_state(struct ipc4_message_request *ipc4)
{
	struct ipc4_pipeline_set_state state = {
		.primary.dat = ipc4->primary.dat,
		.extension.dat = ipc4->extension.dat,
	};
	const uint32_t *ppl_id;
	unsigned int ppl_count;
	uint32_t single_id;
	int id = ipc4_pipeline_id_get(ipc4, &state, &ppl_id, &ppl_count);
	int core, ret;

	if (id < 0)
		return IPC4_INVALID_RESOURCE_ID;

	core = ipc4_route_ppl_core(id);
	if (core < 0)
		return IPC4_INVALID_RESOURCE_ID;

	/*
	 * Validate all pipelines before any state change and check,
	 * if they span multiple cores, needing per-core processing
	 */
	bool multicore = false;

	for (unsigned int i = 1; i < ppl_count; i++) {
		int icore = ipc4_route_ppl_core(ppl_id[i]);

		if (icore < 0) {
			LOG_ERR("ipc: comp %d not found", ppl_id[i]);
			return IPC4_INVALID_RESOURCE_ID;
		}

		if (icore != core)
			multicore = true;
	}

	if (multicore)
		return ipc4_user_set_pipeline_state_multicore(ipc4, ppl_id, ppl_count);

	if (!ppl_id) {
		single_id = id;
		ppl_id = &single_id;
		ppl_count = 1;
	}

	/*
	 * A request to RUNNING may start pipelines even if it fails, as they are
	 * triggered one after another, or does not finish in time: record them
	 * before. The other states are only recorded when they were reached.
	 */
	if (state.primary.r.ppl_state == SOF_IPC4_PIPELINE_STATE_RUNNING)
		ipc4_route_ppls_state(ppl_id, ppl_count, state.primary.r.ppl_state);

	ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat, core);
	if (!ret)
		ipc4_route_ppls_state(ppl_id, ppl_count, state.primary.r.ppl_state);

	return ret;
}

/* Create a module on this core, in the IPC user thread or, for DP modules, in kernel mode */
__cold static int ipc4_init_module_here(struct ipc4_message_request *ipc4)
{
	const struct ipc4_module_init_instance *mi =
		(const struct ipc4_module_init_instance *)ipc4;

	if (!mi->extension.r.proc_domain) {
		BUILD_ASSERT(sizeof(struct comp_driver) <=
			     sizeof(((struct ipc_user *)0)->init_drv_data),
			     "ipc_user.init_drv_data too small for driver copy");

		/* User-space init: kernel does driver lookup only (requires
		 * access to IMR manifest and driver list in kernel memory).
		 * Component creation (drv->ops.create) runs in user thread
		 * so untrusted module code does not execute in kernel context.
		 */
		uint32_t comp_id = IPC4_COMP_ID(mi->primary.r.module_id,
						mi->primary.r.instance_id);
		const struct comp_driver *drv = ipc4_get_comp_drv(IPC4_MOD_ID(comp_id));

		if (!drv || !drv->ops.create)
			return IPC4_MOD_NOT_INITIALIZED;

		struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(comp_id);

		if (ctx && drv->type == SOF_COMP_MODULE_ADAPTER) {
			int err = ipc4_user_module_load(drv, mi);

			if (err < 0)
				return IPC4_MOD_NOT_INITIALIZED;
		}

		ipc_user_get()->init_drv = drv;
		return ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
					    mi->extension.r.core_id);
	}

	/*
	 * DP module creation starts running in kernel mode and
	 * switches to userspace later via a scheduler_dp_thread_ipc()
	 * call in module_init().
	 */
	return ipc4_init_module_instance(ipc4);
}

__cold int ipc4_route_init_module(struct ipc4_message_request *ipc4)
{
	const struct ipc4_module_init_instance *mi =
		(const struct ipc4_module_init_instance *)ipc4;
	uint32_t comp_id = IPC4_COMP_ID(mi->primary.r.module_id, mi->primary.r.instance_id);
	unsigned int core = mi->extension.r.core_id;
	struct ipc4_route *r = NULL;
	int ret;

	/* ipc4_init_module_instance() passes it on, the core of the module records it */
	if (!cpu_is_me(core))
		return ipc4_init_module_instance(ipc4);

	/* an existing entry is only rewritten if the module is created now, as for pipelines */
	if (!ipc4_route_find(comp_id)) {
		r = ipc4_route_get(comp_id, core, mi->extension.r.ppl_instance_id);
		if (!r)
			return IPC4_OUT_OF_MEMORY;
	}

	ret = ipc4_init_module_here(ipc4);
	if (!ret)
		ipc4_route_get(comp_id, core, mi->extension.r.ppl_instance_id);
	else if (ret != -EAGAIN)
		/* a timed out request may still complete, keep the entry then */
		ipc4_route_put(r);

	/* the host expects an IPC4 status for a DP module, see ipc4_init_module_instance() */
	if (ret == -EAGAIN && mi->extension.r.proc_domain)
		return IPC4_MOD_NOT_INITIALIZED;

	return ret;
}

__cold int ipc4_route_module_config(struct ipc4_message_request *ipc4, bool set,
				    struct ipc_msg *reply)
{
	/* Forward to user thread for privilege-separated execution */
	int ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				       ipc4_user_target_core_module(ipc4));

	if (!set && !ret) {
		struct ipc_user *pdata = ipc_user_get();

		reply->extension = pdata->reply_ext;
	}

	return ret;
}

__cold int ipc4_route_large_config_get(struct ipc4_message_request *ipc4, struct ipc_msg *reply)
{
	const struct ipc4_module_large_config *config =
		(const struct ipc4_module_large_config *)ipc4;
	int ret;

	/* Base firmware (module_id==0): keep in kernel —
	 * ipc4_get_comp_drv() accesses IMR manifest which
	 * has no user-space partition.
	 */
	if (!config->primary.r.module_id)
		return ipc4_get_large_config_module_instance(ipc4);

	/* Module case: forward to user thread */
	ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				   ipc4_user_target_core_module(ipc4));
	if (!ret) {
		struct ipc_user *pdata = ipc_user_get();
		/*
		 * pdata is writable by user threads: read the size once and
		 * always reply from the kernel copy of the IPC data buffer,
		 * which is where the user thread wrote the reply.
		 */
		uint32_t size = pdata->reply_tx_size;

		if (size > SOF_IPC_MSG_MAX_SIZE || size > MAILBOX_DSPBOX_SIZE) {
			LOG_ERR("reply size %u too large", size);
			return IPC4_INVALID_CONFIG_DATA_STRUCT;
		}

		reply->extension = pdata->reply_ext;
		reply->tx_size = size;
		reply->tx_data = ipc_ks(ipc_get())->comp_data;
	}

	return ret;
}

__cold int ipc4_route_large_config_set(struct ipc4_message_request *ipc4)
{
	const struct ipc4_module_large_config *config =
		(const struct ipc4_module_large_config *)ipc4;

	/* Base firmware: keep in kernel (IMR access) */
	if (!config->primary.r.module_id)
		return ipc4_set_large_config_module_instance(ipc4);

	return ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				    ipc4_user_target_core_module(ipc4));
}

/*
 * bind and unbind can connect LL with DP. In that case it isn't
 * immediately clear whether the handler should run in the DP
 * thread context or in the LL IPC thread context. The LL IPC
 * thread has access to DP modules, so we have to perform
 * binding in the LL IPC thread context
 */
__cold int ipc4_route_bind(struct ipc4_message_request *ipc4)
{
	return ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				    ipc4_user_target_core_module(ipc4));
}

/* DP / LL: see ipc4_route_bind() */
__cold int ipc4_route_unbind(struct ipc4_message_request *ipc4)
{
	return ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				    ipc4_user_target_core_module(ipc4));
}

__cold int ipc4_route_delete_module(struct ipc4_message_request *ipc4)
{
	const struct ipc4_module_delete_instance *del =
		(const struct ipc4_module_delete_instance *)ipc4;
	int ret = ipc_user_forward_cmd(ipc4->primary.dat, ipc4->extension.dat,
				       ipc4_user_target_core_module(ipc4));

	/* also if the module is already gone, deleted by a timed out request */
	if (!ret || ret == -ENODEV)
		ipc4_route_put(ipc4_route_find(IPC4_COMP_ID(del->primary.r.module_id,
							    del->primary.r.instance_id)));

	return ret == -ENODEV ? IPC4_INVALID_RESOURCE_ID : ret;
}
