# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
#
# Cross-architecture side-by-side bit-exactness ztest comparing ARM and RISC-V
# SIMD ARIA implementations against aria_generic.c.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_aria_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/audio/aria
	${PROJECT_BINARY_DIR}/include/generated
)

set(ARIA_TEST_SIMD "" CACHE STRING "Select aria SIMD kernel for native_sim (arm or riscv)")
if(ARIA_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE -DCONFIG_ARIA_ARM_SIMD=1)
elseif(ARIA_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE -DCONFIG_ARIA_RISCV_SIMD=1)
elseif(NOT ARIA_TEST_SIMD STREQUAL "")
	message(FATAL_ERROR "Unsupported ARIA_TEST_SIMD='${ARIA_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	aria_simd_ztest.c
	ref_kernel.c
	${SOF_ROOT}/src/audio/aria/aria_arm.c
	${SOF_ROOT}/src/audio/aria/aria_riscv.c
)

sof_append_relative_path_definitions(app)
