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
#include <sof/lib/mailbox.h>
#include <sof/math/numbers.h>
#include <sof/tlv.h>
#include <sof/trace/trace.h>
#include <ipc4/error_status.h>
#include <ipc/header.h>
#include <ipc4/module.h>
#include <ipc4/pipeline.h>
#include <ipc4/notification.h>
#include <ipc4/handler.h>
#include <ipc/trace.h>
#include <user/trace.h>

#include <zephyr/sys/atomic.h>
#include <rtos/kernel.h>
#include <sof/lib_manager.h>

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Command format errors during fuzzing are reported for virtually all
 * commands, and the resulting flood of logging becomes a severe
 * performance penalty (i.e. we get a lot less fuzzing done per CPU
 * cycle).
 */
#ifdef CONFIG_ARCH_POSIX_LIBFUZZER
#define ipc_cmd_err(...)
#else
#define ipc_cmd_err(...) tr_err(__VA_ARGS__)
#endif

/* The IPC4 routers, which run in kernel mode, are in
 * src/kernel/ipc/ipc4/handler-user-kernel.c
 */

LOG_MODULE_DECLARE(ipc, CONFIG_SOF_LOG_LEVEL);

static inline const struct ipc4_pipeline_set_state_data *ipc4_get_pipeline_data(void)
{
	const struct ipc4_pipeline_set_state_data *ppl_data;

	ppl_data = (const struct ipc4_pipeline_set_state_data *)MAILBOX_HOSTBOX_BASE;
	sys_cache_data_invd_range((void *)ppl_data,
				  sizeof(*ppl_data));

	return ppl_data;
}
/*
 * Global IPC Operations.
 */
static int ipc4_pcm_params(struct ipc_comp_dev *pcm_dev)
{
	int err, reset_err;

	/* sanity check comp */
	if (!pcm_dev->cd->pipeline) {
		ipc_cmd_err(&ipc_tr, "ipc: comp %d pipeline not found", pcm_dev->id);
		return -EINVAL;
	}

	/* prepare pipeline audio params */
	err = pipeline_prepare(pcm_dev->cd->pipeline, pcm_dev->cd);
	if (err < 0) {
		ipc_cmd_err(&ipc_tr, "ipc: pipe %d comp %d prepare failed %d",
			    pcm_dev->cd->pipeline->pipeline_id,
			    pcm_dev->cd->pipeline->comp_id, err);
		goto error;
	}

	return 0;

error:
	reset_err = pipeline_reset(pcm_dev->cd->pipeline, pcm_dev->cd);
	if (reset_err < 0)
		ipc_cmd_err(&ipc_tr, "ipc: pipe %d comp %d reset failed %d",
			    pcm_dev->cd->pipeline->pipeline_id,
			    pcm_dev->cd->pipeline->comp_id, reset_err);

	return err;
}

static struct comp_dev *pipeline_get_endpoint_comp(struct ipc_comp_dev *ppl_icd)
{
	if (!ppl_icd || !ppl_icd->pipeline)
		return NULL;

	struct pipeline *p = ppl_icd->pipeline;

	if (p->source_comp && p->source_comp->direction == SOF_IPC_STREAM_PLAYBACK)
		return p->source_comp;

	if (p->sink_comp)
		return p->sink_comp;

	return p->source_comp;
}

static bool pipeline_is_endpoint(struct pipeline *p)
{
	return (p->source_comp && (dev_comp_type(p->source_comp) == SOF_COMP_HOST ||
				   dev_comp_type(p->source_comp) == SOF_COMP_DAI)) ||
	       (p->sink_comp && (dev_comp_type(p->sink_comp) == SOF_COMP_HOST ||
				 dev_comp_type(p->sink_comp) == SOF_COMP_DAI));
}

static struct ipc_comp_dev *pipeline_get_host_dev(struct ipc_comp_dev *ppl_icd)
{
	struct ipc_comp_dev *host_dev;
	struct ipc *ipc = ipc_get();
	int host_id;

	if (!ppl_icd || !ppl_icd->pipeline)
		return NULL;

	if (!ppl_icd->pipeline->source_comp || !ppl_icd->pipeline->sink_comp)
		return NULL;

	/* If the source component's direction is not set but the sink's direction is,
	 * this block will copy the direction from the sink to the source component and
	 * mark the source's direction as set.
	 */
	if (!ppl_icd->pipeline->source_comp->direction_set &&
	    ppl_icd->pipeline->sink_comp->direction_set) {
		ppl_icd->pipeline->source_comp->direction =
			ppl_icd->pipeline->sink_comp->direction;
		ppl_icd->pipeline->source_comp->direction_set = true;
	}

	/* If the sink component's direction is not set but the source's direction is,
	 * this block will copy the direction from the source to the sink component and
	 * mark the sink's direction as set.
	 */
	if (!ppl_icd->pipeline->sink_comp->direction_set &&
	    ppl_icd->pipeline->source_comp->direction_set) {
		ppl_icd->pipeline->sink_comp->direction =
			ppl_icd->pipeline->source_comp->direction;
		ppl_icd->pipeline->sink_comp->direction_set = true;
	}

	if (ppl_icd->pipeline->source_comp->direction == SOF_IPC_STREAM_PLAYBACK)
		host_id = ppl_icd->pipeline->source_comp->ipc_config.id;
	else
		host_id = ppl_icd->pipeline->sink_comp->ipc_config.id;

	host_dev = ipc_get_comp_by_id(ipc, host_id);
	if (!host_dev || dev_comp_type(host_dev->cd) != SOF_COMP_HOST)
		return NULL;

	return host_dev;
}

/* Ipc4 pipeline message <------> ipc3 pipeline message
 * RUNNING     <-------> TRIGGER START
 * INIT + PAUSED  <-------> PIPELINE COMPLETE
 * INIT + RESET <-------> PIPELINE COMPLETE
 * PAUSED      <-------> TRIGGER_PAUSE
 * RESET       <-------> TRIGGER_STOP + RESET
 * EOS(end of stream) <-------> NOT SUPPORTED YET
 *
 *   IPC4 pipeline state machine
 *
 *                      INIT
 *                       |    \
 *                       |   __\|
 *                       |
 *                       |     RESET
 *                       |     _   _
 *                       |     /| |\
 *                       |    /    /\
 *                      \|/ |/_   /  \
 *        RUNNING <--> PAUSE _   /    \
 *            /  \      /|\ |\  /      \
 *           /    \      |    \/        \
 *          /      \     |    /\         \
 *         /        \    |   /  \         \
 *       |/_        _\|  |  /    \        _\|
 *     ERROR Stop       EOS       |______\ SAVE
 *                                      /
 */

int ipc4_pipeline_prepare(struct ipc_comp_dev *ppl_icd, uint32_t cmd)
{
	struct ipc_comp_dev *host = NULL;
	struct ipc *ipc = ipc_get();
	int status;
	int ret = 0;

	status = ppl_icd->pipeline->status;
	tr_dbg(&ipc_tr, "pipeline %d: initial state: %d, cmd: %d", ppl_icd->id,
	       status, cmd);

	switch (cmd) {
	case SOF_IPC4_PIPELINE_STATE_RUNNING:
		if (ppl_icd->pipeline->source_comp && ppl_icd->pipeline->source_comp->expect_eos) {
			ipc_cmd_err(&ipc_tr, "pipeline %d: Can't transition from EOS to RUNNING",
				    ppl_icd->id);
			return IPC4_INVALID_REQUEST;
		}

		/* init params when pipeline is complete or reset */
		switch (status) {
		case COMP_STATE_INIT:
			tr_dbg(&ipc_tr, "pipeline %d: running from init", ppl_icd->id);
			ret = ipc4_pipeline_complete(ipc, ppl_icd->id, cmd);
			if (ret < 0)
				return IPC4_INVALID_REQUEST;
			host = pipeline_get_host_dev(ppl_icd);
			if (host) {
				ret = ipc4_pcm_params(host);
				if (ret < 0)
					tr_err(&ipc_tr, "pipeline %d: ipc4_pcm_params failed %d", ppl_icd->id, ret);
			} else {
				struct comp_dev *cd = pipeline_get_endpoint_comp(ppl_icd);

				if (cd && cd->pipeline) {
					ret = pipeline_prepare(cd->pipeline, cd);
					if (ret < 0)
						tr_err(&ipc_tr, "pipeline %d: prepare failed %d", ppl_icd->id, ret);
					else
						ret = 0;
				}
			}
			break;
		case COMP_STATE_ACTIVE:
		case COMP_STATE_PAUSED:
		case COMP_STATE_PREPARE:
		case COMP_STATE_PRE_ACTIVE:
		case COMP_STATE_SUSPEND:
			/* No action needed */
			break;
		case COMP_STATE_READY:
			host = pipeline_get_host_dev(ppl_icd);
			if (host) {
				tr_info(&ipc_tr, "pipeline %d: set params host comp 0x%x", ppl_icd->id, host->id);
				ret = ipc4_pcm_params(host);
				if (ret < 0) {
					tr_err(&ipc_tr, "pipeline %d: ipc4_pcm_params failed %d", ppl_icd->id, ret);
				}
			} else {
				struct comp_dev *cd = pipeline_get_endpoint_comp(ppl_icd);

				if (cd && cd->pipeline) {
					ret = pipeline_prepare(cd->pipeline, cd);
					if (ret < 0)
						tr_err(&ipc_tr, "pipeline %d: prepare failed %d", ppl_icd->id, ret);
					else
						ret = 0;
				}
			}
			break;
		default:
			tr_err(&ipc_tr,
				    "pipeline %d: Invalid state for RUNNING: %d",
				    ppl_icd->id, status);
			return IPC4_INVALID_REQUEST;
		}
		break;
	case SOF_IPC4_PIPELINE_STATE_RESET:
		switch (status) {
		case COMP_STATE_INIT:
			tr_dbg(&ipc_tr, "pipeline %d: reset from init", ppl_icd->id);
			ret = ipc4_pipeline_complete(ipc, ppl_icd->id, cmd);
			break;
		case COMP_STATE_READY:
		case COMP_STATE_ACTIVE:
		case COMP_STATE_PAUSED:
		case COMP_STATE_PREPARE:
		case COMP_STATE_PRE_ACTIVE:
		case COMP_STATE_SUSPEND:
			/* No action needed */
			break;
		default:
			ipc_cmd_err(&ipc_tr,
				    "pipeline %d: Invalid state for RESET: %d",
				    ppl_icd->id, status);
			return IPC4_INVALID_REQUEST;
		}

		break;
	case SOF_IPC4_PIPELINE_STATE_PAUSED:
		switch (status) {
		case COMP_STATE_INIT:
			tr_dbg(&ipc_tr, "pipeline %d: pause from init", ppl_icd->id);
			ret = ipc4_pipeline_complete(ipc, ppl_icd->id, cmd);
			break;
		default:
			/* No action needed */
			break;
		}

		break;
	case SOF_IPC4_PIPELINE_STATE_EOS:
		if (status != COMP_STATE_ACTIVE) {
			ipc_cmd_err(&ipc_tr, "pipeline %d: Invalid state for EOS: %d",
				    ppl_icd->id, status);
			return IPC4_INVALID_REQUEST;
		}
		pipeline_set_eos(ppl_icd->pipeline, true);
		return 0; /* Must return here. Any other transition clears expect_eos. */
	/* special case - TODO */
	case SOF_IPC4_PIPELINE_STATE_SAVED:
	case SOF_IPC4_PIPELINE_STATE_ERROR_STOP:
	default:
		ipc_cmd_err(&ipc_tr, "pipeline %d: unsupported trigger cmd: %d",
			    ppl_icd->id, cmd);
		return IPC4_INVALID_REQUEST;
	}

	if (ret < 0)
		return IPC4_INVALID_REQUEST;

	pipeline_set_eos(ppl_icd->pipeline, false);

	return 0;
}

int ipc4_pipeline_trigger(struct ipc_comp_dev *ppl_icd, uint32_t cmd, bool *delayed)
{
	struct ipc_comp_dev *host;
	struct comp_dev *trigger_cd = NULL;
	int status;
	int ret;

	status = ppl_icd->pipeline->status;
	tr_dbg(&ipc_tr, "pipeline %d: initial state: %d, cmd: %d", ppl_icd->id,
	       status, cmd);

	if (status == COMP_STATE_INIT)
		return 0;

	trigger_cd = pipeline_get_endpoint_comp(ppl_icd);
	if (!trigger_cd)
		return IPC4_INVALID_RESOURCE_ID;

	host = pipeline_get_host_dev(ppl_icd);

	switch (cmd) {
	case SOF_IPC4_PIPELINE_STATE_RUNNING:
		/* init params when pipeline is complete or reset */
		switch (status) {
		case COMP_STATE_ACTIVE:
		case COMP_STATE_PRE_ACTIVE:
			/* nothing to do if the pipeline is already running */
			return 0;
		case COMP_STATE_INIT:
		case COMP_STATE_READY:
		case COMP_STATE_PREPARE:
		case COMP_STATE_SUSPEND:
			cmd = COMP_TRIGGER_PRE_START;
			break;
		case COMP_STATE_PAUSED:
			cmd = COMP_TRIGGER_PRE_RELEASE;
			break;
		default:
			ipc_cmd_err(&ipc_tr,
				    "pipeline %d: Invalid state for RUNNING: %d",
				    ppl_icd->id, status);
			return IPC4_INVALID_REQUEST;
		}
		break;
	case SOF_IPC4_PIPELINE_STATE_RESET:
		switch (status) {
		case COMP_STATE_ACTIVE:
		case COMP_STATE_PAUSED:
		case COMP_STATE_PREPARE:
		case COMP_STATE_PRE_ACTIVE:
		case COMP_STATE_SUSPEND:
			cmd = COMP_TRIGGER_STOP;
			break;
		default:
			return 0;
		}
		break;
	case SOF_IPC4_PIPELINE_STATE_PAUSED:
		switch (status) {
		case COMP_STATE_INIT:
		case COMP_STATE_READY:
		case COMP_STATE_PAUSED:
		case COMP_STATE_SUSPEND:
			return 0;
		default:
			cmd = COMP_TRIGGER_PAUSE;
			break;
		}

		break;
	case SOF_IPC4_PIPELINE_STATE_EOS:
		/* EOS handled in ipc4_pipeline_prepare */
		return 0;
	default:
		ipc_cmd_err(&ipc_tr, "pipeline %d: unsupported trigger cmd: %d",
			    ppl_icd->id, cmd);
		return IPC4_INVALID_REQUEST;
	}

	/*
	 * We're handling a pipeline-trigger event, this means that we're in a
	 * performance-critical context. Set a marker, so that if any cold code,
	 * calling assert_can_be_cold() is called on this flow between the
	 * mem_hot_path_start_watching() - mem_hot_path_stop_watching()
	 * brackets, the latter will generate an error / trigger a panic.
	 */
	dbg_path_hot_confirm();

	bool is_endpoint = pipeline_is_endpoint(trigger_cd->pipeline);

	if (!is_endpoint) {
		/*
		 * Hostless internal pipelines (e.g. background keyword detection or internal
		 * processing chains feeding arbiters or modules without a host or DAI copier)
		 * have no host DMA or DAI hardware to delay IPC replies.
		 * Execute the trigger and reset synchronously inline.
		 */
		ret = pipeline_trigger_run(trigger_cd->pipeline, trigger_cd, cmd);
		if (ret < 0) {
			ipc_cmd_err(&ipc_tr, "pipeline %d: trigger cmd %d failed with: %d",
				    ppl_icd->id, cmd, ret);
			return IPC4_PIPELINE_STATE_NOT_SET;
		}

		switch (cmd) {
		case COMP_TRIGGER_PRE_START:
		case COMP_TRIGGER_START:
		case COMP_TRIGGER_PRE_RELEASE:
		case COMP_TRIGGER_RELEASE:
			trigger_cd->pipeline->status = COMP_STATE_ACTIVE;
			pipeline_schedule_copy(trigger_cd->pipeline, 0);
			break;
		case COMP_TRIGGER_PAUSE:
			pipeline_schedule_cancel(trigger_cd->pipeline);
			trigger_cd->pipeline->status = COMP_STATE_PAUSED;
			break;
		case COMP_TRIGGER_STOP:
			pipeline_schedule_cancel(trigger_cd->pipeline);
			trigger_cd->pipeline->status = COMP_STATE_READY;
			ret = pipeline_reset(trigger_cd->pipeline, trigger_cd);
			if (ret < 0 && ret != PPL_STATUS_PATH_STOP)
				return IPC4_INVALID_REQUEST;
			break;
		default:
			break;
		}

		*delayed = false;
		return 0;
	}

	/* trigger the endpoint component (host or DAI) */
	ret = pipeline_trigger(trigger_cd->pipeline, trigger_cd, cmd);
	if (ret < 0) {
		ipc_cmd_err(&ipc_tr, "pipeline %d: trigger cmd %d failed with: %d",
			    ppl_icd->id, cmd, ret);
		ret = IPC4_PIPELINE_STATE_NOT_SET;
	} else if (ret == PPL_STATUS_SCHEDULED) {
		tr_dbg(&ipc_tr, "pipeline %d: trigger cmd %d is delayed",
		       ppl_icd->id, cmd);
		*delayed = true;
		ret = 0;
	} else if (cmd == COMP_TRIGGER_STOP) {
		/*
		 * reset the pipeline components if STOP trigger is executed in
		 * the same thread.
		 * Otherwise, the pipeline will be reset after the STOP trigger
		 * has finished executing in the pipeline task.
		 */
		struct comp_dev *reset_cd = host ? host->cd : trigger_cd;

		ret = pipeline_reset(reset_cd->pipeline, reset_cd);
		if (ret < 0 && ret != PPL_STATUS_PATH_STOP)
			ret = IPC4_INVALID_REQUEST;
		else
			ret = 0;
	} else {
		ret = 0;
	}

	return ret;
}

__cold const struct ipc4_pipeline_set_state_data *ipc4_get_pipeline_data_wrapper(void)
{
	assert_can_be_cold();

	return ipc4_get_pipeline_data();
}

int ipc4_pipeline_id_get(struct ipc4_message_request *ipc4,
			 struct ipc4_pipeline_set_state *state,
			 const uint32_t **ppl_id, unsigned int *ppl_count)
{
	if (!state->extension.r.multi_ppl) {
		if (ppl_count)
			*ppl_count = 1;
		if (ppl_id)
			*ppl_id = NULL;
		return state->primary.r.ppl_id;
	}

	const struct ipc4_pipeline_set_state_data *ppl_data = ipc4_get_pipeline_data();
	unsigned int cnt = ppl_data->pipelines_count;

	/*
	 * pipelines_count is read straight from the host-provided
	 * mailbox payload, so cap it at what the mailbox can
	 * physically hold. Anything larger means the host promised
	 * more ppl_id[] entries than fit in MAILBOX_HOSTBOX, and
	 * dereferencing the flex array would read out of bounds.
	 */
	if (cnt > (MAILBOX_HOSTBOX_SIZE - sizeof(struct ipc4_pipeline_set_state_data)) /
	    sizeof(uint32_t)) {
		ipc_cmd_err(&ipc_tr, "ipc: pipelines_count %u exceeds mailbox bound",
			    cnt);
		return -EINVAL;
	}
	sys_cache_data_invd_range((void *)ppl_data->ppl_id,
				  sizeof(int) * cnt);
	if (ppl_count)
		*ppl_count = cnt;
	if (ppl_id)
		*ppl_id = ppl_data->ppl_id;

	return ppl_data->ppl_id[0];
}

/**
 * \brief Process SET_PIPELINE_STATE IPC4 message (prepare + trigger phases).
 * @param[in] ipc4 IPC4 message request.
 * @return 0 on success, IPC4 error code otherwise.
 */
int ipc4_set_pipeline_state(struct ipc4_message_request *ipc4)
{
	struct ipc4_pipeline_set_state state;
	struct ipc_comp_dev *ppl_icd;
	struct ipc *ipc = ipc_get();
	uint32_t cmd, ppl_count;
	unsigned int id;
	const uint32_t *ppl_id;
	bool use_idc = false;
	uint32_t idx;
	int ret;
	int i;

	state.primary.dat = ipc4->primary.dat;
	state.extension.dat = ipc4->extension.dat;
	cmd = state.primary.r.ppl_state;

	ret = ipc4_pipeline_id_get(ipc4, &state, &ppl_id, &ppl_count);
	if (ret < 0)
		return IPC4_ERROR_INVALID_PARAM;

	if (ppl_count == 1) {
		id = ret;
		ppl_id = &id;
	}

	for (i = 0; i < ppl_count; i++) {
		ppl_icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_PIPELINE,
						 ppl_id[i], IPC_COMP_IGNORE_REMOTE);
		if (!ppl_icd) {
			tr_err(&ipc_tr, "ipc: comp %d not found", ppl_id[i]);
			return IPC4_INVALID_RESOURCE_ID;
		}

		if (i) {
			if (ppl_icd->core != idx)
				use_idc = true;
		} else {
			idx = ppl_icd->core;
		}
	}

	/* Run the prepare phase on the pipelines */
	for (i = 0; i < ppl_count; i++) {
		ppl_icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_PIPELINE,
						 ppl_id[i], IPC_COMP_IGNORE_REMOTE);
		if (!ppl_icd) {
			ipc_cmd_err(&ipc_tr, "ipc: comp %d not found", ppl_id[i]);
			return IPC4_INVALID_RESOURCE_ID;
		}

		/* Pass IPC to target core
		 * or use idc if more than one core used
		 */
		if (!cpu_is_me(ppl_icd->core)) {
			if (use_idc) {
				struct idc_msg msg = { IDC_MSG_PPL_STATE,
					IDC_MSG_PPL_STATE_EXT(ppl_id[i],
							      IDC_PPL_STATE_PHASE_PREPARE),
					ppl_icd->core,
					sizeof(cmd), &cmd, };

				ret = idc_send_msg(&msg, IDC_BLOCKING);
			} else {
				return ipc4_process_on_core(ppl_icd->core, false);
			}
		} else {
			ret = ipc4_pipeline_prepare(ppl_icd, cmd);
		}

		if (ret != 0)
			return ret;
	}

	/* Run the trigger phase on the pipelines */
	for (i = 0; i < ppl_count; i++) {
		bool delayed = false;

		ppl_icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_PIPELINE,
						 ppl_id[i], IPC_COMP_IGNORE_REMOTE);
		if (!ppl_icd) {
			ipc_cmd_err(&ipc_tr, "ipc: comp %d not found", ppl_id[i]);
			return IPC4_INVALID_RESOURCE_ID;
		}

		/* Pass IPC to target core
		 * or use idc if more than one core used
		 */
		if (!cpu_is_me(ppl_icd->core)) {
			if (use_idc) {
				struct idc_msg msg = { IDC_MSG_PPL_STATE,
					IDC_MSG_PPL_STATE_EXT(ppl_id[i],
							      IDC_PPL_STATE_PHASE_TRIGGER),
					ppl_icd->core,
					sizeof(cmd), &cmd, };

				ret = idc_send_msg(&msg, IDC_BLOCKING);
			} else {
				return ipc4_process_on_core(ppl_icd->core, false);
			}
		} else {
			ipc_compound_pre_start(state.primary.r.type);
			ret = ipc4_pipeline_trigger(ppl_icd, cmd, &delayed);
			ipc_compound_post_start(state.primary.r.type, ret, delayed);
		}

		if (ret != 0)
			return ret;
	}

	return IPC4_SUCCESS;
}

#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * Run the given SET_PIPELINE_STATE phase(s) for the single pipeline of the
 * forwarded message. Used, when the kernel splits a multi-pipeline request,
 * spanning multiple cores, into per-core parts.
 */
static int ipc4_set_pipeline_state_phase(struct ipc4_message_request *ipc4, uint32_t phase)
{
	struct ipc4_pipeline_set_state state;
	struct ipc_comp_dev *ppl_icd;
	uint32_t cmd;
	int ret;

	state.primary.dat = ipc4->primary.dat;
	state.extension.dat = ipc4->extension.dat;
	cmd = state.primary.r.ppl_state;

	ppl_icd = ipc_get_comp_by_ppl_id(ipc_get(), COMP_TYPE_PIPELINE,
					 state.primary.r.ppl_id, IPC_COMP_IGNORE_REMOTE);
	if (!ppl_icd) {
		ipc_cmd_err(&ipc_tr, "ipc: comp %d not found", state.primary.r.ppl_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	if (phase & IDC_PPL_STATE_PHASE_PREPARE) {
		ret = ipc4_pipeline_prepare(ppl_icd, cmd);
		if (ret != 0)
			return ret;
	}

	if (phase & IDC_PPL_STATE_PHASE_TRIGGER) {
		bool delayed = false;

		ipc_compound_pre_start(state.primary.r.type);
		ret = ipc4_pipeline_trigger(ppl_icd, cmd, &delayed);
		ipc_compound_post_start(state.primary.r.type, ret, delayed);
		if (ret != 0)
			return ret;
	}

	return IPC4_SUCCESS;
}
#endif /* CONFIG_SOF_USERSPACE_LL */

#if CONFIG_COMP_CHAIN_DMA
/**
 * @brief Process GLB_CHAIN_DMA in any execution context.
 *
 * Creates the chain DMA component on the first message for a host DMA
 * channel and changes its state.
 *
 * @param ipc4 Pointer to the IPC4 message request (primary + extension)
 * @param drv  Chain DMA component driver, looked up by the kernel
 * @return IPC4 status code (0 on success)
 */
__cold int ipc4_process_chain_dma(struct ipc4_message_request *ipc4,
				  const struct comp_driver *drv)
{
	struct ipc_comp_dev *cdma_comp;
	struct ipc *ipc = ipc_get();
	const struct ipc4_chain_dma *cdma = (const struct ipc4_chain_dma *)ipc4;
	int comp_id;
	int ret;

	assert_can_be_cold();

	comp_id = IPC4_COMP_ID(cdma->primary.r.host_dma_id + IPC4_MAX_MODULE_COUNT, 0);
	cdma_comp = ipc_get_comp_by_id(ipc, comp_id);

	if (!cdma_comp) {
		/*
		 * Nothing to do when the chainDMA is not allocated and asked to
		 * be freed
		 */
		if (!cdma->primary.r.allocate && !cdma->primary.r.enable)
			return IPC4_SUCCESS;

		ret = ipc4_chain_manager_create(drv, cdma);
		if (ret < 0)
			return IPC4_FAILURE;

		cdma_comp = ipc_get_comp_by_id(ipc, comp_id);
		if (!cdma_comp)
			return IPC4_FAILURE;

		ret = ipc4_chain_dma_state(cdma_comp->cd, cdma);
		if (ret < 0) {
			comp_free(cdma_comp->cd);
			list_item_del(&cdma_comp->list);
			sof_heap_free(sof_sys_user_heap_get(), cdma_comp);
			return IPC4_FAILURE;
		}

		return IPC4_SUCCESS;
	}

	ret = ipc4_chain_dma_state(cdma_comp->cd, cdma);
	if (ret < 0)
		return IPC4_INVALID_CHAIN_STATE_TRANSITION;

	return IPC4_SUCCESS;
}
#endif /* CONFIG_COMP_CHAIN_DMA */

/**
 * @brief Process MOD_CONFIG_GET or MOD_CONFIG_SET in any execution context.
 *
 * Looks up the target component by module_id:instance_id, verifies the
 * driver supports get_attribute/set_attribute, and dispatches the
 * operation. For GET, the retrieved value is written to @p reply_ext.
 *
 * Callable from both the IPC kernel task and the IPC user thread.
 *
 * @param ipc4      Pointer to the IPC4 message request (primary + extension)
 * @param set       true for CONFIG_SET, false for CONFIG_GET
 * @param reply_ext Output: receives the extension value for CONFIG_GET (may be NULL for SET)
 * @return IPC4 status code (0 on success)
 */
__cold int ipc4_process_module_config(struct ipc4_message_request *ipc4,
				      bool set, uint32_t *reply_ext)
{
	struct ipc4_module_config *config = (struct ipc4_module_config *)ipc4;
	int (*function)(struct comp_dev *dev, uint32_t type, void *value);
	const struct comp_driver *drv;
	struct comp_dev *dev = NULL;
	int ret;

	tr_dbg(&ipc_tr, "%x : %x, set %d",
	       (uint32_t)config->primary.r.module_id, (uint32_t)config->primary.r.instance_id,
	       !!set);

	/* get component dev for non-basefw since there is no component dev for basefw */
	if (config->primary.r.module_id) {
		uint32_t comp_id;

		comp_id = IPC4_COMP_ID(config->primary.r.module_id, config->primary.r.instance_id);
		dev = ipc4_get_comp_dev(comp_id);
		if (!dev)
			return IPC4_INVALID_RESOURCE_ID;

		drv = dev->drv;

		/* Pass IPC to target core */
		if (!cpu_is_me(dev->ipc_config.core))
			return ipc4_process_on_core(dev->ipc_config.core, false);
	} else {
		/* BaseFW module has only 0th instance */
		if (config->primary.r.instance_id)
			return IPC4_INVALID_RESOURCE_ID;

		drv = ipc4_get_comp_drv(config->primary.r.module_id);
	}

	if (!drv)
		return IPC4_INVALID_RESOURCE_ID;

	function = set ? drv->ops.set_attribute : drv->ops.get_attribute;
	if (!function)
		return IPC4_INVALID_REQUEST;

	ret = function(dev, COMP_ATTR_IPC4_CONFIG, &config->extension.dat);
	if (ret < 0) {
		ipc_cmd_err(&ipc_tr, "%x : %x failed %d, set %u, param %x",
			    (uint32_t)config->primary.r.module_id,
			    (uint32_t)config->primary.r.instance_id, ret, !!set,
			    (uint32_t)config->extension.dat);
		ret = IPC4_INVALID_CONFIG_PARAM_ID;
	}

	if (!set && reply_ext)
		*reply_ext = config->extension.dat;

	return ret;
}

__cold void ipc4_prepare_for_kcontrol_get(struct comp_dev *dev, uint8_t param_id,
					  char *data_out, uint32_t data_size)
{
	const char *hostbox;

	hostbox = (const char *)MAILBOX_HOSTBOX_BASE;

	assert_can_be_cold();

	switch (param_id) {
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID:
	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
	case SOF_IPC4_BYTES_CONTROL_PARAM_ID:
		/* We have payload in hostbox */
		sys_cache_data_invd_range((void *)MAILBOX_HOSTBOX_BASE,
					  data_size);

		/* Copy the control payload header from inbox to outbox */
		memcpy_s(data_out, data_size, hostbox,
			 sizeof(struct sof_ipc4_control_msg_payload));
		break;
	default:
		break;
	}
}

__cold int ipc4_get_vendor_config_module_instance(struct comp_dev *dev,
						  const struct comp_driver *drv,
						  bool init_block,
						  bool final_block,
						  uint32_t *data_off_size,
						  char *data_out,
						  const char *data_in)
{
	const struct sof_tl * const input_tl = (struct sof_tl *)data_in;
	int ret;
	struct ipc4_vendor_error *error;

	assert_can_be_cold();

	if (init_block && final_block) {
		/* we use data_off_size as in/out,
		 *  save value to new variable so it can be used as out size
		 */
		const int tl_count = *data_off_size / sizeof(struct sof_tl);
		size_t produced_data = 0;

		for (int i = 0; i < tl_count; i++) {
			/* we go to next output tlv with each iteration */
			uint32_t data_off_size_local;
			struct sof_tlv *output_tlv = (struct sof_tlv *)(data_out + produced_data);

			/* the TLV header is written in front of the value, so it
			 * must fit in the DSPBOX together with max_length
			 */
			if (produced_data + sizeof(*output_tlv) + input_tl[i].max_length >
			    MAILBOX_DSPBOX_SIZE) {
				tr_err(&ipc_tr, "error: response payload bigger than DSPBOX size");
				return IPC4_FAILURE;
			}

			/* local size is in/out: max msg len goes in, msg len goes out */
			data_off_size_local = input_tl[i].max_length;
			ret = drv->ops.get_large_config(dev, input_tl[i].type,
							true,
							true,
							&data_off_size_local, output_tlv->value);
			if (ret) {
				/* This is how the reference firmware handled error here. Currently
				 * no memory is allocated for output in case of error,
				 * so this may be obsolete.
				 */
				error = (struct ipc4_vendor_error *)data_out;
				error->param_idx = input_tl[i].type;
				error->err_code = IPC4_FAILURE;
				*data_off_size = sizeof(*error);
				ipc_cmd_err(&ipc_tr, "error: get_large_config returned %d", ret);
				return IPC4_FAILURE;
			}

			/* update header */
			output_tlv->type = input_tl[i].type;
			output_tlv->length = data_off_size_local;
			produced_data += data_off_size_local + sizeof(*output_tlv);
		}
		*data_off_size = produced_data;
	} else {
		char *output_buffer;
		struct sof_tlv *tl_header;

		if (init_block) {
			/* the first block carries the TL header in front of the value */
			*data_off_size = MIN(input_tl->max_length,
					     MAILBOX_DSPBOX_SIZE - sizeof(*tl_header));
			output_buffer = data_out + sizeof(*tl_header);
		} else {
			output_buffer = data_out;
		}

		ret = drv->ops.get_large_config(dev, input_tl->type,
						init_block,
						final_block,
						data_off_size, output_buffer);

		/* on error report which param failed */
		if (ret) {
			error = (struct ipc4_vendor_error *)data_out;
			error->param_idx = input_tl->type;
			error->err_code = IPC4_FAILURE;
			*data_off_size = sizeof(*error);
			ipc_cmd_err(&ipc_tr, "error: get_large_config returned %d", ret);
			return IPC4_FAILURE;
		}

		/* for initial block update TL header */
		if (init_block) {
			/* we use tlv struct here for clarity, we have length not max_length */
			tl_header = (struct sof_tlv *)data_out;
			tl_header->type = input_tl->type;
			tl_header->length = *data_off_size;
			/* for initial block data_off_size includes also size of TL */
			*data_off_size += sizeof(*tl_header);
		}
	}
	return IPC4_SUCCESS;
}

#ifdef CONFIG_SOF_USERSPACE_LL
__cold static int ipc4_process_large_config_get(struct ipc4_message_request *ipc4,
						uint32_t *reply_ext,
						uint32_t *reply_tx_size,
						void **reply_tx_data)
{
	struct ipc4_module_large_config_reply reply;
	const struct ipc4_module_large_config *config =
		(const struct ipc4_module_large_config *)ipc4;
	char *data = ipc_get()->comp_data;
	const struct comp_driver *drv;
	struct comp_dev *dev = NULL;
	uint32_t data_offset;
	int ret;

	assert_can_be_cold();

	tr_dbg(&ipc_tr, "%x : %x",
	       (uint32_t)config->primary.r.module_id, (uint32_t)config->primary.r.instance_id);

	/* get component dev for non-basefw since there is no
	 * component dev for basefw
	 */
	if (config->primary.r.module_id) {
		uint32_t comp_id;

		comp_id = IPC4_COMP_ID(config->primary.r.module_id,
				       config->primary.r.instance_id);
		dev = ipc4_get_comp_dev(comp_id);
		if (!dev)
			return IPC4_MOD_INVALID_ID;

		drv = dev->drv;

		/* Multicore disabled for userspace forwarding;
		 * non-userspace path retains ipc4_process_on_core()
		 */
	} else {
		drv = ipc4_get_comp_drv(config->primary.r.module_id);
	}

	if (!drv)
		return IPC4_MOD_INVALID_ID;

	if (!drv->ops.get_large_config)
		return IPC4_INVALID_REQUEST;

	data_offset = config->extension.r.data_off_size;

	/* check for vendor param first */
	if (config->extension.r.large_param_id == VENDOR_CONFIG_PARAM) {
		/* data_off_size is a 20-bit host-controlled field, so it can
		 * claim far more than the hostbox can physically hold.
		 */
		if (data_offset > MAILBOX_HOSTBOX_SIZE) {
			ipc_cmd_err(&ipc_tr, "data_off_size %u exceeds mailbox bound",
				    data_offset);
			return IPC4_INVALID_CONFIG_DATA_STRUCT;
		}
		/* For now only vendor_config case uses payload from hostbox */
		sys_cache_data_invd_range((void *)MAILBOX_HOSTBOX_BASE,
					  config->extension.r.data_off_size);
		ret = ipc4_get_vendor_config_module_instance(dev, drv,
							     config->extension.r.init_block,
							     config->extension.r.final_block,
							     &data_offset,
							     data,
							     (const char *)MAILBOX_HOSTBOX_BASE);
	} else {
		ipc4_prepare_for_kcontrol_get(dev, config->extension.r.large_param_id,
					      data, data_offset);

		ret = drv->ops.get_large_config(dev, config->extension.r.large_param_id,
						config->extension.r.init_block,
						config->extension.r.final_block,
						&data_offset, data);
	}

	/* set up ipc4 error code for reply data */
	if (ret < 0)
		ret = IPC4_MOD_INVALID_ID;

	/* Copy host config and overwrite */
	reply.extension.dat = config->extension.dat;
	reply.extension.r.data_off_size = data_offset;

	/* The last block, no more data */
	if (!config->extension.r.final_block && data_offset < SOF_IPC_MSG_MAX_SIZE)
		reply.extension.r.final_block = 1;

	/* Indicate last block if error occurs */
	if (ret)
		reply.extension.r.final_block = 1;

	/* no need to allocate memory for reply msg */
	if (ret)
		return ret;

	/* A module must not report more reply data than the DSP mailbox can hold. */
	if (data_offset > MAILBOX_DSPBOX_SIZE) {
		ipc_cmd_err(&ipc_tr, "reply size %u exceeds mailbox bound", data_offset);
		return IPC4_INVALID_CONFIG_DATA_STRUCT;
	}

	/* Output via parameters instead of msg_reply */
	*reply_ext = reply.extension.dat;
	*reply_tx_size = data_offset;
	*reply_tx_data = data;
	return ret;
}
#endif

__cold int ipc4_set_vendor_config_module_instance(struct comp_dev *dev,
						  const struct comp_driver *drv,
						  uint32_t module_id,
						  uint32_t instance_id,
						  bool init_block,
						  bool final_block,
						  uint32_t data_off_size,
						  const char *data)
{
	int ret;

	assert_can_be_cold();

	/* Validate host-controlled payload size before any use or arithmetic. */
	if (data_off_size > MAILBOX_HOSTBOX_SIZE) {
		tr_err(&ipc_tr, "data_off_size greater than mailbox %u > %u",
		       data_off_size, (uint32_t)MAILBOX_HOSTBOX_SIZE);
		return IPC4_INVALID_CONFIG_DATA_STRUCT;
	}
	if (init_block && data_off_size < sizeof(struct sof_tlv)) {
		tr_err(&ipc_tr, "init_block data_off_size too small %u < %zu",
		       data_off_size, sizeof(struct sof_tlv));
		return IPC4_INVALID_CONFIG_DATA_STRUCT;
	}

	/* Old FW comment: bursted configs */
	if (init_block && final_block) {
		const struct sof_tlv *tlv = (struct sof_tlv *)data;

		/* ===Iterate over payload===
		 * Payload can have multiple sof_tlv structures inside,
		 * You can find how many by checking payload size (data_off_size)
		 * Here we just set pointer end_offset to the end of data
		 * and iterate until we reach that
		 */
		const uint8_t *end_offset = (const uint8_t *)data + data_off_size;

		while ((const uint8_t *)tlv < end_offset) {
			size_t remaining = (size_t)(end_offset - (const uint8_t *)tlv);

			/* the TLV header must fit in the payload before any of
			 * its fields are read, else the header read itself runs
			 * past the end of the hostbox
			 */
			if (remaining < sizeof(struct sof_tlv))
				return IPC4_INVALID_REQUEST;

			/* check for invalid length */
			if (!tlv->length)
				return IPC4_INVALID_CONFIG_DATA_LEN;

			/* Validate the value fits within the remaining payload
			 * to prevent OOB access and pointer wraparound on
			 * 32-bit arithmetic (CWE-190).
			 */
			if (tlv->length > remaining - sizeof(struct sof_tlv))
				return IPC4_INVALID_REQUEST;

			ret = drv->ops.set_large_config(dev, tlv->type, init_block,
				final_block, tlv->length, tlv->value);
			if (ret < 0) {
				ipc_cmd_err(&ipc_tr, "failed to set large_config_module_instance %x : %x",
					    (uint32_t)module_id, (uint32_t)instance_id);
				return IPC4_INVALID_RESOURCE_ID;
			}
			/* Move pointer to the end of this tlv (aligned) */
			tlv = (struct sof_tlv *)((const uint8_t *)tlv +
				sizeof(struct sof_tlv) + ALIGN_UP(tlv->length, 4));
		}
		return IPC4_SUCCESS;
	}
	/* else, !(init_block && final_block) */
	const struct sof_tlv *tlv = (struct sof_tlv *)data;
	uint32_t param_id = 0;

	if (init_block) {
		/* for initial block use param_id from tlv
		 * move pointer and size to end of the tlv
		 */
		param_id = tlv->type;
		data += sizeof(struct sof_tlv);
		data_off_size -= sizeof(struct sof_tlv);
	}
	return drv->ops.set_large_config(dev, param_id, init_block, final_block,
					 data_off_size, data);
}

__cold int ipc4_process_large_config_set(struct ipc4_message_request *ipc4)
{
	const struct ipc4_module_large_config *config =
		(const struct ipc4_module_large_config *)ipc4;
	struct comp_dev *dev = NULL;
	const struct comp_driver *drv;
	int ret;

	assert_can_be_cold();

	sys_cache_data_invd_range((void *)MAILBOX_HOSTBOX_BASE,
				  config->extension.r.data_off_size);
	tr_dbg(&ipc_tr, "%x : %x",
	       (uint32_t)config->primary.r.module_id, (uint32_t)config->primary.r.instance_id);

	if (config->primary.r.module_id) {
		uint32_t comp_id;

		comp_id = IPC4_COMP_ID(config->primary.r.module_id, config->primary.r.instance_id);
		dev = ipc4_get_comp_dev(comp_id);
		if (!dev)
			return IPC4_MOD_INVALID_ID;

		drv = dev->drv;

		/* Multicore disabled for userspace forwarding;
		 * non-userspace path retains ipc4_process_on_core()
		 */
	} else {
		drv = ipc4_get_comp_drv(config->primary.r.module_id);
	}

	if (!drv)
		return IPC4_MOD_INVALID_ID;

	if (!drv->ops.set_large_config)
		return IPC4_INVALID_REQUEST;

	/* check for vendor param first */
	if (config->extension.r.large_param_id == VENDOR_CONFIG_PARAM) {
		ret = ipc4_set_vendor_config_module_instance(dev, drv,
							     (uint32_t)config->primary.r.module_id,
							     (uint32_t)config->primary.r.instance_id,
							     config->extension.r.init_block,
							     config->extension.r.final_block,
							     config->extension.r.data_off_size,
							     (const char *)MAILBOX_HOSTBOX_BASE);
	} else {
		const char *data = (const char *)MAILBOX_HOSTBOX_BASE;
		ret = drv->ops.set_large_config(dev, config->extension.r.large_param_id,
			config->extension.r.init_block, config->extension.r.final_block,
			config->extension.r.data_off_size, data);
		if (ret < 0) {
			ipc_cmd_err(&ipc_tr, "failed to set large_config_module_instance %x : %x",
				    (uint32_t)config->primary.r.module_id,
				    (uint32_t)config->primary.r.instance_id);
			ret = IPC4_INVALID_RESOURCE_ID;
		}
	}

	return ret;
}

#ifdef CONFIG_SOF_USERSPACE_LL
/*
 * IPC4 implementation of the user-thread dispatch hook. Runs in the
 * user-space IPC thread; reconstructs the IPC4 message from the forwarded
 * words and executes the privilege-separated part of each command.
 */
int ipc_user_thread_dispatch(struct ipc_user *ipc_user)
{
	struct ipc4_message_request msg;
	int result = -EINVAL;

	/* Reconstruct the IPC4 message from copied words */
	msg.primary.dat = ipc_user->ipc_msg_pri;
	msg.extension.dat = ipc_user->ipc_msg_ext;

	ipc_user->reply_ext = 0;

	if (msg.primary.r.msg_tgt == SOF_IPC4_MESSAGE_TARGET_MODULE_MSG) {
		/* Module message dispatch */
		switch (msg.primary.r.type) {
		case SOF_IPC4_MOD_CONFIG_GET:
			result = ipc4_process_module_config(&msg, false,
							    &ipc_user->reply_ext);
			break;
		case SOF_IPC4_MOD_CONFIG_SET:
			result = ipc4_process_module_config(&msg, true, NULL);
			break;
		case SOF_IPC4_MOD_BIND: {
			struct ipc4_module_bind_unbind bu;

			result = memcpy_s(&bu, sizeof(bu), &msg, sizeof(msg));
			if (result < 0)
				break;

			result = ipc4_comp_connect(ipc_user->ipc, &bu);
			break;
		}
		case SOF_IPC4_MOD_UNBIND: {
			struct ipc4_module_bind_unbind bu;

			result = memcpy_s(&bu, sizeof(bu), &msg, sizeof(msg));
			if (result < 0)
				break;

			result = ipc4_comp_disconnect(ipc_user->ipc, &bu);
			break;
		}
		case SOF_IPC4_MOD_INIT_INSTANCE: {
			/* User thread creates the component —
			 * drv->ops.create() runs in user-space so untrusted
			 * module code does not execute with kernel privileges.
			 *
			 * init_drv = original kernel pointer
			 */
			const struct comp_driver *drv = ipc_user->init_drv;
			struct comp_dev *kdev = ipc_user->init_dev;

			ipc_user->init_drv = NULL;
			ipc_user->init_dev = NULL;

			/* created by the kernel (DP module), only add it here */
			if (kdev) {
				struct ipc4_module_init_instance mi;

				result = memcpy_s(&mi, sizeof(mi), &msg, sizeof(msg));
				if (result < 0)
					break;

				/* the ID and core of the request: the DP thread can write kdev */
				result = ipc4_add_comp_dev_as(kdev,
							      IPC4_COMP_ID(mi.primary.r.module_id,
									   mi.primary.r.instance_id),
							      mi.extension.r.core_id);
				/* in user mode, see comp_new_ipc4() */
				if (result == IPC4_SUCCESS)
					comp_update_ibs_obs_cpc(kdev);
				break;
			}

			if (!drv) {
				result = IPC4_MOD_NOT_INITIALIZED;
				break;
			}

			struct comp_dev *dev = comp_new_ipc4_user(&msg, drv);

			if (!dev) {
				result = IPC4_MOD_NOT_INITIALIZED;
				break;
			}

			result = ipc4_add_comp_dev(dev);
			if (result != IPC4_SUCCESS)
				break;

			comp_update_ibs_obs_cpc(dev);

			result = 0;
			break;
		}
		case SOF_IPC4_MOD_DELETE_INSTANCE: {
			struct ipc4_module_delete_instance module;
			uint32_t comp_id;

			memcpy_s(&module, sizeof(module), &msg, sizeof(msg));
			comp_id = IPC4_COMP_ID(module.primary.r.module_id,
					       module.primary.r.instance_id);
			result = ipc_comp_free(ipc_user->ipc, comp_id);
			if (result < 0)
				result = IPC4_INVALID_RESOURCE_ID;
			break;
		}
		case SOF_IPC4_MOD_LARGE_CONFIG_GET:
			result = ipc4_process_large_config_get(&msg,
							       &ipc_user->reply_ext,
							       &ipc_user->reply_tx_size,
							       &ipc_user->reply_tx_data);
			break;
		case SOF_IPC4_MOD_LARGE_CONFIG_SET:
			result = ipc4_process_large_config_set(&msg);
			break;
		default:
			LOG_ERR("IPC user: unsupported module cmd type %d",
				msg.primary.r.type);
			result = -EINVAL;
			break;
		}
	} else {
		/* Global message dispatch */
		switch (msg.primary.r.type) {
		case SOF_IPC4_GLB_CREATE_PIPELINE:
			result = ipc_pipeline_new(ipc_user->ipc,
						  (ipc_pipe_new *)&msg);
			break;
		case SOF_IPC4_GLB_DELETE_PIPELINE: {
			struct ipc4_pipeline_delete *pipe =
				(struct ipc4_pipeline_delete *)&msg;

			result = ipc_pipeline_free(ipc_user->ipc,
						   pipe->primary.r.instance_id);
			break;
		}
#if CONFIG_COMP_CHAIN_DMA
		case SOF_IPC4_GLB_CHAIN_DMA: {
			/* driver looked up by the kernel, see ipc4_route_chain_dma() */
			const struct comp_driver *drv = ipc_user->init_drv;

			ipc_user->init_drv = NULL;
			result = ipc4_process_chain_dma(&msg, drv);
			break;
		}
#endif
		case SOF_IPC4_GLB_SET_PIPELINE_STATE:
			if (ipc_user->ppl_phase)
				result = ipc4_set_pipeline_state_phase(&msg, ipc_user->ppl_phase);
			else
				result = ipc4_set_pipeline_state(&msg);
			break;
		default:
			LOG_ERR("IPC user: unsupported glb cmd type %d",
				msg.primary.r.type);
			result = -EINVAL;
			break;
		}
	}

	return result;
}
#endif /* CONFIG_SOF_USERSPACE_LL */
