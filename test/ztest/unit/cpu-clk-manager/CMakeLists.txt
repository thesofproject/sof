cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_cpu_clk_manager)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../..")

# Set SOF top directory for UUID registry generation
set(sof_top_dir ${SOF_ROOT})

# Include SOF CMake functions
include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

target_include_directories(app PRIVATE
	# Stand-in for the Intel ADSP SoC header of Zephyr
	${PROJECT_SOURCE_DIR}/include
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/include
	${SOF_ROOT}/src/kernel/platform/posix/include
	${SOF_ROOT}/src/platform/posix/include
	${PROJECT_BINARY_DIR}/include/generated  # For uuid-registry.h
)

# Define SOF-specific configurations for unit testing
target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DCONFIG_SOF_ZEPHYR_CPU_FREQ=1
	-DCONFIG_SOF_ZEPHYR_NO_SOF_CLOCK=1
)

target_sources(app PRIVATE
	test_cpu_clk_manager_ztest.c
	${SOF_ROOT}/src/kernel/lib/cpu-clk-manager.c
	${SOF_ROOT}/zephyr/lib/clk.c
)

# Add RELATIVE_FILE definitions for SOF trace functionality
sof_append_relative_path_definitions(app)
