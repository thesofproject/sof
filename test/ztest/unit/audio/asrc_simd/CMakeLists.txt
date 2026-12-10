# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
#
# Cross-architecture side-by-side bit-exactness ztest comparing ARM and RISC-V
# SIMD ASRC Farrow kernels against asrc_farrow_generic.c.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_asrc_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/audio/asrc
	${PROJECT_BINARY_DIR}/include/generated
)

set(ASRC_TEST_SIMD "" CACHE STRING "Select ASRC SIMD kernel for native_sim (arm or riscv)")
if(ASRC_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE -DCONFIG_ASRC_ARM_SIMD=1)
elseif(ASRC_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE -DCONFIG_ASRC_RISCV_SIMD=1)
elseif(NOT ASRC_TEST_SIMD STREQUAL "")
	message(FATAL_ERROR "Unsupported ASRC_TEST_SIMD='${ASRC_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	asrc_simd_ztest.c
	ref_kernel.c
	${SOF_ROOT}/src/audio/asrc/asrc_farrow_arm.c
	${SOF_ROOT}/src/audio/asrc/asrc_farrow_riscv.c
)

sof_append_relative_path_definitions(app)
