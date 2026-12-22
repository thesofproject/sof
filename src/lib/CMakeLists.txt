# SPDX-License-Identifier: BSD-3-Clause

add_local_sources(sof notifier.c dma.c dai.c objpool.c)
if(CONFIG_SOF_VREGION_USER_HEAP OR CONFIG_SOF_VREGION_OWNER_HEAP)
  add_local_sources(sof vregion_user.c)
endif()
