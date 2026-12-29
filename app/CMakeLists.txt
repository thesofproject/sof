# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.21.0)

# Board specific overlays (these must be before find_package(Zephyr))
# -------------------------------------------------------------------
#
# The default build targets the Linux SOF driver. Overlays added here
# are put before any user given overlays, so that the user overlays
# take precedence. Note that the position within EXTRA_CONF_FILE does
# not control this: Zephyr merges the local EXTRA_CONF_FILE with the
# cache and environment values and keeps the last occurrence of each
# entry, so entries added here are always merged before the user given
# ones. PREPEND is used to make that order explicit.

# The board target may be given in full in BOARD ("intel_adsp/ace30/ptl")
# or split into BOARD and BOARD_QUALIFIERS ("intel_adsp" + "ace30/ptl"),
# so normalize the concatenation of the two.
string(REGEX REPLACE "/+" "/" _sof_board "${BOARD}/${BOARD_QUALIFIERS}")
string(REGEX REPLACE "/$" "" _sof_board "${_sof_board}")
string(REPLACE "/" "_" _sof_board_conf "${_sof_board}")

# Zephyr merges the overlays given in EXTRA_CONF_FILE and the deprecated
# OVERLAY_CONFIG, from both CMake variables and the environment, so look
# at all of them to find out which overlays are used.
set(_sof_conf_files "${EXTRA_CONF_FILE};$ENV{EXTRA_CONF_FILE};${OVERLAY_CONFIG};$ENV{OVERLAY_CONFIG}")

if("${_sof_conf_files}" MATCHES "internal_ci_overlay")
  # Internal CI build: also add the board specific internal CI overlay,
  # if there is one. It is merged before internal_ci_overlay.conf, which
  # is fine as the two do not set the same options.
  set(_sof_ci_overlay
    "${CMAKE_CURRENT_SOURCE_DIR}/overlays/internal_ci/${_sof_board_conf}.conf")
  if(EXISTS "${_sof_ci_overlay}")
    list(PREPEND EXTRA_CONF_FILE "${_sof_ci_overlay}")
  endif()
elseif("${_sof_board}" MATCHES "^intel_adsp/ace[3-9][0-9]/" AND
       NOT "${_sof_conf_files}" MATCHES "ll_userspace_overlay")
  # Intel ACE3.x and newer (e.g. ptl, wcl, nvl): Linux builds use
  # user-space LL.
  list(PREPEND EXTRA_CONF_FILE
    "${CMAKE_CURRENT_SOURCE_DIR}/ll_userspace_overlay.conf")
endif()

# FPGA builds are selected with overlays/<platform>/fpga_overlay.conf. The
# clocks of an FPGA differ from silicon and are described in devicetree,
# so also add the devicetree overlay that sits next to that file, if any.
# The overlay lists can be separated by semicolons or by spaces.
string(REPLACE " " ";" _sof_conf_list "${_sof_conf_files}")
foreach(_sof_conf IN LISTS _sof_conf_list)
  if("${_sof_conf}" MATCHES "fpga_overlay\\.conf$")
    get_filename_component(_sof_fpga_conf "${_sof_conf}" ABSOLUTE
      BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    get_filename_component(_sof_fpga_dir "${_sof_fpga_conf}" DIRECTORY)
    if(EXISTS "${_sof_fpga_dir}/fpga.overlay")
      list(APPEND EXTRA_DTC_OVERLAY_FILE "${_sof_fpga_dir}/fpga.overlay")
    endif()
  endif()
endforeach()

find_package(Zephyr HINTS $ENV{ZEPHYR_BASE})
project(sample_sof)

target_sources(app PRIVATE
    src/main.c
  )

zephyr_library_include_directories(app PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/kernel/arch/xtensa/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/include
  )
