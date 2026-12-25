# SPDX-License-Identifier: BSD-3-Clause

if(CONFIG_COMP_STEAMAUDIO STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(llext ${PROJECT_BINARY_DIR}/steamaudio_llext)
  add_dependencies(app steamaudio)
else()
  add_local_sources(sof steamaudio.c)
  if(CONFIG_COMP_STEAMAUDIO_STUB)
    add_local_sources(sof steamaudio-stub.c)
  else()
    include(${CMAKE_CURRENT_LIST_DIR}/steamaudio_valve.cmake)
    add_local_sources(sof steamaudio-real.c steamaudio_shims.c)
    add_dependencies(modules_sof steamaudio_ext)
    target_link_libraries(modules_sof PUBLIC
      "${STEAMAUDIO_INSTALL_DIR}/lib/libsteamaudio_dsp.a")
  endif()
endif()
