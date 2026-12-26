// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Provides the kernel `ipc` Zephyr log module registration for standalone
// ztest applications that link src/kernel/ipc/ipc3/helper.c without
// src/kernel/ipc/ipc-common-kernel.c.

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ipc, CONFIG_SOF_LOG_LEVEL);
