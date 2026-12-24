// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright 2026 Intel Corporation.

#include <sof/audio/component.h>
#include <sof/audio/kpb.h>
#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

/**
 * \brief Userspace verification wrapper for kpb_notifier_schedule().
 *
 * Only scalar arguments are passed, their ranges are checked by the
 * implementation, so no memory access validation is required.
 *
 * \param[in] id Client ID, i.e. the KPB output pin.
 * \param[in] drain_req Requested draining length in milliseconds.
 * \return 0 on success, negative error code otherwise.
 */
static inline int z_vrfy_kpb_notifier_schedule(uint32_t id, uint32_t drain_req)
{
	return z_impl_kpb_notifier_schedule(id, drain_req);
}
#include <zephyr/syscalls/kpb_notifier_schedule_mrsh.c>

/**
 * \brief Userspace verification wrapper for kpb_cli_q_get().
 *
 * Only the KPB takes requests, in its LL and IPC threads, so that a client
 * cannot take the requests of the others.
 *
 * \param[out] cli Draining request, written by the kernel.
 * \return 0 on success, -ENOMSG if the queue is empty.
 */
static inline int z_vrfy_kpb_cli_q_get(struct kpb_client *cli)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);
	K_OOPS(K_SYSCALL_MEMORY_WRITE(cli, sizeof(*cli)));
	return z_impl_kpb_cli_q_get(cli);
}
#include <zephyr/syscalls/kpb_cli_q_get_mrsh.c>

/**
 * \brief Userspace verification wrapper for kpb_cli_q_add().
 *
 * The KPB is created by the IPC thread. The kernel only stores the pointer
 * and compares it, it never dereferences it, so it needs no validation.
 *
 * \param[in] dev KPB.
 * \return 0 on success, -EBUSY if another KPB is connected.
 */
static inline int z_vrfy_kpb_cli_q_add(struct comp_dev *dev)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);
	return z_impl_kpb_cli_q_add(dev);
}
#include <zephyr/syscalls/kpb_cli_q_add_mrsh.c>

/**
 * \brief Userspace verification wrapper for kpb_cli_q_remove().
 *
 * \param[in] dev KPB connected with kpb_cli_q_add(), only compared.
 */
static inline void z_vrfy_kpb_cli_q_remove(struct comp_dev *dev)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);
	z_impl_kpb_cli_q_remove(dev);
}
#include <zephyr/syscalls/kpb_cli_q_remove_mrsh.c>

/**
 * \brief Userspace verification wrapper for kpb_d0ix_prevent().
 *
 * Only the KPB starts draining, in its LL and IPC threads.
 */
static inline void z_vrfy_kpb_d0ix_prevent(void)
{
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_INFRA);
	z_impl_kpb_d0ix_prevent();
}
#include <zephyr/syscalls/kpb_d0ix_prevent_mrsh.c>
