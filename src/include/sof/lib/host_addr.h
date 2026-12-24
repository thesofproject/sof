/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

/**
 * \file sof/lib/host_addr.h
 * \brief Translation between the DSP and the host addresses of DSP memory
 *
 * local_to_host() gives the address that the host and the DMA engines use
 * for a DSP address, host_to_local() the reverse. They are the same except
 * on the platforms whose user-space platform/lib/host_addr.h defines them.
 */

#ifndef __SOF_LIB_HOST_ADDR_H__
#define __SOF_LIB_HOST_ADDR_H__

#if CONFIG_IMX8ULP
#include <platform/lib/host_addr.h>
#else
#define host_to_local(addr) (addr)
#define local_to_host(addr) (addr)
#endif

#endif /* __SOF_LIB_HOST_ADDR_H__ */
