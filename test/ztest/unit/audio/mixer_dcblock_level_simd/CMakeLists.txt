# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
#
# Cross-architecture side-by-side bit-exactness ztest comparing ARM and RISC-V
# SIMD implementations of mixer, dcblock, and level_multiplier against generic.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_mixer_dcblock_level_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/audio
	${SOF_ROOT}/src/audio/mixer
	${SOF_ROOT}/src/audio/dcblock
	${SOF_ROOT}/src/audio/level_multiplier
	${PROJECT_BINARY_DIR}/include/generated
)

set(PR3_TEST_SIMD "" CACHE STRING "Select SIMD kernels for native_sim (arm or riscv)")
if(PR3_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE
		-DCONFIG_MIXER_ARM_SIMD=1
		-DCONFIG_DCBLOCK_ARM_SIMD=1
		-DCONFIG_LEVEL_MULTIPLIER_ARM_SIMD=1
	)
elseif(PR3_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE
		-DCONFIG_MIXER_RISCV_SIMD=1
		-DCONFIG_DCBLOCK_RISCV_SIMD=1
		-DCONFIG_LEVEL_MULTIPLIER_RISCV_SIMD=1
	)
elseif(NOT PR3_TEST_SIMD STREQUAL "")
	message(FATAL_ERROR "Unsupported PR3_TEST_SIMD='${PR3_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	mixer_dcblock_level_simd_ztest.c
	ref_kernel.c
	${SOF_ROOT}/src/module/audio/source_api.c
	${SOF_ROOT}/src/module/audio/sink_api.c
	${SOF_ROOT}/src/audio/mixer/mixer_arm.c
	${SOF_ROOT}/src/audio/mixer/mixer_riscv.c
	${SOF_ROOT}/src/audio/dcblock/dcblock_arm.c
	${SOF_ROOT}/src/audio/dcblock/dcblock_riscv.c
	${SOF_ROOT}/src/audio/level_multiplier/level_multiplier-arm.c
	${SOF_ROOT}/src/audio/level_multiplier/level_multiplier-riscv.c
)

sof_append_relative_path_definitions(app)
