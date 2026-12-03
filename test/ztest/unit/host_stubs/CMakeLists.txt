# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_host_stubs)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../..")

include(${SOF_ROOT}/scripts/cmake/misc.cmake)

# SOF has two kinds of host build. The Zephyr ones (these ztests, the IPC
# fuzzer) use Zephyr itself. The non-Zephyr host library and testbench
# compile the shared code against posix/include, which has stubs of some
# Zephyr APIs. This test checks those stubs against Zephyr: ztest and
# native_sim are only the harness.
#
# host_stubs.c is compiled the way the non-Zephyr host builds compile the
# shared code: with the host include paths only, so that <zephyr/...>
# resolves to posix/include, not to Zephyr.
add_library(host_stubs STATIC host_stubs.c)
target_include_directories(host_stubs PRIVATE
	${SOF_ROOT}/posix/include
	${SOF_ROOT}/src/kernel/arch/host/include
	${SOF_ROOT}/src/include
)
target_compile_options(host_stubs PRIVATE -Wall -Werror)
if(NOT CONFIG_64BIT)
	target_compile_options(host_stubs PRIVATE -m32)
endif()
sof_append_relative_path_definitions(host_stubs)

target_include_directories(app PRIVATE ${SOF_ROOT}/src/include)
target_sources(app PRIVATE test_host_stubs_ztest.c)
target_link_libraries(app PRIVATE host_stubs)
