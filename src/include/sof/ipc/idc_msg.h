/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2018 Intel Corporation. All rights reserved.
 *
 * Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>
 */

/**
 * \file sof/ipc/idc_msg.h
 * \brief IDC message format, for code that sends IDC messages
 *
 * User-space code can include this header. The IDC driver and its
 * kernel-only state are in sof/kernel/idc.h.
 */

#ifndef __ZEPHYR_RTOS_IDC_MSG_H__
#define __ZEPHYR_RTOS_IDC_MSG_H__

#include <zephyr/sys/util.h>
#include <stdint.h>
#ifdef CONFIG_SOF_USERSPACE_LL
#include <zephyr/kernel.h>
#endif

/** \brief IDC send blocking flag. */
#define IDC_BLOCKING		0

/** \brief IDC send non-blocking flag. */
#define IDC_NON_BLOCKING	1

/** \brief IDC send core power up flag. */
#define IDC_POWER_UP		2

/** \brief IDC send core power down flag. */
#define IDC_POWER_DOWN		3

/** \brief IDC message type. */
#define IDC_TYPE_SHIFT		24
#define IDC_TYPE_MASK		0x7f
#define IDC_TYPE(x)		(((x) & IDC_TYPE_MASK) << IDC_TYPE_SHIFT)

/** \brief IDC message header. */
#define IDC_HEADER_MASK		0xffffff
#define IDC_HEADER(x)		((x) & IDC_HEADER_MASK)

/** \brief IDC message extension. */
#define IDC_EXTENSION_MASK	0x3fffffff
#define IDC_EXTENSION(x)	((x) & IDC_EXTENSION_MASK)

/** \brief IDC power down message. */
#define IDC_MSG_POWER_DOWN	IDC_TYPE(0x2)

/** \brief IDC notify message. */
#define IDC_MSG_NOTIFY		IDC_TYPE(0x3)
#define IDC_MSG_NOTIFY_EXT	IDC_EXTENSION(0x0)

/** \brief IDC IPC processing message. */
#define IDC_MSG_IPC		IDC_TYPE(0x4)
#define IDC_MSG_IPC_EXT		IDC_EXTENSION(0x0)

/** \brief IDC component params message. */
#define IDC_MSG_PARAMS		IDC_TYPE(0x5)
#define IDC_MSG_PARAMS_EXT(x)	IDC_EXTENSION(x)

/** \brief IDC component prepare message. */
#define IDC_MSG_PREPARE		IDC_TYPE(0x6)
#define IDC_MSG_PREPARE_EXT(x)	IDC_EXTENSION(x)

/** \brief IDC component trigger message. */
#define IDC_MSG_TRIGGER		IDC_TYPE(0x7)
#define IDC_MSG_TRIGGER_EXT(x)	IDC_EXTENSION(x)

/** \brief IDC component reset message. */
#define IDC_MSG_RESET		IDC_TYPE(0x8)
#define IDC_MSG_RESET_EXT(x)	IDC_EXTENSION(x)

/** \brief IDC prepare D0ix message. */
#define IDC_MSG_PREPARE_D0ix		IDC_TYPE(0x9)

#define IDC_MSG_BIND IDC_TYPE(0xD)
#define IDC_MSG_UNBIND IDC_TYPE(0xE)
#define IDC_MSG_GET_ATTRIBUTE IDC_TYPE(0xF)

/** \brief IDC component delete message. */
#define IDC_MSG_FREE		IDC_TYPE(0x10)
#define IDC_MSG_FREE_EXT(x)	IDC_EXTENSION(x)

/** \brief IDC pipeline set state message. */
#define IDC_MSG_PPL_STATE		IDC_TYPE(0xC)
#define IDC_PPL_STATE_PPL_ID_SHIFT	0
#define IDC_PPL_STATE_PPL_ID_MASK	GENMASK(23, 0)
#define IDC_PPL_STATE_PHASE_SHIFT	24
#define IDC_PPL_STATE_PHASE_MASK	GENMASK(27, 24)
#define IDC_PPL_STATE_PHASE_SET(x)	(((x) << IDC_PPL_STATE_PHASE_SHIFT) &	\
					 IDC_PPL_STATE_PHASE_MASK)
#define IDC_PPL_STATE_PHASE_GET(x)	(((x) & IDC_PPL_STATE_PHASE_MASK) >>	\
					 IDC_PPL_STATE_PHASE_SHIFT)
#define IDC_PPL_STATE_PHASE_PREPARE	BIT(0)
#define IDC_PPL_STATE_PHASE_TRIGGER	BIT(1)
#define IDC_PPL_STATE_PHASE_ONESHOT	(IDC_PPL_STATE_PHASE_PREPARE |		\
					 IDC_PPL_STATE_PHASE_TRIGGER)

#define IDC_MSG_PPL_STATE_EXT(_ppl_id, _action)						\
					IDC_EXTENSION(((_ppl_id) & IDC_PPL_STATE_PPL_ID_MASK) |	\
					IDC_PPL_STATE_PHASE_SET(_action))

/** \brief Decodes IDC message type. */
#define iTS(x)	(((x) >> IDC_TYPE_SHIFT) & IDC_TYPE_MASK)

/** \brief IDC message. */
struct idc_msg {
	uint32_t header;	/**< header value */
	uint32_t extension;	/**< extension value */
	uint32_t core;		/**< core id */
	uint32_t size;		/**< payload size in bytes */
	const void *payload;	/**< pointer to payload data */
};

/**
 * \brief Sends an IDC message to another core, from kernel code.
 *
 * Kernel-only: kernel code calls this, not idc_send_msg(), which in
 * user-space LL builds references the user-space cross-core path.
 */
int idc_send_msg_kernel(struct idc_msg *msg, uint32_t mode);

/* component and pipeline messages, user-space code */
int idc_cmd_comp(const struct idc_msg *msg, void *payload);

#ifdef CONFIG_SOF_USERSPACE_LL
/* cross-core component messages between the user-space IPC and LL threads */
int ipc_user_xcore_send(const struct idc_msg *msg);
#endif

/**
 * \brief Sends an IDC message to another core.
 *
 * For code that can run in user threads. In user-space LL builds, user
 * threads cannot use IDC, which is kernel-only: their messages are passed to
 * the IPC user thread of the target core instead, in user-space code.
 */
static inline int idc_send_msg(struct idc_msg *msg, uint32_t mode)
{
#ifdef CONFIG_SOF_USERSPACE_LL
	if (k_is_user_context())
		return ipc_user_xcore_send(msg);
#endif
	return idc_send_msg_kernel(msg, mode);
}

#endif /* __ZEPHYR_RTOS_IDC_MSG_H__ */
