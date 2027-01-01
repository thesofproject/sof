# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.10)

project(SOF_RIMAGE C)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "No CMAKE_BUILD_TYPE, defaulting to Debug")
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build Type" FORCE)
endif()

set(TOMLC99_DIR "" CACHE PATH "Path to tomlc99 source directory")
if(NOT TOMLC99_DIR)
	foreach(_cand
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../modules/rimage/tomlc99"
		"${CMAKE_CURRENT_SOURCE_DIR}/../../modules/rimage/tomlc99"
		"${CMAKE_BINARY_DIR}/../modules/rimage/tomlc99"
		"${CMAKE_CURRENT_SOURCE_DIR}/tomlc99"
	)
		if(EXISTS "${_cand}/toml.c")
			get_filename_component(TOMLC99_DIR "${_cand}" ABSOLUTE)
			break()
		endif()
	endforeach()
endif()
if(NOT TOMLC99_DIR)
	execute_process(
		COMMAND west list -f "{abspath}" tomlc99
		WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
		OUTPUT_VARIABLE _west_tomlc99_dir
		OUTPUT_STRIP_TRAILING_WHITESPACE
		ERROR_QUIET
	)
	if(_west_tomlc99_dir AND EXISTS "${_west_tomlc99_dir}/toml.c")
		get_filename_component(TOMLC99_DIR "${_west_tomlc99_dir}" ABSOLUTE)
	endif()
endif()
if(NOT TOMLC99_DIR OR NOT EXISTS "${TOMLC99_DIR}/toml.c")
	message(FATAL_ERROR
		"tomlc99 not found. Run 'west update tomlc99' or pass -DTOMLC99_DIR=/path/to/tomlc99"
	)
endif()
message(STATUS "Using tomlc99 from: ${TOMLC99_DIR}")

add_executable(rimage
	src/file_simple.c
	src/cse.c
	src/css.c
	src/plat_auth.c
	src/hash.c
	src/pkcs1_5.c
	src/manifest.c
	src/ext_manifest.c
	src/rimage.c
	src/toml_utils.c
	src/adsp_config.c
	src/misc_utils.c
	src/file_utils.c
	src/elf_file.c
	src/module.c
	"${TOMLC99_DIR}/toml.c"
)

set_property(TARGET rimage PROPERTY C_STANDARD 99)

target_compile_options(rimage PRIVATE
	-Wall -Werror -Wmissing-prototypes -Wimplicit-fallthrough
)

if(CMAKE_C_COMPILER_VERSION VERSION_GREATER 9.1)
	target_compile_options(rimage PRIVATE -Wno-char-subscripts)
endif()

# Windows builds use MSYS2 https://www.msys2.org/ to get linux tools and headers.
# MSYS_INSTALL_DIR variable points to MSYS2 installation directory.
# You may pass it as environmental or cmake configure variable.
if(${CMAKE_HOST_WIN32})
	cmake_minimum_required(VERSION 3.20)
	if(DEFINED ENV{MSYS_INSTALL_DIR} AND NOT MSYS_INSTALL_DIR)
		set(MSYS_INSTALL_DIR $ENV{MSYS_INSTALL_DIR})
	endif()

	if(MSYS_INSTALL_DIR)
		cmake_path(IS_ABSOLUTE MSYS_INSTALL_DIR IS_MSYS_INSTALL_DIR_ABSOLUTE)
		if(NOT IS_MSYS_INSTALL_DIR_ABSOLUTE)
			message(FATAL_ERROR "Please provide absolute path to MSYS2 installation
				setting MSYS_INSTALL_DIR env variable")
		endif()
		# Include standard posix headers. Requires pacman openssl-devel package.
		cmake_path(APPEND MSYS_INSTALL_DIR "usr" "include" OUTPUT_VARIABLE MSYS_SYSTEM_INCLUDE_PATH)
		target_include_directories(rimage PRIVATE "${MSYS_SYSTEM_INCLUDE_PATH}")
	endif()
endif()

target_link_libraries(rimage PRIVATE crypto)

target_include_directories(rimage PRIVATE
	src/include/
	"${TOMLC99_DIR}"
)
