/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Kernel-only record of the IPC4 pipelines and modules that the IPC user
 * threads created, kept by the IPC4 message routing in
 * src/kernel/ipc/ipc4/handler-ll-user.c with CONFIG_SOF_USERSPACE_LL. Kernel
 * code uses it instead of the IPC component list, which user threads can
 * write.
 */

#ifndef __SOF_KERNEL_IPC_IPC4_ROUTE_H__
#define __SOF_KERNEL_IPC_IPC4_ROUTE_H__

#include <stdbool.h>
#include <stdint.h>

#if CONFIG_SOF_USERSPACE_LL && CONFIG_IPC_MAJOR_4
/**
 * @brief Check whether the last state set on any pipeline was RUNNING.
 * @return true if a pipeline is running.
 */
bool ipc4_route_any_ppl_active(void);

/**
 * \brief Ends the pause and reset requests of the current IPC message.
 * \param[in] success The message completed: the pipelines are inactive now.
 */
void ipc4_route_state_done(bool success);

/**
 * @brief Check whether a pipeline exists.
 * @param[in] ppl_id Pipeline ID.
 * @return true if the pipeline was created and not deleted.
 */
bool ipc4_route_ppl_exists(uint32_t ppl_id);
#endif

#endif /* __SOF_KERNEL_IPC_IPC4_ROUTE_H__ */
