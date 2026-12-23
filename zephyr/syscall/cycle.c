// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <sof/lib/cycle.h>
#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>

/**
 * \brief Userspace verification wrapper for sof_cycle_get_64().
 *
 * The system call takes no arguments and only reads the hardware timer,
 * so there is nothing to validate.
 *
 * @return Current value of the 64-bit hardware cycle counter.
 */
static inline uint64_t z_vrfy_sof_cycle_get_64(void)
{
	return z_impl_sof_cycle_get_64();
}
#include <zephyr/syscalls/sof_cycle_get_64_mrsh.c>
