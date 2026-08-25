# When west is installed, Zephyr's CMake invokes west to list and try to
# compile every Zephyr module that can be found. See
# sof/zephyr/module.yml and
# https://docs.zephyrproject.org/latest/develop/modules.html
if(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)

if(CONFIG_ZEPHYR_POSIX)
	set(ARCH host)
	set(PLATFORM "posix")
else()
	# firmware build supports only xtensa arch for now
	set(ARCH xtensa)
endif()

# Appends literal with path of the source file relative to the project root
# It is useful if sources in given target need deterministic relative path
# to the actually compiled file.
# __FILE is not always suitable as C standard states that __FILE__ expands to
# input file name, that usually is absolute path what will cause f.e. .rodata
# size to be dependent on where project is physically located on the disk.
function(sof_append_relative_path_definitions target)
	get_target_property(sources ${target} SOURCES)
	foreach(src ${sources})
		get_filename_component(ABS_PATH ${src} ABSOLUTE)
		file(RELATIVE_PATH rel ${PROJECT_SOURCE_DIR} ${ABS_PATH})
		set_property(
			SOURCE ${src}
			APPEND
			PROPERTY COMPILE_DEFINITIONS
			RELATIVE_FILE="${rel}")
	endforeach()
endfunction()

define_property(GLOBAL PROPERTY SOF_LLEXT_LAST_TARGET
  BRIEF_DOCS "Last LLEXT target"
  FULL_DOCS "\
Building LLEXT targets must be serialized. This property contains the \
previously added LLEXT module for the establishment of a dependency chain."
)

# Build an LLEXT module. Provice a module name, a list of sources and an address
# of the .text section as arguments.
function(sof_llext_build module)
	set(options)
	set(multi_args SOURCES INCLUDES CFLAGS LIBS LIBS_PATH LINK_OPTIONS)
	set(single_args LIB)
	cmake_parse_arguments(PARSE_ARGV 1 SOF_LLEXT "${options}" "${single_args}" "${multi_args}")

	cmake_path(SET SOF_BASE NORMALIZE ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..)

	add_llext_target(${module}
		OUTPUT  ${PROJECT_BINARY_DIR}/${module}_llext/${module}.llext
		SOURCES ${SOF_LLEXT_SOURCES}
	)

	if(CONFIG_LIBRARY_BUILD_LIB AND NOT("${SOF_LLEXT_LIB}" STREQUAL ""))
		file(WRITE ${PROJECT_BINARY_DIR}/${module}_llext/lib_name.txt ${SOF_LLEXT_LIB})
	endif()

	if("${ARCH}" STREQUAL "xtensa")
		# This makes sure literals are placed in memory before they are used by
		# the L32R instruction. Usually this is guaranteed by the linker script.
		# However, since a linker script is not used for LLEXT modules builds,
		# correct literal placement is ensured with a compilation option here.
		set(SOF_LLEXT_CFLAGS ${SOF_LLEXT_CFLAGS} -mtext-section-literals)
	endif()

	target_include_directories(${module}_llext_lib PRIVATE
		"${SOF_BASE}/src/include"
		"${SOF_BASE}/tools/rimage/src/include"
	)

	target_include_directories(${module}_llext_lib PRIVATE
		"${SOF_LLEXT_INCLUDES}"
	)

	target_compile_options(${module}_llext_lib PRIVATE
		"${SOF_LLEXT_CFLAGS}"
	)

	target_link_libraries(${module}_llext_lib PRIVATE
		"${SOF_LLEXT_LIBS}"
	)

	foreach(lib ${SOF_LLEXT_LIBS})
		set(EXTRA_LIBS ${EXTRA_LIBS} -l${lib})
	endforeach()

	sof_append_relative_path_definitions(${module}_llext_lib)

	add_llext_command(TARGET ${module}
		PRE_BUILD
		COMMAND ${CMAKE_C_COMPILER} -E ${CMAKE_CURRENT_LIST_DIR}/llext.toml.h -P -DREM=
			-I${SOF_BASE} -I${SOF_BASE}src
			-imacros ../include/generated/zephyr/autoconf.h
			-imacros ../include/generated/uuid-registry.h
			-o rimage_config.toml
	)

	if(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE)
		set(EXTRA_LINKER_PARAMS -nostdlib -nodefaultlibs -r)
	else()
		set(EXTRA_LINKER_PARAMS -nostdlib -nodefaultlibs -shared)
	endif()

	if(CMAKE_C_COMPILER_ID STREQUAL "Clang" OR
	   CMAKE_C_COMPILER_ID STREQUAL "AppleClang")
		if(CMAKE_C_COMPILER_TARGET)
			list(PREPEND EXTRA_LINKER_PARAMS "--target=${CMAKE_C_COMPILER_TARGET}")
		endif()
		if(CMAKE_EXE_LINKER_FLAGS)
			string(REPLACE ";" " " _exe_linker_flags_str "${CMAKE_EXE_LINKER_FLAGS}")
			separate_arguments(_exe_linker_flags NATIVE_COMMAND "${_exe_linker_flags_str}")
			set(_expect_ld_path FALSE)
			foreach(_flag IN LISTS _exe_linker_flags)
				if(_expect_ld_path)
					list(APPEND EXTRA_LINKER_PARAMS "--ld-path=${_flag}")
					set(_expect_ld_path FALSE)
				elseif(_flag STREQUAL "--ld-path")
					set(_expect_ld_path TRUE)
				elseif(_flag MATCHES "^--ld-path=(.+)$")
					list(APPEND EXTRA_LINKER_PARAMS "--ld-path=${CMAKE_MATCH_1}")
				endif()
			endforeach()
		endif()
	endif()

	foreach(path ${SOF_LLEXT_LIBS_PATH})
		llext_link_options(${module} -L${path})
		set(EXTRA_LINKER_PARAMS ${EXTRA_LINKER_PARAMS} -L${path})
	endforeach()

	foreach(opt ${SOF_LLEXT_LINK_OPTIONS})
		llext_link_options(${module} ${opt})
		set(EXTRA_LINKER_PARAMS ${EXTRA_LINKER_PARAMS} ${opt})
	endforeach()

	get_target_property(proc_in_file ${module} lib_output)
	get_target_property(proc_out_file ${module} pkg_input)
	get_target_property(proc_pkg_file ${module} pkg_output)
	set(size_file ${PROJECT_BINARY_DIR}/module_size)

	get_property(last_target GLOBAL PROPERTY SOF_LLEXT_LAST_TARGET)
	if(NOT "${last_target}" STREQUAL "")
		add_dependencies(${module}_llext_proc ${last_target})
	endif()
	set_property(GLOBAL PROPERTY SOF_LLEXT_LAST_TARGET ${module})
	set_property(GLOBAL APPEND PROPERTY SOF_LLEXT_ALL_TARGETS ${module})

	add_llext_command(TARGET ${module}
		POST_BUILD
		COMMAND ${CMAKE_COMMAND} -DMODULE=${module} -DZEPHYR_BINARY_DIR=${ZEPHYR_BINARY_DIR}
			-P ${SOF_BASE}scripts/cmake/llext_write_uuids.cmake
	)

	add_llext_command(TARGET ${module}
		POST_BUILD
		COMMAND ${PYTHON_EXECUTABLE} ${SOF_BASE}scripts/llext_link_helper.py -s ${size_file}
			--text-addr=${CONFIG_LIBRARY_BASE_ADDRESS}
			-c $<TARGET_PROPERTY:bintools,elfconvert_command>
			-f ${proc_in_file} -o ${proc_out_file} ${CMAKE_C_COMPILER} --
			${EXTRA_LINKER_PARAMS} $<TARGET_OBJECTS:${module}_llext_lib> ${EXTRA_LIBS}
	)

	add_llext_command(TARGET ${module}
		POST_PKG
		COMMAND ${PYTHON_EXECUTABLE} ${SOF_BASE}scripts/llext_offset_calc.py
			-i ${proc_pkg_file} -s ${size_file}
	)
endfunction()

# Initial SOF module will contain
#
# 1. Application logic - pipeline, audio components, IPC processing, topology
# 2. IP drivers - SSP, DMIC, PM, IPC will transition to Zephyr directly over
#                 time and be removed from the SOF repo.
# 3. Platform IP - PM, init, clocks, IRQs will transition directly to Zephyr
#                  over time and be removed from SOF repo.
# 4. RTOS logic - scheduler, allocator, notifier - as with 2 & 3.
zephyr_interface_library_named(SOF)

# SOF source paths.
cmake_path(SET sof_top_dir NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(SOF_SRC_PATH "${sof_top_dir}/src")

set(SOF_PLATFORM_PATH "${SOF_SRC_PATH}/kernel/platform")
# platform headers that user-space code may include
set(SOF_USER_PLATFORM_PATH "${SOF_SRC_PATH}/platform")
set(SOF_DRIVERS_PATH "${SOF_SRC_PATH}/kernel/drivers")

set(RIMAGE_TOP ${sof_top_dir}/tools/rimage)

# Save path to rimage configuration files in cmake cache for later use by
# rimage during the "west sign" stage
set(RIMAGE_CONFIG_PATH ${RIMAGE_TOP}/config CACHE PATH
    " Path to rimage board configuration files")

# default SOF includes
target_include_directories(SOF INTERFACE ${RIMAGE_TOP}/src/include)
target_include_directories(SOF INTERFACE ${SOF_SRC_PATH}/include)
# kernel-only headers, included as <sof/kernel/...>; LLEXT modules do not get them
target_include_directories(SOF INTERFACE ${SOF_SRC_PATH}/kernel/include)
target_include_directories(SOF INTERFACE ${SOF_SRC_PATH}/kernel/arch/${ARCH}/include)
target_include_directories(SOF INTERFACE ${sof_top_dir}/third_party/include)
target_include_directories(SOF INTERFACE ${sof_top_dir}/zephyr/include)

# Code that only runs in kernel mode, from src/kernel. It is built as a
# library of its own so that it can later be given kernel-only include
# directories. Created before modules_sof so that modules_sof stays the
# current library here; src/kernel/CMakeLists.txt switches to this one.
zephyr_library_named(sof_kernel)
zephyr_library_link_libraries(SOF)

# SOF module init
zephyr_library_named(modules_sof)

# Zephyr C++ code requires 14 or newer standard
set_property(TARGET modules_sof PROPERTY CXX_STANDARD 17)

zephyr_include_directories(include)
zephyr_include_directories(${ZEPHYR_BASE}/kernel/include)
zephyr_include_directories(${ZEPHYR_BASE}/arch/${ARCH}/include)
zephyr_include_directories(${SOF_SRC_PATH}/include/sof/audio/module_adapter/iadk/)
zephyr_include_directories(${SOF_SRC_PATH}/include/sof/audio/module_adapter/library/)

# SOC level sources
# Files that are commented may not be needed.


# New, "de-centralized Zephyr" way. Requires "is_zephyr()" conditionals in
# the decentralized CMakeLists.txt files shared with the host builds.

# Host build duplicate in sof/scripts/cmake/misc.cmake; keep in sync
macro(is_zephyr ret)
	if(CONFIG_ZEPHYR_SOF_MODULE)
		set(${ret} TRUE)
	else()
		set(${ret} FALSE)
	endif()
endmacro()

# Wrappers for the CMake files shared with the host builds.
# Do NOT use these macros in this file or in any other Zephyr-specific
# CMake code.
macro(add_local_sources target)
	if (NOT "${target}" STREQUAL "sof")
		message(FATAL_ERROR "add_local_sources() target is not 'sof'")
	endif()
	zephyr_library_sources(${ARGN})
endmacro()
macro(add_local_sources_ifdef condition target)
	if (NOT "${target}" STREQUAL "sof")
		message(FATAL_ERROR "add_local_sources_ifdef() target is not 'sof'")
	endif()
	zephyr_library_sources_ifdef(${condition} ${ARGN})
endmacro()
macro(sof_list_append_ifdef feature_toggle list)
  if(${${feature_toggle}})
    list(APPEND ${list} ${ARGN})
  endif()
endmacro()

# directories with auxiliary modules need to be listed first
# - llext dependencies need to added to linkage first
add_subdirectory(../src/math/  math_unused_install/)

# remaining directories (in alphabetical order)
add_subdirectory(../src/audio/ audio_unused_install/)
add_subdirectory(../src/debug/ debug_unused_install/)
add_subdirectory(../src/ipc/  ipc_unused_install/)
add_subdirectory(../src/kernel/ kernel_unused_install/)
add_subdirectory(../src/lib/ lib_unused_install/)
add_subdirectory(../src/samples/ samples_unused_install/)
add_subdirectory(../src/schedule/  schedule_unused_install/)
add_subdirectory(test/)

# Old way below: all .c files added by this giant CMake file.

# Intel TGL and CAVS 2.5 platforms
if (CONFIG_SOC_SERIES_INTEL_CAVS_V25)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/intel/cavs/platform.c
		lib/dma.c
	)

	set(PLATFORM "tigerlake")
	zephyr_include_directories(${SOF_PLATFORM_PATH}/intel/cavs/include)
	zephyr_include_directories(${SOF_USER_PLATFORM_PATH}/intel/cavs/include)
endif()

# Intel ACE 1.5 and newer platforms
if (CONFIG_SOC_SERIES_INTEL_ADSP_ACE)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/intel/ace/platform.c
		lib/clk.c
		lib/dma.c
	)

	zephyr_library_sources_ifdef(CONFIG_SOC_ACE15_MTPM
		${SOF_PLATFORM_PATH}/meteorlake/lib/clk.c
	)

	zephyr_library_sources_ifdef(CONFIG_SOC_ACE20_LNL
		${SOF_PLATFORM_PATH}/lunarlake/lib/clk.c
	)

	zephyr_library_sources_ifdef(CONFIG_SOC_ACE30
		${SOF_PLATFORM_PATH}/ace30/lib/clk.c
	)

	zephyr_library_sources_ifdef(CONFIG_SOC_ACE40
		${SOF_PLATFORM_PATH}/novalake/lib/clk.c
	)

	# the LLEXT library manager reserves virtual pages for loadable modules
	if(CONFIG_SOF_VREGIONS OR (CONFIG_LIBRARY_MANAGER AND CONFIG_MM_DRV))
		zephyr_library_sources(lib/vpage.c)
	endif()

	zephyr_library_sources_ifdef(CONFIG_SOF_VREGIONS
		lib/vregion.c
	)

	zephyr_library_sources_ifdef(CONFIG_VIRTUAL_HEAP
		lib/regions_mm.c
	)

	zephyr_library_sources_ifdef(CONFIG_LL_WATCHDOG
		${SOF_PLATFORM_PATH}/intel/ace/lib/watchdog.c
	)

	if (CONFIG_SOC_ACE15_MTPM)
		set(PLATFORM "meteorlake")
	elseif(CONFIG_SOC_ACE20_LNL)
		set(PLATFORM "lunarlake")
	elseif(CONFIG_SOC_ACE30)
		set(PLATFORM "ace30")
	elseif(CONFIG_SOC_ACE40)
		set(PLATFORM "novalake")
	endif()

	zephyr_include_directories(${SOF_PLATFORM_PATH}/intel/ace/include)
	zephyr_include_directories(${SOF_USER_PLATFORM_PATH}/intel/ace/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/${PLATFORM}/include)
endif()

# NXP IMX8 platforms
if (CONFIG_SOC_MIMX8QM6_ADSP OR CONFIG_SOC_MIMX8QX6_ADSP)
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx8/platform.c
		${SOF_PLATFORM_PATH}/imx8/lib/clk.c
	)

	# SOF core infrastructure - runs on top of Zephyr
	zephyr_library_sources(
		lib/dma.c
	)

	set(PLATFORM "imx8")

	# IPC4 rimage target; FORCE since board.cmake already set it.
	# imx8 (QM) and imx8x (QXP) use distinct targets.
	if (CONFIG_IPC_MAJOR_4)
		if (CONFIG_SOC_MIMX8QX6_ADSP)
			set(rimage_ipc4_target imx8x_ipc4)
		else()
			set(rimage_ipc4_target imx8_ipc4)
		endif()
		set(RIMAGE_TARGET ${rimage_ipc4_target} CACHE STRING "rimage target" FORCE)
		set(CACHED_RIMAGE_TARGET ${rimage_ipc4_target} CACHE STRING
		    "Selected rimage target" FORCE)

		# keep .module from --gc-sections
		zephyr_linker_sources(DATA_SECTIONS
			${sof_top_dir}/src/platform/imx8/linker/module-section.ld)
	endif()
endif()

if (CONFIG_SOC_MIMX8ML8_ADSP)
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx8m/platform.c
		${SOF_PLATFORM_PATH}/imx8m/lib/clk.c
	)

	# SOF core infrastructure - runs on top of Zephyr
	zephyr_library_sources(
		lib/dma.c
	)

	set(PLATFORM "imx8m")

	# IPC4 rimage target; FORCE since board.cmake already set it
	if (CONFIG_IPC_MAJOR_4)
		set(RIMAGE_TARGET imx8m_ipc4 CACHE STRING "rimage target" FORCE)
		set(CACHED_RIMAGE_TARGET imx8m_ipc4 CACHE STRING
		    "Selected rimage target" FORCE)

		# keep .module from --gc-sections; ROM_SECTIONS so it is loaded
		zephyr_linker_sources(ROM_SECTIONS
			${sof_top_dir}/src/platform/imx8m/linker/module-section.ld)
	endif()
endif()

if (CONFIG_SOC_MIMX8ML8_M7)
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx8m_cm7/platform.c
		${SOF_PLATFORM_PATH}/imx8m_cm7/lib/clk.c
		lib/dma.c
	)

	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	# SOF-specific linker script additions
	zephyr_linker_sources(DATA_SECTIONS ${sof_top_dir}/src/kernel/platform/imx8m_cm7/linker/data-sections.ld)

	set(PLATFORM "imx8m_cm7")

	add_custom_target(zephyr.ri ALL
			  DEPENDS ${CMAKE_BINARY_DIR}/zephyr/zephyr.ri)

	add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/zephyr/zephyr.ri
			   COMMAND west sign --if-tool-available --tool rimage
			   --build-dir ${CMAKE_BINARY_DIR} ${WEST_SIGN_OPTS}
			   DEPENDS ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME})

	board_set_rimage_target(imx8m_cm7)

endif()

if (CONFIG_SOC_MIMX8UD7_ADSP)
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx8ulp/platform.c
		${SOF_PLATFORM_PATH}/imx8ulp/lib/clk.c
	)

	# SOF core infrastructure - runs on top of Zephyr
	zephyr_library_sources(
		lib/dma.c
	)

	set(PLATFORM "imx8ulp")

	# IPC4 rimage target; FORCE since board.cmake already set it
	if (CONFIG_IPC_MAJOR_4)
		set(RIMAGE_TARGET imx8ulp_ipc4 CACHE STRING "rimage target" FORCE)
		set(CACHED_RIMAGE_TARGET imx8ulp_ipc4 CACHE STRING
		    "Selected rimage target" FORCE)

		# keep .module from --gc-sections
		zephyr_linker_sources(DATA_SECTIONS
			${sof_top_dir}/src/platform/imx8ulp/linker/module-section.ld)
	endif()
endif()

if (CONFIG_SOC_MIMX9352_A55)
	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx93_a55/platform.c
		${SOF_PLATFORM_PATH}/imx93_a55/lib/clk.c
		lib/dma.c
	)

	# Drivers
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	set(PLATFORM "imx93_a55")
endif()

if (CONFIG_SOC_MIMX9596_M7)

	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/imx95/platform.c
		${SOF_PLATFORM_PATH}/imx95/lib/clk.c
		lib/dma.c
	)

	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/imx/ipc.c
	)

	# SOF-specific linker script additions
	zephyr_linker_sources(DATA_SECTIONS ${sof_top_dir}/src/kernel/platform/imx95/linker/data-sections.ld)

	set(PLATFORM "imx95")

	# no longer done in Zephyr and should be handled by SOF
	# See [1], [2], and [3] for more context
	#
	# [1]: https://github.com/zephyrproject-rtos/zephyr/issues/91061
	# [2]: https://github.com/zephyrproject-rtos/zephyr/pull/97946
	# [3]: https://github.com/zephyrproject-rtos/zephyr/pull/97988
	add_custom_target(zephyr.ri ALL
			  DEPENDS ${CMAKE_BINARY_DIR}/zephyr/zephyr.ri)

	add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/zephyr/zephyr.ri
			   COMMAND west sign --if-tool-available --tool rimage
			   --build-dir ${CMAKE_BINARY_DIR} ${WEST_SIGN_OPTS}
			   DEPENDS ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME})

	board_set_rimage_target(imx95)

	# IPC4 rimage target; FORCE since board.cmake already set it
	if (CONFIG_IPC_MAJOR_4)
		set(RIMAGE_TARGET imx95_ipc4 CACHE STRING "rimage target" FORCE)
		set(CACHED_RIMAGE_TARGET imx95_ipc4 CACHE STRING
		    "Selected rimage target" FORCE)

		# keep .module from --gc-sections
		zephyr_linker_sources(DATA_SECTIONS
			${sof_top_dir}/src/kernel/platform/imx95/linker/module-section.ld)
	endif()
endif()

# AMD RMB platforms
if (CONFIG_SOC_ACP_6_0)
    zephyr_library_sources(
		${SOF_DRIVERS_PATH}/amd/common/acp_bt_dai.c
		${SOF_DRIVERS_PATH}/amd/common/acp_dma.c
		${SOF_DRIVERS_PATH}/amd/common/acp_dmic_dai.c
		${SOF_DRIVERS_PATH}/amd/common/acp_dmic_dma.c
		${SOF_DRIVERS_PATH}/amd/common/acp_sp_dma.c
		${SOF_DRIVERS_PATH}/amd/common/ipc.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_bt_dma.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_dma.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_dmic_dma.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_hs_dai.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_hs_dma.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_sp_dai.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/acp_sp_dma.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/interrupt.c
		${SOF_DRIVERS_PATH}/amd/rembrandt/ipc.c
	)

	# Platform sources
	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/amd/rembrandt/platform.c
		${SOF_PLATFORM_PATH}/amd/rembrandt/lib/clk.c
		${SOF_PLATFORM_PATH}/amd/rembrandt/lib/dai.c
		${SOF_PLATFORM_PATH}/amd/rembrandt/lib/dma.c
	)

	# SOF core infrastructure - runs on top of Zephyr
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/interrupt.c
	)

	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/rembrandt/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/common/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/rembrandt/include/arch)

	set(PLATFORM "acp_6_0")
endif()

if (CONFIG_SOC_ACP_7_0)
	# Platform sources
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/amd/rembrandt/ipc.c
		${SOF_DRIVERS_PATH}/amd/common/ipc.c
		${SOF_PLATFORM_PATH}/amd/acp_7_0/platform.c
		${SOF_PLATFORM_PATH}/amd/acp_7_0/lib/clk.c
	)
    zephyr_library_sources(lib/dma.c)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/acp_7_0/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/common/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/acp_7_0/include/arch)

	set(PLATFORM "acp_7_0")
endif()

if (CONFIG_SOC_ACP_7_X)
	# Platform sources
	zephyr_library_sources(
		${SOF_DRIVERS_PATH}/amd/acp_7_x/ipc.c
		${SOF_PLATFORM_PATH}/amd/acp_7_x/platform.c
		${SOF_PLATFORM_PATH}/amd/acp_7_x/lib/clk.c
	)
	zephyr_library_sources(lib/dma.c)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/acp_7_x/include)
	zephyr_include_directories(${SOF_PLATFORM_PATH}/amd/common/include)
	set(PLATFORM "acp_7_x")
endif()

if (CONFIG_SOC_FAMILY_MTK)
	set(PLATFORM "mtk")

	zephyr_library_sources(
		${SOF_PLATFORM_PATH}/mtk/platform.c
		${SOF_PLATFORM_PATH}/mtk/dai.c
		${SOF_DRIVERS_PATH}/mediatek/afe/afe-drv.c
	)

	if (CONFIG_ZEPHYR_NATIVE_DRIVERS)
		# Native Zephyr DMA/DAI path
		zephyr_library_sources(
			lib/dma.c
			${SOF_DRIVERS_PATH}/mediatek/afe/zephyr_mtk_afe_memif.c
			${SOF_DRIVERS_PATH}/mediatek/afe/zephyr_mtk_host_dma.c
			${SOF_DRIVERS_PATH}/mediatek/afe/zephyr_mtk_dai.c
		)
	else()
		# Legacy DMA path
		zephyr_library_sources(
			${SOF_DRIVERS_PATH}/generic/dummy-dma.c
			${SOF_DRIVERS_PATH}/mediatek/afe/afe-memif.c
			${SOF_DRIVERS_PATH}/mediatek/afe/afe-dai.c
		)
	endif()
endif()

# Building for native_posix-based whole-OS host emulator
zephyr_library_sources_ifdef(CONFIG_ZEPHYR_POSIX
	${SOF_PLATFORM_PATH}/posix/dma.c
	${SOF_PLATFORM_PATH}/posix/ipc.c
	${SOF_PLATFORM_PATH}/posix/posix.c
)

zephyr_library_sources_ifdef(CONFIG_ARCH_POSIX_LIBFUZZER
	${SOF_PLATFORM_PATH}/posix/fuzz.c
)

zephyr_library_sources_ifdef(CONFIG_DAI_POSIX
	${SOF_PLATFORM_PATH}/posix/dai_virtual.c
)

if (CONFIG_BOARD_QEMU_XTENSA)
	set(PLATFORM "qemu_xtensa")
	zephyr_library_sources(${SOF_PLATFORM_PATH}/qemu_xtensa/platform.c)
endif()

if(NOT DEFINED PLATFORM)
	message(FATAL_ERROR "PLATFORM is not defined, check your Kconfiguration?")
endif()
zephyr_include_directories(${SOF_PLATFORM_PATH}/${PLATFORM}/include)
# not every platform has one yet, the compiler skips missing directories
zephyr_include_directories(${SOF_USER_PLATFORM_PATH}/${PLATFORM}/include)

if(CONFIG_SOF_USERSPACE_INTERFACE_DMA)
	zephyr_library_sources(syscall/sof_dma.c)
	zephyr_syscall_header(include/sof/lib/sof_dma.h)
endif()

# Mandatory Files used on all platforms.
# Commented files will be added/removed as integration dictates.
zephyr_library_sources(

	# SOF core infrastructure - runs on top of Zephyr
	${SOF_SRC_PATH}/kernel/arch/xtensa/drivers/cache_attr.c

	# Bridge wrapper between SOF and Zephyr APIs - Will shrink over time.
	wrapper.c
	edf_schedule.c
	schedule.c
	lib/alloc.c
	lib/cpu.c
	lib/pm_runtime.c
	lib/userspace_helper.c

	# Common library functions - Will be moved to Zephyr over time
	lib.c
)

# SOF module interface functions
add_subdirectory(../src/module module_unused_install/)

if(CONFIG_COLD_STORE_EXECUTE_DRAM)
zephyr_library_sources_ifdef(CONFIG_FAST_GET lib/fast-get.c)
endif()

# Optional SOF sources - depends on Kconfig - WIP

zephyr_library_sources_ifdef(CONFIG_SOF_BOOT_TEST
       boot_test.c
)

zephyr_library_sources_ifdef(CONFIG_SHELL
       sof_shell.c
)

zephyr_syscall_header(include/sof/lib/cpu.h)
zephyr_library_sources_ifdef(CONFIG_USERSPACE syscall/cpu.c)
zephyr_library_sources_ifdef(CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK syscall/caller.c)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/audio/module_adapter/module/generic.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/audio/kpb.h)
if(CONFIG_USERSPACE AND CONFIG_KPB_CLI_Q)
	zephyr_library_sources(syscall/kpb.c)
endif()
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/lib/fast-get.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/ipc/ipc_reply.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/schedule/dp_schedule.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/debug/telemetry/telemetry.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/schedule/ll_schedule_domain.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/ipc4/handler.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/ipc/msg.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/lib/vregion.h)
zephyr_library_sources_ifdef(CONFIG_SOF_USERSPACE_INTERFACE_VREGION syscall/vregion.c)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/lib/dai-zephyr.h)
zephyr_syscall_header(${SOF_SRC_PATH}/include/sof/lib_manager.h)
zephyr_library_sources_ifdef(CONFIG_USERSPACE syscall/dai.c)

zephyr_syscall_header(${SOF_SRC_PATH}/include/user/debug_stream_slot.h)

zephyr_syscall_header(${SOF_SRC_PATH}/include/ipc4/notification.h)

zephyr_library_link_libraries(SOF)
target_link_libraries(SOF INTERFACE zephyr_interface)

# Linker snippet for the UUID table
zephyr_linker_sources("ROM_SECTIONS" uuid-snippet.ld)

# Setup SOF directories
set(SOF_ROOT_SOURCE_DIRECTORY ${sof_top_dir})
set(SOF_ROOT_BINARY_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# This generated/ directory is shared with Zephyr.
# PROJECT_BINARY_DIR is build/zephyr/
set(GENERATED_DIRECTORY ${PROJECT_BINARY_DIR}/include/generated)

set(VERSION_H_PATH ${GENERATED_DIRECTORY}/sof_versions.h)

find_package(Python3 COMPONENTS Interpreter)
set(PYTHON3 "${Python3_EXECUTABLE}")

if (NOT CONFIG_COMPILER_INLINE_FUNCTION_OPTION)
target_compile_options(SOF INTERFACE -fno-inline-functions)
endif()

# SOF needs `typeof`, `__VA_ARGS__` and maybe other GNU C99
# extensions. TODO other flags required ?
target_compile_options(SOF INTERFACE $<$<COMPILE_LANGUAGE:C,ASM>: -std=gnu99>)

# Toolchain info
add_definitions(-DXCC_TOOLS_VERSION="${ZEPHYR_TOOLCHAIN_VARIANT}" -DCC_OPTIMIZE_FLAGS="${OPTIMIZATION_FLAG}")

# create version information
include(../scripts/cmake/version.cmake)

include(../scripts/cmake/uuid-registry.cmake)

# Everything under src/kernel belongs in sof_kernel, also the platform, driver
# and architecture sources that this file lists itself rather than adding
# them from src/kernel/CMakeLists.txt. Move them out of modules_sof.
get_target_property(modules_sof_sources modules_sof SOURCES)
cmake_path(SET sof_kernel_src_dir NORMALIZE "${SOF_SRC_PATH}/kernel/")
set(sof_kernel_listed_sources)
foreach(src ${modules_sof_sources})
	cmake_path(ABSOLUTE_PATH src NORMALIZE OUTPUT_VARIABLE abs_src)
	string(FIND "${abs_src}" "${sof_kernel_src_dir}" pos)
	if(pos EQUAL 0)
		list(APPEND sof_kernel_listed_sources ${src})
	endif()
endforeach()
if(sof_kernel_listed_sources)
	list(REMOVE_ITEM modules_sof_sources ${sof_kernel_listed_sources})
	set_property(TARGET modules_sof PROPERTY SOURCES ${modules_sof_sources})
	target_sources(sof_kernel PRIVATE ${sof_kernel_listed_sources})
endif()

# Create Trace realtive file paths
sof_append_relative_path_definitions(modules_sof)
sof_append_relative_path_definitions(sof_kernel)

# Ensure all LLEXT module objects wait for generated uuid-registry.h before compiling.
get_property(_all_llexts GLOBAL PROPERTY SOF_LLEXT_ALL_TARGETS)
if(_all_llexts)
	foreach(_mod IN LISTS _all_llexts)
		add_dependencies(${_mod}_llext_lib uuid_reg_h)
	endforeach()
endif()

endif() # CONFIG_SOF_FULL_ZEPHYR_APPLICATION
