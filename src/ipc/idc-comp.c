// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Intel Corporation. All rights reserved.
//
// Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>

/*
 * IDC messages for components and pipelines on another core. They run the
 * component ops, so this is user-space code: with user-space LL the IPC user
 * thread of the target core runs it, for the messages that the IPC and LL
 * user threads pass to it with ipc_user_xcore_send(). Without user-space LL
 * the kernel IDC thread runs it, see idc_cmd().
 */

#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/ipc/msg.h>
#include <sof/ipc/topology.h>
#include <sof/lib/uuid.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/schedule/schedule.h>
#include <rtos/alloc.h>
#include <sof/ipc/idc_msg.h>
#include <rtos/task.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <errno.h>
#include <stdint.h>

LOG_MODULE_DECLARE(idc, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(idc_task);

static int idc_ipc4_bind(uint32_t comp_id, void *payload)
{
	struct ipc_comp_dev *ipc_dev;
	struct bind_info *bu = payload;

	ipc_dev = ipc_get_comp_by_id(ipc_get(), comp_id);
	if (!ipc_dev)
		return -ENODEV;

	return comp_bind(ipc_dev->cd, bu);
}

static int idc_ipc4_unbind(uint32_t comp_id, void *payload)
{
	struct ipc_comp_dev *ipc_dev;
	struct bind_info *bu = payload;

	ipc_dev = ipc_get_comp_by_id(ipc_get(), comp_id);
	if (!ipc_dev)
		return -ENODEV;

	return comp_unbind(ipc_dev->cd, bu);
}

static int idc_get_attribute(uint32_t comp_id, void *payload)
{
	struct ipc_comp_dev *ipc_dev;
	struct get_attribute_remote_payload *get_attr_payload = payload;

	ipc_dev = ipc_get_comp_by_id(ipc_get(), comp_id);
	if (!ipc_dev)
		return -ENODEV;

	return comp_get_attribute(ipc_dev->cd, get_attr_payload->type, get_attr_payload->value);
}

/**
 * \brief Executes IDC component params message.
 * \param[in] comp_id Component id to have params set.
 * \return Error code.
 */
static int idc_params(uint32_t comp_id, void *payload)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ipc_dev;
	struct sof_ipc_stream_params *params = payload;
	int ret;

	ipc_dev = ipc_get_comp_by_id(ipc, comp_id);
	if (!ipc_dev)
		return -ENODEV;

	ret = comp_params(ipc_dev->cd, params);


	return ret;
}

static enum task_state comp_task(void *data)
{
	if (comp_copy(data) < 0)
		return SOF_TASK_STATE_COMPLETED;

	return SOF_TASK_STATE_RESCHEDULE;
}

/**
 * \brief Executes IDC component prepare message.
 * \param[in] comp_id Component id to be prepared.
 * \return Error code.
 */
static int idc_prepare(uint32_t comp_id)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ipc_dev;
	struct comp_dev *dev;
	int ret;

	ipc_dev = ipc_get_comp_by_id(ipc, comp_id);
	if (!ipc_dev)
		return -ENODEV;

	dev = ipc_dev->cd;

	/* we're running LL on different core, so allocate our own task */
	if (!dev->task && dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL) {
#ifdef CONFIG_SOF_USERSPACE_LL
		/* user-space LL modules must run on their pipeline core */
		LOG_ERR("comp %#x: LL module on a remote core", comp_id);
		ret = -EINVAL;
		goto out;
#endif
		/* allocate task for shared component */
		dev->task = sof_heap_alloc(dev->drv->user_heap, SOF_MEM_FLAG_USER,
					   sizeof(*dev->task), 0);
		if (!dev->task) {
			ret = -ENOMEM;
			goto out;
		}

		memset(dev->task, 0, sizeof(*dev->task));
		ret = schedule_task_init_ll(dev->task,
					    SOF_UUID(idc_task_uuid),
					    SOF_SCHEDULE_LL_TIMER,
					    dev->priority, comp_task, dev,
					    dev->ipc_config.core, 0);
		if (ret < 0) {
			sof_heap_free(dev->drv->user_heap, dev->task);
			dev->task = NULL;
			goto out;
		}
	}

	ret = comp_prepare(ipc_dev->cd);

out:

	return ret;
}

/**
 * \brief Executes IDC component trigger message.
 * \param[in] comp_id Component id to be triggered.
 * \return Error code.
 */
static int idc_trigger(uint32_t comp_id, void *payload)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ipc_dev;
	uint32_t cmd = *(uint32_t *)payload;

	ipc_dev = ipc_get_comp_by_id(ipc, comp_id);
	if (!ipc_dev)
		return -ENODEV;

	return comp_trigger(ipc_dev->cd, cmd);
}

/**
 * \brief Executes IDC component reset message.
 * \param[in] comp_id Component id to be reset.
 * \return Error code.
 */
static int idc_reset(uint32_t comp_id)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ipc_dev;
	int ret;

	ipc_dev = ipc_get_comp_by_id(ipc, comp_id);
	if (!ipc_dev)
		return -ENODEV;

	ret = comp_reset(ipc_dev->cd);

	return ret;
}

/**
 * \brief Executes IDC component reset message.
 * \param[in] comp_id Component id to be reset.
 * \return Error code.
 */
static int idc_comp_free(uint32_t comp_id)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *icd;
	int ret;

	icd = ipc_get_comp_by_id(ipc, comp_id);
	if (!icd)
		return -ENODEV;

	ret = ipc_comp_free(ipc, comp_id);
	return ret;
}

#ifndef CONFIG_SOF_USERSPACE_LL
/**
 * \brief Executes IDC pipeline set state message.
 * \param[in] ppl_id Pipeline id to be triggered.
 * \return Error code.
 */
static int idc_ppl_state(uint32_t ppl_id, uint32_t phase, void *payload)
{
	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ppl_icd;
	uint32_t cmd = *(uint32_t *)payload;

	ppl_icd = ipc_get_comp_by_ppl_id(ipc, COMP_TYPE_PIPELINE, ppl_id, IPC_COMP_IGNORE_REMOTE);
	if (!ppl_icd) {
		LOG_ERR("idc: comp %d not found", ppl_id);
		return IPC4_INVALID_RESOURCE_ID;
	}

	/* if no phase specified, correct it to be a ONESHOT */
	if (!phase)
		phase = IDC_PPL_STATE_PHASE_ONESHOT;

	if (phase & IDC_PPL_STATE_PHASE_PREPARE) {
		int ret;

		ret = ipc4_pipeline_prepare(ppl_icd, cmd);
		if (ret)
			return ret;
	}

	if (phase & IDC_PPL_STATE_PHASE_TRIGGER) {
		bool delayed = false;

		return ipc4_pipeline_trigger(ppl_icd, cmd, &delayed);
	}

	return 0;
}
#endif

/**
 * \brief Executes a component or pipeline IDC message.
 * \param[in] msg IDC message.
 * \param[in,out] payload Message payload.
 * \return Error code.
 *
 * With user-space LL only the component messages, that the IPC and LL user
 * threads send, are supported.
 */
int idc_cmd_comp(const struct idc_msg *msg, void *payload)
{
	switch (iTS(msg->header)) {
	case iTS(IDC_MSG_BIND):
		return idc_ipc4_bind(msg->extension, payload);
	case iTS(IDC_MSG_UNBIND):
		return idc_ipc4_unbind(msg->extension, payload);
	case iTS(IDC_MSG_GET_ATTRIBUTE):
		return idc_get_attribute(msg->extension, payload);
	case iTS(IDC_MSG_FREE):
		return idc_comp_free(msg->extension);
	case iTS(IDC_MSG_PARAMS):
		return idc_params(msg->extension, payload);
	case iTS(IDC_MSG_PREPARE):
		return idc_prepare(msg->extension);
	case iTS(IDC_MSG_TRIGGER):
		return idc_trigger(msg->extension, payload);
	case iTS(IDC_MSG_RESET):
		return idc_reset(msg->extension);
#ifndef CONFIG_SOF_USERSPACE_LL
	case iTS(IDC_MSG_PPL_STATE):
		return idc_ppl_state(msg->extension & IDC_PPL_STATE_PPL_ID_MASK,
				     IDC_PPL_STATE_PHASE_GET(msg->extension), payload);
#endif
	default:
		LOG_ERR("unsupported msg->header = %#x", msg->header);
		return -EINVAL;
	}
}
