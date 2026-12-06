# SPDX-License-Identifier: BSD-3-Clause
#
# Cross-build Google Resonance Audio (1st-order HOA + virtual surround + PFFFT)
# into ${RESONANCE_AUDIO_INSTALL_DIR}/lib/libresonance_audio.a for both built-in
# (=y) and modular LLEXT (=m) SOF targets.

if(NOT DEFINED SOF_RESONANCE_AUDIO_SRC_DIR)
  set(SOF_RESONANCE_AUDIO_SRC_DIR "${sof_top_dir}/../modules/audio/resonance-audio"
      CACHE PATH "Google Resonance Audio source directory")
endif()
cmake_path(NORMAL_PATH SOF_RESONANCE_AUDIO_SRC_DIR)

if(NOT EXISTS "${SOF_RESONANCE_AUDIO_SRC_DIR}/resonance_audio/graph/graph_manager.cc")
  message(FATAL_ERROR
    "resonance_audio: source not found at '${SOF_RESONANCE_AUDIO_SRC_DIR}'.\n"
    "Run 'west update' or pass -DSOF_RESONANCE_AUDIO_SRC_DIR=<path>.")
endif()

if(NOT EXISTS "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/eigen/Eigen/Dense")
  message(FATAL_ERROR
    "resonance_audio: Eigen not found under '${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/eigen'.")
endif()

if(NOT EXISTS "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/pffft/pffft.c")
  message(FATAL_ERROR
    "resonance_audio: PFFFT not found under '${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/pffft'.")
endif()

if(NOT DEFINED CMAKE_AR)
  set(_res_ar "ar")
else()
  set(_res_ar "${CMAKE_AR}")
endif()

if(NOT DEFINED CMAKE_OBJCOPY)
  set(_res_objcopy "objcopy")
else()
  set(_res_objcopy "${CMAKE_OBJCOPY}")
endif()

set(RESONANCE_AUDIO_INSTALL_DIR "${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-install"
    CACHE INTERNAL "resonance_audio: static library install prefix")

set(_res_mod_dir "${CMAKE_CURRENT_LIST_DIR}")
set(_res_ra_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/resonance_audio")
set(_res_eigen_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/eigen")
set(_res_pffft_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/pffft")

if("${ARCH}" STREQUAL "xtensa")
  if(CONFIG_LLEXT_BUILD_PIC)
    set(_res_arch_flags "-fPIC -mlongcalls -mtext-section-literals")
  else()
    set(_res_arch_flags "-fno-pic -fno-pie -mlongcalls -mtext-section-literals")
  endif()
else()
  set(_res_arch_flags "-fPIC")
endif()

set(_res_clang_fp_flags "")
if("${ARCH}" STREQUAL "xtensa" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
  if(CMAKE_C_COMPILER_TARGET)
    set(_res_target_flag "--target=${CMAKE_C_COMPILER_TARGET}")
  else()
    set(_res_target_flag "--target=xtensa")
  endif()
  set(_res_mcpu "")
  if(DEFINED XTENSA_CLANG_MCPU AND NOT "${XTENSA_CLANG_MCPU}" STREQUAL "")
    set(_res_mcpu "${XTENSA_CLANG_MCPU}")
  elseif(DEFINED XTENSA_CORE_ID AND NOT "${XTENSA_CORE_ID}" STREQUAL "")
    set(_res_mcpu "${XTENSA_CORE_ID}")
  elseif(DEFINED CMAKE_C_FLAGS AND "${CMAKE_C_FLAGS}" MATCHES "-mcpu=([^ ]+)")
    set(_res_mcpu "${CMAKE_MATCH_1}")
  elseif(DEFINED TOOLCHAIN_C_FLAGS AND "${TOOLCHAIN_C_FLAGS}" MATCHES "-mcpu=([^ ]+)")
    set(_res_mcpu "${CMAKE_MATCH_1}")
  elseif(DEFINED CONFIG_SOC_TOOLCHAIN_NAME)
    if("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace30_ptl")
      set(_res_mcpu "intel_ace30_adsp")
    elseif("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace15_mtpm")
      set(_res_mcpu "intel_ace15_adsp")
    elseif("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace40")
      set(_res_mcpu "intel_ace40_adsp")
    else()
      set(_res_mcpu "${CONFIG_SOC_TOOLCHAIN_NAME}")
    endif()
  endif()
  set(_res_arch_flags "${_res_target_flag} -fintegrated-as ${_res_arch_flags}")
  if(_res_mcpu)
    set(_res_arch_flags "${_res_arch_flags} -mcpu=${_res_mcpu}")
  endif()
  if(NOT CONFIG_FPU)
    set(_res_clang_fp_flags "-Xclang -target-feature -Xclang -fp")
  endif()
endif()

# Locate C++ stdlib headers when building on Xtensa without linking libstdc++.
set(_res_cxx_sys_inc "")
if(DEFINED CONFIG_SOC_TOOLCHAIN_NAME)
  set(_xtensa_target "${CONFIG_SOC_TOOLCHAIN_NAME}")
else()
  set(_xtensa_target "intel_ace30_ptl")
endif()

set(_sdk_cxx_dir "")
if(CMAKE_CXX_COMPILER)
  get_filename_component(_cxx_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(_cxx_tc_dir "${_cxx_bin_dir}" DIRECTORY)
  if(EXISTS "${_cxx_tc_dir}/xtensa-${_xtensa_target}_zephyr-elf/include/c++")
    set(_sdk_cxx_dir "${_cxx_tc_dir}/xtensa-${_xtensa_target}_zephyr-elf")
  elseif(EXISTS "${_cxx_tc_dir}/include/c++")
    set(_sdk_cxx_dir "${_cxx_tc_dir}")
  endif()
endif()
set(_res_sdk_root "")
if(DEFINED ENV{ZEPHYR_SDK_INSTALL_DIR})
  set(_res_sdk_root "$ENV{ZEPHYR_SDK_INSTALL_DIR}")
elseif(DEFINED ZEPHYR_SDK_INSTALL_DIR)
  set(_res_sdk_root "${ZEPHYR_SDK_INSTALL_DIR}")
endif()
if(NOT _sdk_cxx_dir AND _res_sdk_root)
  set(_sdk_cxx_dir "${_res_sdk_root}/gnu/xtensa-${_xtensa_target}_zephyr-elf/xtensa-${_xtensa_target}_zephyr-elf")
endif()
if(NOT _sdk_cxx_dir AND DEFINED XTENSA_CROSS_PREFIX AND NOT "${XTENSA_CROSS_PREFIX}" STREQUAL "")
  get_filename_component(_res_xt_bin "${XTENSA_CROSS_PREFIX}" DIRECTORY)
  get_filename_component(_res_xt_dir "${_res_xt_bin}" DIRECTORY)
  if(EXISTS "${_res_xt_dir}/xtensa-${_xtensa_target}_zephyr-elf/include")
    set(_sdk_cxx_dir "${_res_xt_dir}/xtensa-${_xtensa_target}_zephyr-elf")
  endif()
endif()
if(NOT _sdk_cxx_dir AND DEFINED CMAKE_EXE_LINKER_FLAGS AND "${CMAKE_EXE_LINKER_FLAGS}" MATCHES "--ld-path=([^ ]+)")
  get_filename_component(_res_ld_bin "${CMAKE_MATCH_1}" DIRECTORY)
  get_filename_component(_res_ld_dir "${_res_ld_bin}" DIRECTORY)
  if(EXISTS "${_res_ld_dir}/xtensa-${_xtensa_target}_zephyr-elf/include")
    set(_sdk_cxx_dir "${_res_ld_dir}/xtensa-${_xtensa_target}_zephyr-elf")
  endif()
endif()
if(_sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/include/c++")
  file(GLOB _sdk_cxx_ver_dirs LIST_DIRECTORIES true "${_sdk_cxx_dir}/include/c++/*")
  if(_sdk_cxx_ver_dirs)
    list(GET _sdk_cxx_ver_dirs 0 _sdk_cxx_ver_dir)
    set(_res_cxx_sys_inc "-isystem ${_sdk_cxx_ver_dir} -isystem ${_sdk_cxx_ver_dir}/xtensa-${_xtensa_target}_zephyr-elf -isystem ${_sdk_cxx_dir}/include")
  endif()
endif()

set(_res_sysroot_inc "")
if(CMAKE_SYSROOT)
  set(_res_sysroot_inc "--sysroot=${CMAKE_SYSROOT}")
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang" AND _sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/include")
  set(_res_sysroot_inc "--sysroot=${_sdk_cxx_dir}")
endif()

set(_res_sdk_libstdcxx "")
if(_sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/lib/libstdc++.a")
  set(_res_sdk_libstdcxx "${_sdk_cxx_dir}/lib/libstdc++.a")
endif()

set(_res_pffft_srcs
  "${_res_pffft_dir}/pffft.c"
  "${_res_pffft_dir}/fftpack.c"
)

set(_res_cxx_srcs
  "${_res_mod_dir}/resonance_wrapper.cpp"
  "${_res_mod_dir}/resonance_shims.cpp"
  "${_res_ra_dir}/dsp/sh_hrir_creator.cc"
  "${SOF_RESONANCE_AUDIO_SRC_DIR}/platforms/common/room_effects_utils.cc"
  "${_res_ra_dir}/ambisonics/ambisonic_binaural_decoder.cc"
  "${_res_ra_dir}/ambisonics/ambisonic_lookup_table.cc"
  "${_res_ra_dir}/ambisonics/associated_legendre_polynomials_generator.cc"
  "${_res_ra_dir}/ambisonics/foa_rotator.cc"
  "${_res_ra_dir}/ambisonics/hoa_rotator.cc"
  "${_res_ra_dir}/ambisonics/stereo_from_soundfield_converter.cc"
  "${_res_ra_dir}/base/audio_buffer.cc"
  "${_res_ra_dir}/base/channel_view.cc"
  "${_res_ra_dir}/base/misc_math.cc"
  "${_res_ra_dir}/base/simd_utils.cc"
  "${_res_ra_dir}/base/spherical_angle.cc"
  "${_res_ra_dir}/config/source_config.cc"
  "${_res_ra_dir}/dsp/biquad_filter.cc"
  "${_res_ra_dir}/dsp/channel_converter.cc"
  "${_res_ra_dir}/dsp/circular_buffer.cc"
  "${_res_ra_dir}/dsp/delay_filter.cc"
  "${_res_ra_dir}/dsp/distance_attenuation.cc"
  "${_res_ra_dir}/dsp/fft_manager.cc"
  "${_res_ra_dir}/dsp/filter_coefficient_generators.cc"
  "${_res_ra_dir}/dsp/fir_filter.cc"
  "${_res_ra_dir}/dsp/gain.cc"
  "${_res_ra_dir}/dsp/gain_mixer.cc"
  "${_res_ra_dir}/dsp/gain_processor.cc"
  "${_res_ra_dir}/dsp/mixer.cc"
  "${_res_ra_dir}/dsp/mono_pole_filter.cc"
  "${_res_ra_dir}/dsp/multi_channel_iir.cc"
  "${_res_ra_dir}/dsp/near_field_processor.cc"
  "${_res_ra_dir}/dsp/occlusion_calculator.cc"
  "${_res_ra_dir}/dsp/partitioned_fft_filter.cc"
  "${_res_ra_dir}/dsp/resampler.cc"
  "${_res_ra_dir}/dsp/shoe_box_room.cc"
  "${_res_ra_dir}/dsp/stereo_panner.cc"
  "${_res_ra_dir}/dsp/utils.cc"
  "${_res_ra_dir}/graph/ambisonic_binaural_decoder_node.cc"
  "${_res_ra_dir}/graph/ambisonic_mixing_encoder_node.cc"
  "${_res_ra_dir}/graph/buffered_source_node.cc"
  "${_res_ra_dir}/graph/foa_rotator_node.cc"
  "${_res_ra_dir}/graph/gain_mixer_node.cc"
  "${_res_ra_dir}/graph/gain_node.cc"
  "${_res_ra_dir}/graph/graph_manager.cc"
  "${_res_ra_dir}/graph/hoa_rotator_node.cc"
  "${_res_ra_dir}/graph/mixer_node.cc"
  "${_res_ra_dir}/graph/mono_from_soundfield_node.cc"
  "${_res_ra_dir}/graph/near_field_effect_node.cc"
  "${_res_ra_dir}/graph/occlusion_node.cc"
  "${_res_ra_dir}/graph/source_parameters_manager.cc"
  "${_res_ra_dir}/graph/stereo_mixing_panner_node.cc"
  "${_res_ra_dir}/node/processing_node.cc"
  "${_res_ra_dir}/node/sink_node.cc"
  "${_res_ra_dir}/node/source_node.cc"
  "${_res_ra_dir}/utils/buffer_crossfader.cc"
  "${_res_ra_dir}/utils/planar_interleaved_conversion.cc"
  "${_res_ra_dir}/utils/sample_type_conversion.cc"
  "${_res_ra_dir}/utils/sum_and_difference_processor.cc"
)
set(_res_room_reverb_def "-DRESONANCE_DISABLE_ROOM_REVERB=1")
if(CONFIG_RESONANCE_AUDIO_ROOM_REVERB)
  set(_res_room_reverb_def "")
  list(APPEND _res_cxx_srcs
    "${_res_ra_dir}/dsp/reflections_processor.cc"
    "${_res_ra_dir}/dsp/reverb_onset_compensator.cc"
    "${_res_ra_dir}/dsp/reverb_onset_update_processor.cc"
    "${_res_ra_dir}/dsp/spectral_reverb.cc"
    "${_res_ra_dir}/graph/reflections_node.cc"
    "${_res_ra_dir}/graph/reverb_node.cc"
  )
endif()

string(JOIN " " _res_pffft_srcs_str ${_res_pffft_srcs})
string(JOIN " " _res_cxx_srcs_str ${_res_cxx_srcs})

set(_res_cxx_compiler "${CMAKE_CXX_COMPILER}")
if(NOT _res_cxx_compiler)
  set(_res_cxx_compiler "${CMAKE_C_COMPILER}")
endif()

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-build.sh.tmp"
"#!/bin/sh
set -e
INST=\"${RESONANCE_AUDIO_INSTALL_DIR}\"
OBJ=\"${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-obj\"

rm -rf \"\$OBJ\" \"\$INST/lib/libresonance_audio_dsp.a\"
mkdir -p \"\$OBJ\" \"\$INST/lib\" \"\$INST/include\"

COMMON_FLAGS=\"-O3 ${_res_arch_flags} ${_res_clang_fp_flags} ${_res_sysroot_inc} -DNDEBUG -D_GNU_SOURCE -DM_PI=3.14159265358979323846 -DPFFFT_SIMD_DISABLE -DDISABLE_SIMD -DEIGEN_MPL2_ONLY -DEIGEN_NO_DEBUG -DEIGEN_DONT_VECTORIZE\"
INCS=\"-I${_res_mod_dir} -I${SOF_RESONANCE_AUDIO_SRC_DIR} -I${_res_ra_dir} -I${_res_eigen_dir} -I${_res_pffft_dir}\"
CFLAGS=\"\$COMMON_FLAGS \$INCS -Dmalloc=res_shim_malloc -Dcalloc=res_shim_calloc -Drealloc=res_shim_realloc -Dfree=res_shim_free -Wno-unused-function -Wno-double-promotion\"
CXXFLAGS=\"-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -DRESONANCE_EMBEDDED=1 -DRESONANCE_FOA_ONLY=1 ${_res_room_reverb_def} -include ${_res_mod_dir}/resonance_preinc.h \$COMMON_FLAGS ${_res_cxx_sys_inc} \$INCS -Wno-unused-function -Wno-double-promotion -Wno-deprecated-declarations -Wno-sign-compare\"

idx=0
for f in ${_res_pffft_srcs_str}; do
  bn=\$(basename \"\$f\" .c)
  ${CMAKE_C_COMPILER} \$CFLAGS -c \"\$f\" -o \"\$OBJ/\${idx}_\${bn}.o\"
  idx=\$((idx + 1))
done

for f in ${_res_cxx_srcs_str}; do
  bn=\$(basename \"\$f\")
  ${_res_cxx_compiler} \$CXXFLAGS -c \"\$f\" -o \"\$OBJ/\${idx}_\${bn}.o\"
  ${_res_objcopy} -R .init_array -R .rela.init_array \"\$OBJ/\${idx}_\${bn}.o\" 2>/dev/null || true
  idx=\$((idx + 1))
done

LIBSTDCXX_A=\$(${_res_cxx_compiler} ${_res_arch_flags} ${_res_sysroot_inc} -print-file-name=libstdc++.a 2>/dev/null || true)
if [ ! -f \"\$LIBSTDCXX_A\" ] && [ -f \"${_res_sdk_libstdcxx}\" ]; then
  LIBSTDCXX_A=\"${_res_sdk_libstdcxx}\"
fi
if [ -n \"\$LIBSTDCXX_A\" ] && [ -f \"\$LIBSTDCXX_A\" ]; then
  (cd \"\$OBJ\" && ${_res_ar} x \"\$LIBSTDCXX_A\" list.o tree.o 2>/dev/null || true)
fi

${_res_ar} rcs \"\$INST/lib/libresonance_audio_dsp.a\" \"\$OBJ\"/*.o
cp \"${_res_mod_dir}/resonance_wrapper.h\" \"\$INST/include/\"
")

configure_file("${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-build.sh.tmp"
  "${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-build.sh" COPYONLY)

add_custom_command(
  OUTPUT "${RESONANCE_AUDIO_INSTALL_DIR}/lib/libresonance_audio_dsp.a"
  COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-build.sh"
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/resonance-audio-build.sh"
          "${_res_mod_dir}/resonance_preinc.h"
          "${_res_ra_dir}/base/constants_and_types.h"
          "${_res_ra_dir}/base/logging.h"
          "${_res_ra_dir}/config/global_config.h"
          "${_res_ra_dir}/graph/reflections_node.h"
          "${_res_ra_dir}/graph/reverb_node.h"
          ${_res_pffft_srcs}
          ${_res_cxx_srcs}
  VERBATIM)

add_custom_target(resonance_audio_ext
  DEPENDS "${RESONANCE_AUDIO_INSTALL_DIR}/lib/libresonance_audio_dsp.a")
