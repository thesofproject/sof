# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
#
# Cross-architecture side-by-side bit-exactness ztest comparing the ARM and
# RISC-V SIMD up/down mixer kernels against the generic C reference kernel.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_up_down_mixer_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/audio/up_down_mixer
)

# Optional SIMD kernel selection when running on native_sim (non-ARM/RISC-V).
# On ARM, ARM64 and RISC-V targets Kconfig selects the native SIMD kernel.
set(UDM_TEST_SIMD "" CACHE STRING "Select up_down_mixer SIMD kernel for native_sim (arm or riscv)")
if(UDM_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE -DCONFIG_UP_DOWN_MIXER_ARM_SIMD=1)
elseif(UDM_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE -DCONFIG_UP_DOWN_MIXER_RISCV_SIMD=1)
elseif(NOT UDM_TEST_SIMD STREQUAL "")
	message(FATAL_ERROR "Unsupported UDM_TEST_SIMD='${UDM_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

# Keep full ASan/LSan allocation stacks (twister --enable-asan --enable-lsan)
if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	up_down_mixer_simd_ztest.c
	ref_kernel.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_arm.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_riscv.c
)
