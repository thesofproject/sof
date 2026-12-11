# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_spectral_simd)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/include
	${SOF_ROOT}/src/audio/stft_process
	${SOF_ROOT}/src/audio/mfcc
	${SOF_ROOT}/test/ztest/unit/common
	${SOF_ROOT}/test/ztest/unit/include
	${PROJECT_BINARY_DIR}/include/generated
)

target_compile_definitions(app PRIVATE
	-DUNIT_TEST=1
)

if(CONFIG_BOARD_NATIVE_SIM)
	target_include_directories(app PRIVATE
		${SOF_ROOT}/src/kernel/platform/posix/include
		${SOF_ROOT}/src/platform/posix/include
	)
	target_compile_definitions(app PRIVATE -DCONFIG_ZEPHYR_POSIX=1)
endif()

if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	test_spectral_simd.c
	ref_kernels.c
	${SOF_ROOT}/src/audio/stft_process/stft_process-generic.c
	${SOF_ROOT}/src/audio/stft_process/stft_process-arm.c
	${SOF_ROOT}/src/audio/stft_process/stft_process-riscv.c
	${SOF_ROOT}/src/audio/mfcc/mfcc_generic.c
	${SOF_ROOT}/src/audio/mfcc/mfcc_arm.c
	${SOF_ROOT}/src/audio/mfcc/mfcc_riscv.c
)

sof_append_relative_path_definitions(app)
