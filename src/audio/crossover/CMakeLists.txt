# SPDX-License-Identifier: BSD-3-Clause

# The crossover filter is a library shared with the multiband DRC
if(CONFIG_COMP_CROSSOVER_LIB STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(lib_llext ${PROJECT_BINARY_DIR}/aux1_crossover_llext)
  add_dependencies(app aux1_crossover)
elseif(CONFIG_COMP_CROSSOVER_LIB)
  add_local_sources(sof crossover_common.c)
endif()

if(CONFIG_COMP_CROSSOVER STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(llext ${PROJECT_BINARY_DIR}/crossover_llext)
  add_dependencies(app crossover)
  return()
endif()

add_local_sources(sof crossover.c)
add_local_sources(sof crossover_generic.c)
if(CONFIG_IPC_MAJOR_3)
	add_local_sources(sof crossover_ipc3.c)
elseif(CONFIG_IPC_MAJOR_4)
	add_local_sources(sof crossover_ipc4.c)
endif()
