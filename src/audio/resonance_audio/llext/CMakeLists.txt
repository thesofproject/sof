# Copyright (c) 2026 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_COMP_RESONANCE_AUDIO_STUB)
  sof_llext_build("resonance_audio"
    SOURCES ../resonance_audio.c
            ../resonance_audio-stub.c
    LIB openmodules
  )
else()
  include(${CMAKE_CURRENT_LIST_DIR}/../resonance_audio.cmake)

  set(_res_llext_cflags -DLLEXT_MODULE -DLL_EXTENSION_BUILD)
  if("${ARCH}" STREQUAL "xtensa" AND CMAKE_C_COMPILER_ID MATCHES "Clang" AND NOT CONFIG_FPU)
    list(APPEND _res_llext_cflags "SHELL:-Xclang -target-feature -Xclang -fp")
  endif()

  sof_llext_build("resonance_audio"
    SOURCES ../resonance_audio.c
            ../resonance_audio-real.c
            ../resonance_shims.c
    INCLUDES "${CMAKE_CURRENT_LIST_DIR}/.."
    CFLAGS ${_res_llext_cflags}
    LIBS_PATH "${RESONANCE_AUDIO_INSTALL_DIR}/lib"
    LIBS resonance_audio_dsp
    LIB openmodules
  )

  add_dependencies(resonance_audio_llext_lib resonance_audio_ext)
  add_dependencies(resonance_audio resonance_audio_ext)
endif()
