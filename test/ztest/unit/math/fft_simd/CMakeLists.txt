# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_math_fft_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/include
	${SOF_ROOT}/src/kernel/platform/posix/include
	${SOF_ROOT}/src/platform/posix/include
	${SOF_ROOT}/test/ztest/unit/common
	${SOF_ROOT}/test/ztest/unit/include
	${PROJECT_BINARY_DIR}/include/generated
)

target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DCONFIG_LIBRARY=1
	-DUNIT_TEST=1
)

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	test_fft_simd.c
	ref_kernels.c
	${SOF_ROOT}/src/math/fft/fft_16.c
	${SOF_ROOT}/src/math/fft/fft_16_arm.c
	${SOF_ROOT}/src/math/fft/fft_16_riscv.c
	${SOF_ROOT}/src/math/fft/fft_32.c
	${SOF_ROOT}/src/math/fft/fft_32_arm.c
	${SOF_ROOT}/src/math/fft/fft_32_riscv.c
	${SOF_ROOT}/src/math/fft/fft_multi_generic.c
	${SOF_ROOT}/src/math/fft/fft_multi_arm.c
	${SOF_ROOT}/src/math/fft/fft_multi_riscv.c
	${SOF_ROOT}/src/math/exp_fcn.c
	${SOF_ROOT}/src/math/exp_fcn_arm.c
	${SOF_ROOT}/src/math/exp_fcn_riscv.c
)

sof_append_relative_path_definitions(app)
