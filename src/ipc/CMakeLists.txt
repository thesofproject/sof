# SPDX-License-Identifier: BSD-3-Clause

if (CONFIG_IPC_MAJOR_4)
	add_subdirectory(ipc4)
endif()

# Common to the Zephyr and host builds
add_local_sources(sof
	ipc-common.c
	ipc-helper.c
)

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

# component IDC messages, see src/kernel/idc/idc.c
add_local_sources_ifdef(CONFIG_SMP sof idc-comp.c)

endif() # Zephyr
