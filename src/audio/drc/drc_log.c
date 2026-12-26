// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2024 Intel Corporation.

#include <zephyr/llext/symbol.h>
#include <sof/lib/uuid.h>
#include <zephyr/logging/log.h>
#include <user/trace.h>

SOF_DEFINE_REG_UUID(drc);
LOG_MODULE_REGISTER(drc, CONFIG_SOF_LOG_LEVEL);
/* unused with Zephyr, generates no output */
EXPORT_SYMBOL(log_const_drc);
#ifdef CONFIG_LOG_RUNTIME_FILTERING
EXPORT_SYMBOL(log_dynamic_drc);
#endif
