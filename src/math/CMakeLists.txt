# SPDX-License-Identifier: BSD-3-Clause

if(BUILD_LIBRARY)
  add_local_sources(sof numbers.c)
  return()
endif()

set(base_files numbers.c gcc-builtins.c)

if(CONFIG_CORDIC_FIXED)
  list(APPEND base_files trig.c)
endif()

if(CONFIG_MATH_ATAN2)
  list(APPEND base_files atan2.c)
endif()

if(CONFIG_MATH_LUT_SINE_FIXED)
  list(APPEND base_files lut_trig.c)
endif()

if(CONFIG_SQRT_FIXED)
  list(APPEND base_files sqrt_int16.c sqrt_int32.c)
endif()

if(CONFIG_MATH_EXP)
  list(APPEND base_files exp_fcn.c exp_fcn_hifi.c exp_fcn_arm.c exp_fcn_riscv.c)
endif()

if(CONFIG_MATH_DECIBELS)
  list(APPEND base_files decibels.c)
endif()

if(CONFIG_NATURAL_LOGARITHM_FIXED)
  list(APPEND base_files log_e.c)
endif()

if(CONFIG_COMMON_LOGARITHM_FIXED)
  list(APPEND base_files log_10.c)
endif()

if(CONFIG_POWER_FIXED)
  list(APPEND base_files power.c)
endif()

if(CONFIG_BINARY_LOGARITHM_FIXED)
  list(APPEND base_files base2log.c)
endif()

if(CONFIG_MATH_FIR STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(fir_llext ${PROJECT_BINARY_DIR}/aux1_fir_llext)
  add_dependencies(app aux1_fir)
elseif(CONFIG_MATH_FIR)
  list(APPEND base_files fir_generic.c fir_hifi2ep.c fir_hifi3.c fir_hifi5.c fir_arm.c fir_riscv.c)
  if(CONFIG_FORMAT_FLOAT)
    list(APPEND base_files fir_float.c)
  endif()
endif()

if(CONFIG_MATH_FFT)
  add_subdirectory(fft)
endif()

if(CONFIG_MATH_IIR STREQUAL "m" AND DEFINED CONFIG_LLEXT)
  add_subdirectory(iir_llext ${PROJECT_BINARY_DIR}/aux1_iir_llext)
  add_dependencies(app aux1_iir)
elseif(CONFIG_MATH_IIR)
  if(CONFIG_MATH_IIR_DF2T)
    list(APPEND base_files iir_df2t_generic.c iir_df2t_hifi3.c iir_df2t_arm.c iir_df2t_riscv.c iir_df2t.c)
  endif()

  if(CONFIG_MATH_IIR_DF1)
    list(APPEND base_files iir_df1_generic.c iir_df1_hifi3.c iir_df1_hifi4.c iir_df1_hifi5.c iir_df1_arm.c iir_df1_riscv.c iir_df1.c)
    if(CONFIG_FORMAT_FLOAT)
      list(APPEND base_files iir_df1_float.c)
    endif()
  endif()
endif()

if(CONFIG_MATH_WINDOW)
  list(APPEND base_files window.c)
endif()

if(CONFIG_MATH_MATRIX)
  list(APPEND base_files matrix.c)
endif()

if(CONFIG_MATH_AUDITORY)
  add_subdirectory(auditory)
endif()

if(CONFIG_MATH_PCAN)
  add_subdirectory(pcan)
endif()

if(CONFIG_MATH_DCT)
  list(APPEND base_files dct.c)
endif()

if(CONFIG_MATH_A_LAW_CODEC)
  list(APPEND base_files a_law.c)
endif()

if(CONFIG_MATH_MU_LAW_CODEC)
  list(APPEND base_files mu_law.c)
endif()

if(CONFIG_MATH_COMPLEX)
  list(APPEND base_files complex.c)
endif()

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

  zephyr_library_sources(
    ${base_files}
  )

else() ### library, e.g. testbench or plugin ###

  add_local_sources(sof ${base_files})

endif()
