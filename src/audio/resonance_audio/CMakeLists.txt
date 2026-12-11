# SPDX-License-Identifier: BSD-3-Clause

if(CONFIG_COMP_RESONANCE_AUDIO STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(llext ${PROJECT_BINARY_DIR}/resonance_audio_llext)
  add_dependencies(app resonance_audio)
else()
  add_local_sources(sof resonance_audio.c)
  if(CONFIG_COMP_RESONANCE_AUDIO_STUB)
    add_local_sources(sof resonance_audio-stub.c)
  else()
    include(${CMAKE_CURRENT_LIST_DIR}/resonance_audio.cmake)
    add_local_sources(sof resonance_audio-real.c resonance_shims.c)
    add_dependencies(modules_sof resonance_audio_ext)
    target_link_libraries(modules_sof PUBLIC
      "${RESONANCE_AUDIO_INSTALL_DIR}/lib/libresonance_audio_dsp.a")
  endif()
endif()
