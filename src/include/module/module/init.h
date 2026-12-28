/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2023 Intel Corporation. All rights reserved.
 */

/**
 * @file module/init.h
 * @brief Built-in audio module initialization macro.
 * @ingroup module_api
 */

#ifndef __MODULE_MODULE_INIT_H__
#define __MODULE_MODULE_INIT_H__

#ifdef __ZEPHYR__
#include <zephyr/init.h>

#define SOF_MODULE_INIT(name, init) \
static int zephyr_##name##_init(void) \
{ \
	init(); \
	return 0; \
} \
SYS_INIT(zephyr_##name##_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY)
#else
#define SOF_MODULE_INIT(name, init)
#endif

#endif /* __MODULE_MODULE_INIT_H__ */
