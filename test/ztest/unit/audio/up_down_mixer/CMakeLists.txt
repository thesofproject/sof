# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation.
#
# Up/down mixer unit tests: matrix construction, mix kernel and module processing

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_up_down_mixer)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../..")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/platform/posix/include
	${SOF_ROOT}/src/platform/posix/include
	${SOF_ROOT}/src/audio
	${SOF_ROOT}/src/audio/up_down_mixer
	${PROJECT_BINARY_DIR}/include/generated
)

target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DCONFIG_LIBRARY=1
	-DUNIT_TEST=1
)

# Optional SIMD kernel selection so native_sim CI exercises ARM/RISC-V paths
set(UDM_TEST_SIMD "" CACHE STRING "Select up_down_mixer SIMD kernel for testing (arm or riscv)")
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
	up_down_mixer_ztest.c
	${SOF_ROOT}/test/ztest/unit/common/alloc.c
	${SOF_ROOT}/test/ztest/unit/common/sof_context.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_generic.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_hifi3.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_hifi5.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_arm.c
	${SOF_ROOT}/src/audio/up_down_mixer/up_down_mixer_riscv.c
	${SOF_ROOT}/src/audio/module_adapter/module_adapter.c
	${SOF_ROOT}/src/audio/module_adapter/module_adapter_ipc4.c
	${SOF_ROOT}/src/audio/module_adapter/module/generic.c
	${SOF_ROOT}/src/audio/buffers/comp_buffer.c
	${SOF_ROOT}/src/audio/buffers/audio_buffer.c
	${SOF_ROOT}/src/audio/source_api_helper.c
	${SOF_ROOT}/src/audio/sink_api_helper.c
	${SOF_ROOT}/src/audio/sink_source_utils.c
	${SOF_ROOT}/src/audio/audio_stream.c
	${SOF_ROOT}/src/audio/component.c
	${SOF_ROOT}/src/audio/data_blob.c
	${SOF_ROOT}/src/module/audio/source_api.c
	${SOF_ROOT}/src/module/audio/sink_api.c
	${SOF_ROOT}/src/ipc/ipc4/helper.c
	${SOF_ROOT}/src/ipc/ipc-common.c
	${SOF_ROOT}/src/ipc/ipc-helper.c
	${SOF_ROOT}/src/lib/objpool.c
	${SOF_ROOT}/src/math/numbers.c
)

# The standalone target compiles the full IPC4 helper translation unit while
# linking only its format helpers; other helper paths leave one local ID unused.
set_source_files_properties(
	${SOF_ROOT}/src/ipc/ipc4/helper.c
	PROPERTIES COMPILE_OPTIONS "-Wno-unused-variable"
)

target_link_libraries(app PRIVATE
	"-Wl,--wrap=rzalloc,--wrap=rfree,--wrap=sof_heap_alloc,--wrap=sof_heap_free,--wrap=sof_sys_user_heap_get"
)

sof_append_relative_path_definitions(app)
