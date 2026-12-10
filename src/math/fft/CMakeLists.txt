# SPDX-License-Identifier: BSD-3-Clause

set(base_files fft_common.c)

if(CONFIG_MATH_16BIT_FFT)
  list(APPEND base_files fft_16.c fft_16_hifi3.c fft_16_arm.c fft_16_riscv.c)
endif()

if(CONFIG_MATH_32BIT_FFT)
  list(APPEND base_files fft_32.c fft_32_hifi3.c fft_32_arm.c fft_32_riscv.c)
endif()

if(CONFIG_MATH_FFT_MULTI)
  list(APPEND base_files fft_multi.c fft_multi_generic.c fft_multi_hifi3.c
       fft_multi_arm.c fft_multi_riscv.c)
endif()

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

  zephyr_library_sources(
    ${base_files}
  )

else() ### library, e.g. testbench or plugin ###

  add_local_sources(sof ${base_files})

endif()
