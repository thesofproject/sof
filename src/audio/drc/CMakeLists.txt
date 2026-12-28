# SPDX-License-Identifier: BSD-3-Clause

# The DRC algorithm is a library shared with the multiband DRC
if(CONFIG_COMP_DRC_LIB STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(lib_llext ${PROJECT_BINARY_DIR}/aux1_drc_llext)
  add_dependencies(app aux1_drc)
elseif(CONFIG_COMP_DRC_LIB)
  add_local_sources(sof
    drc_common.c
    drc_generic.c
    drc_hifi3.c
    drc_hifi4.c
    drc_arm.c
    drc_riscv.c
    drc_math_generic.c
    drc_math_hifi3.c
    drc_math_arm.c
    drc_math_riscv.c
    )
endif()

if(CONFIG_COMP_DRC STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(llext ${PROJECT_BINARY_DIR}/drc_llext)
  add_dependencies(app drc)
else()
  add_local_sources(sof drc.c)
endif()

if(NOT CONFIG_COMP_DRC STREQUAL "n")
  add_local_sources(sof drc_log.c)
endif()
