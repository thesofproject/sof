# Copyright (c) 2026 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_COMP_STEAMAUDIO_STUB)
  sof_llext_build("steamaudio"
    SOURCES ../steamaudio.c
            ../steamaudio-stub.c
    LIB openmodules
  )
else()
  include(${CMAKE_CURRENT_LIST_DIR}/../steamaudio_valve.cmake)

  set(_sa_llext_cflags -DLLEXT_MODULE -DLL_EXTENSION_BUILD)
  if("${ARCH}" STREQUAL "xtensa" AND CMAKE_C_COMPILER_ID MATCHES "Clang" AND NOT CONFIG_FPU)
    list(APPEND _sa_llext_cflags "SHELL:-Xclang -target-feature -Xclang -fp")
  endif()

  sof_llext_build("steamaudio"
    SOURCES ../steamaudio.c
            ../steamaudio-real.c
            ../steamaudio_shims.c
    INCLUDES "${CMAKE_CURRENT_LIST_DIR}/.."
    CFLAGS ${_sa_llext_cflags}
    LIBS_PATH "${STEAMAUDIO_INSTALL_DIR}/lib"
    LIBS steamaudio_dsp
    LIB openmodules
  )

  add_dependencies(steamaudio_llext_lib steamaudio_ext)
  add_dependencies(steamaudio steamaudio_ext)
endif()
