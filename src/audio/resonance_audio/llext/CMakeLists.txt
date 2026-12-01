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

  sof_llext_build("resonance_audio"
    SOURCES ../resonance_audio.c
            ../resonance_audio-real.c
            ../resonance_shims.c
    INCLUDES "${CMAKE_CURRENT_LIST_DIR}/.."
    CFLAGS -DLLEXT_MODULE -DLL_EXTENSION_BUILD
    LIBS_PATH "${RESONANCE_AUDIO_INSTALL_DIR}/lib"
    LIBS resonance_audio_dsp
    LIB openmodules
  )

  add_dependencies(resonance_audio_llext_lib resonance_audio_ext)
  add_dependencies(resonance_audio resonance_audio_ext)
endif()
