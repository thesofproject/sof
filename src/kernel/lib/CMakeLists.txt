# SPDX-License-Identifier: BSD-3-Clause

# The kernel parts of src/lib/dma.c and dai.c, built with them, and the
# notifier, which only kernel code uses
set(common_files dma-kernel.c dai-kernel.c notifier.c)

add_local_sources(sof ${common_files})

if(CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL)
  add_local_sources(sof cpu-clk-manager.c)
endif()

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

  if(NOT CONFIG_SOF_ZEPHYR_NO_SOF_CLOCK)
    add_local_sources(sof clk.c)
  endif()

endif()
