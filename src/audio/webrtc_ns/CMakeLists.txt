# SPDX-License-Identifier: BSD-3-Clause

if(CONFIG_COMP_WEBRTC_NS STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(llext ${PROJECT_BINARY_DIR}/webrtc_ns_llext)
  add_dependencies(app webrtc_ns)
else()
  add_local_sources(sof webrtc_ns.c)
  if(CONFIG_COMP_WEBRTC_NS_STUB)
    add_local_sources(sof webrtc_ns-stub.c)
  else()
    if(NOT DEFINED SOF_WEBRTC_APM_SRC_DIR)
      set(SOF_WEBRTC_APM_SRC_DIR "${sof_top_dir}/../modules/audio/webrtc-apm"
          CACHE PATH "webrtc-audio-processing 0.3.x source directory")
    endif()
    cmake_path(NORMAL_PATH SOF_WEBRTC_APM_SRC_DIR)

    zephyr_include_directories(
      "${SOF_WEBRTC_APM_SRC_DIR}"
      "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns/include"
    )

    zephyr_compile_definitions(
      WEBRTC_ARCH_32_BITS
      WEBRTC_ARCH_LITTLE_ENDIAN
    )

    if(CONFIG_WEBRTC_NS_BACKEND_NSX)
      set(_ns_dir "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns")
      set(_spl_dir "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/common_audio/signal_processing")
      set(_ns_srcs
        "${_ns_dir}/noise_suppression_x.c"
        "${_ns_dir}/nsx_core.c"
        "${_ns_dir}/nsx_core_c.c"
        "${_spl_dir}/energy.c"
        "${_spl_dir}/copy_set_operations.c"
        "${_spl_dir}/get_scaling_square.c"
      )

      zephyr_include_directories("${_ns_dir}/include")
      add_local_sources(sof webrtc_ns-nsx.c webrtc_ns-shims.c ${_ns_srcs})

      # The built-in real AEC already builds the rest of the signal processing
      # library, and one copy of each file is enough.
      if(NOT CONFIG_COMP_WEBRTC_AEC OR CONFIG_COMP_WEBRTC_AEC_STUB)
        foreach(_f complex_bit_reverse complex_fft real_fft min_max_operations
                   spl_sqrt_floor division_operations vector_scaling_operations spl_init)
          add_local_sources(sof "${_spl_dir}/${_f}.c")
          list(APPEND _ns_srcs "${_spl_dir}/${_f}.c")
        endforeach()
      endif()

      set_source_files_properties(
        ${_ns_srcs}
        TARGET_DIRECTORY modules_sof
        PROPERTIES COMPILE_OPTIONS "-Wno-double-promotion;-Wno-implicit-function-declaration;-Dmalloc=webrtc_ns_malloc;-Dcalloc=webrtc_ns_calloc;-Dfree=webrtc_ns_free"
      )
    else()
      add_local_sources(sof webrtc_ns-webrtc.c webrtc_ns-shims.c)
      add_local_sources(sof
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns/noise_suppression.c"
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns/ns_core.c"
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/common_audio/fft4g.c"
      )
      set_source_files_properties(
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns/noise_suppression.c"
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/modules/audio_processing/ns/ns_core.c"
        "${SOF_WEBRTC_APM_SRC_DIR}/webrtc/common_audio/fft4g.c"
        TARGET_DIRECTORY modules_sof
        PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/webrtc_ns-mathdecl.h;-Wno-double-promotion;-Wno-implicit-function-declaration;-Dmalloc=webrtc_ns_malloc;-Dcalloc=webrtc_ns_calloc;-Dfree=webrtc_ns_free"
      )
    endif()
  endif()
endif()
