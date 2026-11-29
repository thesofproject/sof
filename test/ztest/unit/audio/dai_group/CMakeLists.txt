# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation.
#
# DAI group trigger unit tests

cmake_minimum_required(VERSION 3.20.0)

# dai-zephyr.h declares dai_get_device() as a system call, so its generated
# header is needed. The SOF module adds it only to full applications, and it
# must be scanned before find_package(Zephyr).
list(APPEND SYSCALL_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../src/include/sof/lib)
# The zephyr,posix-dai binding of the virtual DAIs in app.overlay
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../app)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_dai_group)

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
	${SOF_ROOT}/src/audio
	${PROJECT_BINARY_DIR}/include/generated
)

# No CONFIG_LIBRARY: with it, dai_copier.h defines inline versions of
# functions of dai-zephyr.c.
# pcm_converter.h does not pick an implementation under UNIT_TEST, select the
# generic C one.
target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DUNIT_TEST=1
	-DPCM_CONVERTER_GENERIC
)

# Keep full ASan/LSan allocation stacks (twister --enable-asan --enable-lsan)
if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	dai_group_ztest.c
	dai_group_stubs.c
	${SOF_ROOT}/test/ztest/unit/common/sof_context.c
	${SOF_ROOT}/zephyr/lib/alloc.c
	${SOF_ROOT}/src/audio/dai-zephyr.c
	${SOF_ROOT}/src/lib/dai.c
	# the native_sim virtual DAI and POSIX DMA models
	${SOF_ROOT}/src/kernel/platform/posix/dai_virtual.c
	${SOF_ROOT}/src/kernel/platform/posix/dma.c
	# the DAI component driver registration, and its other operations, which
	# the tests do not call
	${SOF_ROOT}/src/audio/component.c
	${SOF_ROOT}/src/lib/dma.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter.c
	${SOF_ROOT}/src/audio/pcm_converter/pcm_converter_generic.c
	${SOF_ROOT}/src/audio/buffers/comp_buffer.c
	${SOF_ROOT}/src/audio/buffers/audio_buffer.c
	${SOF_ROOT}/src/audio/source_api_helper.c
	${SOF_ROOT}/src/audio/sink_api_helper.c
	${SOF_ROOT}/src/audio/sink_source_utils.c
	${SOF_ROOT}/src/audio/audio_stream.c
	${SOF_ROOT}/src/module/audio/source_api.c
	${SOF_ROOT}/src/module/audio/sink_api.c
	${SOF_ROOT}/src/ipc/ipc-helper.c
	${SOF_ROOT}/src/math/numbers.c
)

sof_append_relative_path_definitions(app)
