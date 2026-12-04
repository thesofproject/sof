# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation.

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_math_fft_multi)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../../")
set(sof_top_dir ${SOF_ROOT})

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/include
	${SOF_ROOT}/test/ztest/unit/common
	${SOF_ROOT}/test/ztest/unit/include
	${PROJECT_BINARY_DIR}/include/generated
)

target_compile_definitions(app PRIVATE
	-DCONFIG_NUMBERS_NORM=1
	-DUNIT_TEST=1
)

if(CONFIG_ARCH_POSIX)
	target_include_directories(app PRIVATE
		${SOF_ROOT}/src/kernel/platform/posix/include
		${SOF_ROOT}/src/platform/posix/include
	)
	target_compile_definitions(app PRIVATE
		CONFIG_ZEPHYR_POSIX=1
		CONFIG_LIBRARY=1
	)
elseif(CONFIG_BOARD_INTEL_ADSP_ISS)
	target_include_directories(app PRIVATE
		${SOF_ROOT}/test/ztest/unit/common/xtensa_iss/include
	)
endif()

target_compile_options(app PRIVATE
	-Wno-error=deprecated-declarations
)

# Keep full ASan/LSan allocation stacks (twister --enable-asan --enable-lsan)
if(CONFIG_ASAN)
	target_compile_options(app PRIVATE -fno-omit-frame-pointer)
endif()

target_sources(app PRIVATE
	test_fft_multi_ztest.c
	${SOF_ROOT}/test/ztest/unit/common/mod_alloc.c
	${SOF_ROOT}/zephyr/lib/alloc.c
	${SOF_ROOT}/test/ztest/unit/common/notifier_mocks.c
	${SOF_ROOT}/src/math/fft/fft_multi.c
	${SOF_ROOT}/src/math/fft/fft_multi_generic.c
	${SOF_ROOT}/src/math/fft/fft_multi_hifi3.c
	${SOF_ROOT}/src/math/fft/fft_common.c
	${SOF_ROOT}/src/math/fft/fft_32.c
	${SOF_ROOT}/src/math/fft/fft_32_hifi3.c
)

sof_append_relative_path_definitions(app)
