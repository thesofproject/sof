# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation.
#
# PCM converter float unit tests converted from CMock to Ztest

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_pcm_converter)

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
	${PROJECT_BINARY_DIR}/include/generated
)

# pcm_converter.h does not pick an implementation under UNIT_TEST; select
# generic C by default, or ARM/RISC-V SIMD via PCM_TEST_SIMD.
set(PCM_TEST_SIMD "" CACHE STRING "Select pcm_converter SIMD kernel for testing (arm or riscv)")
target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DCONFIG_LIBRARY=1
	-DUNIT_TEST=1
)
if(PCM_TEST_SIMD STREQUAL "arm")
	target_compile_definitions(app PRIVATE -DPCM_CONVERTER_ARM_SIMD)
elseif(PCM_TEST_SIMD STREQUAL "riscv")
	target_compile_definitions(app PRIVATE -DPCM_CONVERTER_RISCV_SIMD)
elseif(PCM_TEST_SIMD STREQUAL "")
	target_compile_definitions(app PRIVATE -DPCM_CONVERTER_GENERIC)
else()
	message(FATAL_ERROR "Unsupported PCM_TEST_SIMD='${PCM_TEST_SIMD}' (expected 'arm' or 'riscv')")
endif()

# Keep full ASan/LSan allocation stacks (twister --enable-asan --enable-lsan)
if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	test_pcm_float_ztest.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter_generic.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter_arm.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter_riscv.c
	# just_copy_*() in pcm_converter.c need cir_buf_copy()
	${SOF_ROOT}/src/audio/component.c
	# the test converts between two component buffers
	${SOF_ROOT}/zephyr/lib/alloc.c
	${SOF_ROOT}/src/audio/buffers/comp_buffer.c
	${SOF_ROOT}/src/audio/buffers/audio_buffer.c
	${SOF_ROOT}/src/audio/source_api_helper.c
	${SOF_ROOT}/src/audio/sink_api_helper.c
	${SOF_ROOT}/src/audio/sink_source_utils.c
	${SOF_ROOT}/src/audio/audio_stream.c
	${SOF_ROOT}/src/module/audio/source_api.c
	${SOF_ROOT}/src/module/audio/sink_api.c
	${SOF_ROOT}/src/ipc/ipc-helper.c
	# audio_stream_recalc_align() needs gcd()
	${SOF_ROOT}/src/math/numbers.c
)

sof_append_relative_path_definitions(app)
