# SPDX-License-Identifier: BSD-3-Clause
#
# Cross-build Valve Steam Audio v4.8.1 C++ DSP core + PFFFT as-is into
# ${STEAMAUDIO_INSTALL_DIR}/lib/libsteamaudio_dsp.a for both built-in (=y)
# and modular LLEXT (=m) SOF targets.

if(NOT DEFINED SOF_STEAMAUDIO_SRC_DIR)
  set(SOF_STEAMAUDIO_SRC_DIR "${sof_top_dir}/../modules/audio/steam-audio"
      CACHE PATH "Valve Steam Audio source directory")
endif()
cmake_path(NORMAL_PATH SOF_STEAMAUDIO_SRC_DIR)

if(NOT DEFINED SOF_PFFFT_SRC_DIR)
  set(SOF_PFFFT_SRC_DIR "${sof_top_dir}/../modules/audio/pffft"
      CACHE PATH "PFFFT source directory")
endif()
cmake_path(NORMAL_PATH SOF_PFFFT_SRC_DIR)

if(NOT EXISTS "${SOF_STEAMAUDIO_SRC_DIR}/core/src/core/binaural_effect.cpp")
  message(FATAL_ERROR
    "steamaudio: Valve source not found at '${SOF_STEAMAUDIO_SRC_DIR}'.\n"
    "Pass -DSOF_STEAMAUDIO_SRC_DIR=<path>.")
endif()

if(NOT EXISTS "${SOF_PFFFT_SRC_DIR}/pffft.c")
  message(FATAL_ERROR
    "steamaudio: PFFFT not found at '${SOF_PFFFT_SRC_DIR}'.\n"
    "Pass -DSOF_PFFFT_SRC_DIR=<path>.")
endif()

if(NOT DEFINED CMAKE_AR)
  set(_sa_ar "ar")
else()
  set(_sa_ar "${CMAKE_AR}")
endif()

get_filename_component(_sa_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
if(EXISTS "${_sa_cc_dir}/xtensa-${CONFIG_SOC_TOOLCHAIN_NAME}_zephyr-elf-objcopy")
  set(_sa_objcopy "${_sa_cc_dir}/xtensa-${CONFIG_SOC_TOOLCHAIN_NAME}_zephyr-elf-objcopy")
  set(_sa_ld "${_sa_cc_dir}/xtensa-${CONFIG_SOC_TOOLCHAIN_NAME}_zephyr-elf-ld")
elseif(DEFINED CMAKE_OBJCOPY AND NOT "${CMAKE_OBJCOPY}" STREQUAL "")
  set(_sa_objcopy "${CMAKE_OBJCOPY}")
  set(_sa_ld "ld")
else()
  set(_sa_objcopy "objcopy")
  set(_sa_ld "ld")
endif()

set(STEAMAUDIO_INSTALL_DIR "${CMAKE_CURRENT_BINARY_DIR}/steamaudio-install"
    CACHE INTERNAL "steamaudio: static library install prefix")

set(_sa_mod_dir "${CMAKE_CURRENT_LIST_DIR}")
set(_sa_core_dir "${SOF_STEAMAUDIO_SRC_DIR}/core/src/core")
set(_sa_pffft_dir "${SOF_PFFFT_SRC_DIR}")

# Auto-detect SOF LLVM/Clang Xtensa compiler for hardware FPU / HiFi codegen
# on ACE 1.5 (HiFi 4) / ACE 3.0 (HiFi 5) even when Zephyr base firmware uses GCC.
set(_sa_use_clang FALSE)
set(_sa_c_compiler "${CMAKE_C_COMPILER}")
set(_sa_cxx_compiler "${CMAKE_CXX_COMPILER}")
if(NOT _sa_cxx_compiler)
  set(_sa_cxx_compiler "${CMAKE_C_COMPILER}")
endif()

if("${ARCH}" STREQUAL "xtensa")
  if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    set(_sa_use_clang TRUE)
  elseif(NOT DEFINED STEAMAUDIO_DISABLE_CLANG_FPU OR NOT STEAMAUDIO_DISABLE_CLANG_FPU)
    foreach(_cand_dir "/home/lrg/work/llvm-project/build/bin" "/opt/sof-llvm/bin")
      if(EXISTS "${_cand_dir}/clang++" AND EXISTS "${_cand_dir}/clang")
        set(_sa_c_compiler "${_cand_dir}/clang")
        set(_sa_cxx_compiler "${_cand_dir}/clang++")
        set(_sa_use_clang TRUE)
        break()
      endif()
    endforeach()
  endif()
endif()

if("${ARCH}" STREQUAL "xtensa")
  if(CONFIG_LLEXT_BUILD_PIC)
    set(_sa_arch_flags "-fPIC -mlongcalls -mtext-section-literals")
  else()
    set(_sa_arch_flags "-fno-pic -fno-pie -mlongcalls -mtext-section-literals")
  endif()
else()
  set(_sa_arch_flags "-fPIC")
endif()

set(_sa_clang_fp_flags "")
if("${ARCH}" STREQUAL "xtensa" AND _sa_use_clang)
  if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_C_COMPILER_TARGET)
    set(_sa_target_flag "--target=${CMAKE_C_COMPILER_TARGET}")
  else()
    set(_sa_target_flag "--target=xtensa")
  endif()
  set(_sa_mcpu "")
  if(DEFINED XTENSA_CLANG_MCPU AND NOT "${XTENSA_CLANG_MCPU}" STREQUAL "")
    set(_sa_mcpu "${XTENSA_CLANG_MCPU}")
  elseif(DEFINED XTENSA_CORE_ID AND NOT "${XTENSA_CORE_ID}" STREQUAL "")
    set(_sa_mcpu "${XTENSA_CORE_ID}")
  elseif(DEFINED CMAKE_C_FLAGS AND "${CMAKE_C_FLAGS}" MATCHES "-mcpu=([^ ]+)")
    set(_sa_mcpu "${CMAKE_MATCH_1}")
  elseif(DEFINED TOOLCHAIN_C_FLAGS AND "${TOOLCHAIN_C_FLAGS}" MATCHES "-mcpu=([^ ]+)")
    set(_sa_mcpu "${CMAKE_MATCH_1}")
  elseif(DEFINED CONFIG_SOC_TOOLCHAIN_NAME)
    if("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace30_ptl")
      set(_sa_mcpu "intel_ace30_adsp")
    elseif("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace15_mtpm")
      set(_sa_mcpu "intel_ace15_mtpm")
    elseif("${CONFIG_SOC_TOOLCHAIN_NAME}" STREQUAL "intel_ace40")
      set(_sa_mcpu "intel_ace40_adsp")
    else()
      set(_sa_mcpu "${CONFIG_SOC_TOOLCHAIN_NAME}")
    endif()
  endif()
  set(_sa_arch_flags "${_sa_target_flag} -fintegrated-as ${_sa_arch_flags}")
  if(_sa_mcpu)
    set(_sa_arch_flags "${_sa_arch_flags} -mcpu=${_sa_mcpu}")
  endif()
  message(STATUS "steamaudio: building Valve DSP core with Clang (${_sa_cxx_compiler}, mcpu=${_sa_mcpu}, HW FPU)")
endif()

# Locate C++ stdlib headers when building on Xtensa without linking libstdc++.
set(_sa_cxx_sys_inc "")
if(DEFINED CONFIG_SOC_TOOLCHAIN_NAME)
  set(_xtensa_target "${CONFIG_SOC_TOOLCHAIN_NAME}")
else()
  set(_xtensa_target "intel_ace15_mtpm")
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
set(_sa_sdk_root "")
if(DEFINED ENV{ZEPHYR_SDK_INSTALL_DIR})
  set(_sa_sdk_root "$ENV{ZEPHYR_SDK_INSTALL_DIR}")
elseif(DEFINED ZEPHYR_SDK_INSTALL_DIR)
  set(_sa_sdk_root "${ZEPHYR_SDK_INSTALL_DIR}")
endif()
if(NOT _sdk_cxx_dir AND _sa_sdk_root)
  set(_sdk_cxx_dir "${_sa_sdk_root}/gnu/xtensa-${_xtensa_target}_zephyr-elf/xtensa-${_xtensa_target}_zephyr-elf")
endif()
if(NOT _sdk_cxx_dir AND DEFINED XTENSA_CROSS_PREFIX AND NOT "${XTENSA_CROSS_PREFIX}" STREQUAL "")
  get_filename_component(_sa_xt_bin "${XTENSA_CROSS_PREFIX}" DIRECTORY)
  get_filename_component(_sa_xt_dir "${_sa_xt_bin}" DIRECTORY)
  if(EXISTS "${_sa_xt_dir}/xtensa-${_xtensa_target}_zephyr-elf/include")
    set(_sdk_cxx_dir "${_sa_xt_dir}/xtensa-${_xtensa_target}_zephyr-elf")
  endif()
endif()
if(NOT _sdk_cxx_dir AND DEFINED CMAKE_EXE_LINKER_FLAGS AND "${CMAKE_EXE_LINKER_FLAGS}" MATCHES "--ld-path=([^ ]+)")
  get_filename_component(_sa_ld_bin "${CMAKE_MATCH_1}" DIRECTORY)
  get_filename_component(_sa_ld_dir "${_sa_ld_bin}" DIRECTORY)
  if(EXISTS "${_sa_ld_dir}/xtensa-${_xtensa_target}_zephyr-elf/include")
    set(_sdk_cxx_dir "${_sa_ld_dir}/xtensa-${_xtensa_target}_zephyr-elf")
  endif()
endif()
if(_sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/include/c++")
  file(GLOB _sdk_cxx_ver_dirs LIST_DIRECTORIES true "${_sdk_cxx_dir}/include/c++/*")
  if(_sdk_cxx_ver_dirs)
    list(GET _sdk_cxx_ver_dirs 0 _sdk_cxx_ver_dir)
    set(_sa_cxx_sys_inc "-isystem ${_sdk_cxx_ver_dir} -isystem ${_sdk_cxx_ver_dir}/xtensa-${_xtensa_target}_zephyr-elf -isystem ${_sdk_cxx_dir}/include")
  endif()
endif()

set(_sa_sysroot_inc "")
if(CMAKE_SYSROOT)
  set(_sa_sysroot_inc "--sysroot=${CMAKE_SYSROOT}")
elseif(_sa_use_clang AND _sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/include")
  set(_sa_sysroot_inc "--sysroot=${_sdk_cxx_dir}")
endif()

set(_sa_sdk_libstdcxx "")
if(_sdk_cxx_dir AND EXISTS "${_sdk_cxx_dir}/lib/libstdc++.a")
  set(_sa_sdk_libstdcxx "${_sdk_cxx_dir}/lib/libstdc++.a")
endif()

set(_sa_pffft_srcs
  "${_sa_pffft_dir}/pffft.c"
  "${_sa_pffft_dir}/fftpack.c"
)

# Hot DSP kernels compiled with Clang HW-FPU (add.s/madd.s/mul.s/divn.s)
set(_sa_dsp_cxx_srcs
  "${_sa_core_dir}/air_absorption.cpp"
  "${_sa_core_dir}/ambisonics_binaural_effect.cpp"
  "${_sa_core_dir}/ambisonics_decode_effect.cpp"
  "${_sa_core_dir}/ambisonics_encode_effect.cpp"
  "${_sa_core_dir}/ambisonics_panning_effect.cpp"
  "${_sa_core_dir}/ambisonics_rotate_effect.cpp"
  "${_sa_core_dir}/array_math.cpp"
  "${_sa_core_dir}/audio_buffer.cpp"
  "${_sa_core_dir}/bands.cpp"
  "${_sa_core_dir}/binaural_effect.cpp"
  "${_sa_core_dir}/delay.cpp"
  "${_sa_core_dir}/delay_effect.cpp"
  "${_sa_core_dir}/deviation.cpp"
  "${_sa_core_dir}/direct_effect.cpp"
  "${_sa_core_dir}/directivity.cpp"
  "${_sa_core_dir}/distance_attenuation.cpp"
  "${_sa_core_dir}/eq_effect.cpp"
  "${_sa_core_dir}/gain_effect.cpp"
  "${_sa_core_dir}/iir.cpp"
  "${_sa_core_dir}/math_functions.cpp"
  "${_sa_core_dir}/overlap_add_convolution_effect.cpp"
  "${_sa_core_dir}/panning_effect.cpp"
  "${_sa_core_dir}/pffft_fft.cpp"
  "${_sa_core_dir}/reverb_effect.cpp"
  "${_sa_core_dir}/virtual_surround_effect.cpp"
  "${_sa_core_dir}/window_function.cpp"
)

# Control/init/STL-heavy files compiled with Zephyr toolchain CXX
set(_sa_ctrl_cxx_srcs
  "${_sa_mod_dir}/steamaudio_wrapper.cpp"
  "${_sa_mod_dir}/steamaudio_shims.cpp"
  "${CMAKE_CURRENT_BINARY_DIR}/steamaudio_hrtf_48k.cpp"
  "${_sa_core_dir}/hrtf_database.cpp"
  "${_sa_core_dir}/hrtf_map.cpp"
  "${_sa_core_dir}/hrtf_map_factory.cpp"
  "${_sa_core_dir}/log.cpp"
  "${_sa_core_dir}/memory_allocator.cpp"
  "${_sa_core_dir}/profiler.cpp"
  "${_sa_core_dir}/sh.cpp"
  "${_sa_core_dir}/sh/spherical_harmonics.cc"
  "${_sa_core_dir}/speaker_layout.cpp"
)

string(JOIN " " _sa_pffft_srcs_str ${_sa_pffft_srcs})
string(JOIN " " _sa_dsp_cxx_srcs_str ${_sa_dsp_cxx_srcs})
string(JOIN " " _sa_ctrl_cxx_srcs_str ${_sa_ctrl_cxx_srcs})

set(_sa_gcc_arch_flags "-fno-pic -fno-pie -mlongcalls -mtext-section-literals")
if(CONFIG_LLEXT_BUILD_PIC)
  set(_sa_gcc_arch_flags "-fPIC -mlongcalls -mtext-section-literals")
endif()

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/steamaudio-build.sh.tmp"
"#!/bin/sh
set -e
INST=\"${STEAMAUDIO_INSTALL_DIR}\"
OBJ=\"${CMAKE_CURRENT_BINARY_DIR}/steamaudio-obj\"

rm -rf \"\$OBJ\" \"\$INST/lib/libsteamaudio_dsp.a\"
mkdir -p \"\$OBJ\" \"\$INST/lib\" \"\$INST/include\"

python3 \"${_sa_mod_dir}/gen_hrtf_48k.py\" \"${_sa_core_dir}/cipic_124.inl\" \"${CMAKE_CURRENT_BINARY_DIR}/steamaudio_hrtf_48k.cpp\"

COMMON_FLAGS=\"-O2 ${_sa_arch_flags} ${_sa_clang_fp_flags} ${_sa_sysroot_inc} -DNDEBUG -D_GNU_SOURCE -DM_PI=3.14159265358979323846 -DPFFFT_SIMD_DISABLE -DIPL_DISABLE_SOFA -DIPL_EMBEDDED_DSP\"
GCC_COMMON_FLAGS=\"-O2 ${_sa_gcc_arch_flags} -DNDEBUG -D_GNU_SOURCE -DM_PI=3.14159265358979323846 -DPFFFT_SIMD_DISABLE -DIPL_DISABLE_SOFA -DIPL_EMBEDDED_DSP\"
INCS=\"-I${_sa_mod_dir} -I${_sa_core_dir} -I${_sa_pffft_dir}\"
CFLAGS=\"\$COMMON_FLAGS \$INCS -Dmalloc=sa_shim_malloc -Dcalloc=sa_shim_calloc -Drealloc=sa_shim_realloc -Dfree=sa_shim_free -Wno-unused-function -Wno-double-promotion\"
DSP_CXXFLAGS=\"-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -include ${_sa_mod_dir}/steamaudio_preinc.h \$COMMON_FLAGS ${_sa_cxx_sys_inc} \$INCS -Wno-unused-function -Wno-double-promotion -Wno-deprecated-declarations -Wno-sign-compare -Wno-unused-variable -Wno-reorder\"
CTRL_CXXFLAGS=\"-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -include ${_sa_mod_dir}/steamaudio_preinc.h \$GCC_COMMON_FLAGS \$INCS -Wno-unused-function -Wno-double-promotion -Wno-deprecated-declarations -Wno-sign-compare -Wno-unused-variable -Wno-reorder\"

idx=0
for f in ${_sa_pffft_srcs_str}; do
  bn=\$(basename \"\$f\" .c)
  ${_sa_c_compiler} \$CFLAGS -c \"\$f\" -o \"\$OBJ/\${idx}_\${bn}.o\"
  idx=\$((idx + 1))
done

for f in ${_sa_dsp_cxx_srcs_str}; do
  bn=\$(basename \"\$f\")
  ${_sa_cxx_compiler} \$DSP_CXXFLAGS -c \"\$f\" -o \"\$OBJ/\${idx}_\${bn}.o\"
  ${_sa_objcopy} -R .init_array -R .rela.init_array -R .xt.prop --globalize-symbol=_ZTVN3ipl7HRTFMapE \"\$OBJ/\${idx}_\${bn}.o\" 2>/dev/null || true
  idx=\$((idx + 1))
done

for f in ${_sa_ctrl_cxx_srcs_str}; do
  bn=\$(basename \"\$f\")
  ${CMAKE_CXX_COMPILER} \$CTRL_CXXFLAGS -c \"\$f\" -o \"\$OBJ/\${idx}_\${bn}.o\"
  ${_sa_objcopy} -R .init_array -R .rela.init_array -R .xt.prop --globalize-symbol=_ZTVN3ipl7HRTFMapE \"\$OBJ/\${idx}_\${bn}.o\" 2>/dev/null || true
  idx=\$((idx + 1))
done

LIBSTDCXX_A=\$(${_sa_cxx_compiler} ${_sa_arch_flags} ${_sa_sysroot_inc} -print-file-name=libstdc++.a 2>/dev/null || true)
if [ ! -f \"\$LIBSTDCXX_A\" ] && [ -f \"${_sa_sdk_libstdcxx}\" ]; then
  LIBSTDCXX_A=\"${_sa_sdk_libstdcxx}\"
fi
if [ -n \"\$LIBSTDCXX_A\" ] && [ -f \"\$LIBSTDCXX_A\" ]; then
  (cd \"\$OBJ\" && ${_sa_ar} x \"\$LIBSTDCXX_A\" list.o tree.o 2>/dev/null || true)
fi

${_sa_ar} rcs \"\$INST/lib/libsteamaudio_dsp.a\" \"\$OBJ\"/*.o
cp \"${_sa_mod_dir}/steamaudio_wrapper.h\" \"\$INST/include/\"
")

configure_file("${CMAKE_CURRENT_BINARY_DIR}/steamaudio-build.sh.tmp"
  "${CMAKE_CURRENT_BINARY_DIR}/steamaudio-build.sh" COPYONLY)

add_custom_command(
  OUTPUT "${STEAMAUDIO_INSTALL_DIR}/lib/libsteamaudio_dsp.a"
  COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/steamaudio-build.sh"
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/steamaudio-build.sh"
          "${_sa_mod_dir}/steamaudio_preinc.h"
          "${_sa_core_dir}/hifi_float4.h"
          "${_sa_mod_dir}/steamaudio_wrapper.h"
          "${_sa_mod_dir}/steamaudio_wrapper.cpp"
          "${_sa_mod_dir}/steamaudio_shims.cpp"
          "${_sa_mod_dir}/gen_hrtf_48k.py"
          "${_sa_core_dir}/cipic_124.inl"
          ${_sa_pffft_srcs}
  VERBATIM)

add_custom_target(steamaudio_ext
  DEPENDS "${STEAMAUDIO_INSTALL_DIR}/lib/libsteamaudio_dsp.a")
