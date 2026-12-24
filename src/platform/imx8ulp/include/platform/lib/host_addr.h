/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2021 NXP
 *
 * Zhang Peng <peng.zhang_8@nxp.com>
 */

/**
 * \file platform/lib/host_addr.h
 * \brief Translation between the DSP and the host addresses of SDRAM0
 *
 * User-space code can include this, through sof/lib/host_addr.h. The rest
 * of the platform memory map is in platform/lib/memory.h.
 */

#ifndef __PLATFORM_LIB_HOST_ADDR_H__
#define __PLATFORM_LIB_HOST_ADDR_H__

/* physical DSP address */
#define SDRAM0_BASE	0x1a000000

/* physical address in Arm side */
#define MEM_RESERVED    0x8e000000

#define host_to_local(addr) (SDRAM0_BASE + ((addr) - MEM_RESERVED))
#define local_to_host(addr) (MEM_RESERVED + ((addr) - SDRAM0_BASE))

#endif /* __PLATFORM_LIB_HOST_ADDR_H__ */
