# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.
#
# Cross-architecture side-by-side bit-exactness ztest comparing ARM and RISC-V
# SIMD mixin_mixout implementations against mixin_mixout_generic.c.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_mixin_mixout_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/audio/mixin_mixout
	${PROJECT_BINARY_DIR}/include/generated
)

set(MIXIN_TEST_SIMD "" CACHE STRING "Select mixin_mixout SIMD kernel for native_sim (arm or riscv)")
if(MIXIN_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE -DCONFIG_MIXIN_MIXOUT_ARM_SIMD=1)
elseif(MIXIN_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE -DCONFIG_MIXIN_MIXOUT_RISCV_SIMD=1)
elseif(NOT MIXIN_TEST_SIMD STREQUAL "")
	message(FATAL_ERROR "Unsupported MIXIN_TEST_SIMD='${MIXIN_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	mixin_mixout_simd_ztest.c
	ref_kernel.c
	${SOF_ROOT}/src/audio/mixin_mixout/mixin_mixout_arm.c
	${SOF_ROOT}/src/audio/mixin_mixout/mixin_mixout_riscv.c
)

sof_append_relative_path_definitions(app)
