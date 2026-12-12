# Copyright (c) 2026 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_COMP_WEBRTC_AEC_STUB)
  sof_llext_build("webrtc_aec"
    SOURCES ../webrtc_aec.c
            ../webrtc_aec-stub.c
  )
else()
  include(${CMAKE_CURRENT_LIST_DIR}/../webrtc_aec.cmake)

  # AEC3 is not available as LLEXT, see WEBRTC_AEC_BACKEND_AEC3
  set(_aec_backend_glue "")
  if(CONFIG_WEBRTC_AEC_BACKEND_FLOAT)
    list(APPEND _aec_backend_glue ../webrtc_aec-aec.c ../webrtc_aec-math.c)
  endif()
  if(CONFIG_WEBRTC_AEC_BACKEND_AECM)
    list(APPEND _aec_backend_glue ../webrtc_aec-aecm.c)
  endif()

  sof_llext_build("webrtc_aec"
    SOURCES ../webrtc_aec.c
            ${_aec_backend_glue}
            ../webrtc_aec-shims.c
    INCLUDES "${WEBRTC_AECM_INSTALL_DIR}/include"
             "${SOF_WEBRTC_APM_SRC_DIR}"
             "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/common_audio/signal_processing/include"
    LIBS_PATH "${WEBRTC_AECM_INSTALL_DIR}/lib"
    LIBS webrtc_aecm
  )

  add_dependencies(webrtc_aec_llext_lib webrtc_aecm_ext)
  add_dependencies(webrtc_aec webrtc_aecm_ext)
endif()
