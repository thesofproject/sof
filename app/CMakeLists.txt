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

find_package(Zephyr HINTS $ENV{ZEPHYR_BASE})
project(sample_sof)

target_sources(app PRIVATE
    src/main.c
  )

zephyr_library_include_directories(app PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/kernel/arch/xtensa/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/include
  )

# Optional: pull a Rust staticlib hello-world ztest into the firmware
# ztest build. Enabled via CONFIG_RUST_HELLO_ZTEST (off by default).
# The actual ztest sources live under sof/test/ztest/unit/rust_hello/, this just reuses them
# in the firmware-app context.
if(CONFIG_RUST_HELLO_ZTEST)
  set(_sof_root ${CMAKE_CURRENT_SOURCE_DIR}/..)
  set(_rust_hello_dir ${_sof_root}/test/ztest/unit/rust_hello)
  include(${_sof_root}/scripts/cmake/rust.cmake)

  # Resolve the Xtensa Rust target spec the same way
  # sof_rust_llext_module() does, so the staticlib is cross-built
  # for Xtensa rather than for the host triple. Without TARGET,
  # cargo would produce a host x86_64-unknown-linux-gnu archive
  # which the Xtensa BFD linker rejects with
  # "file format not recognized".
  if(DEFINED ENV{SOF_RUST_XTENSA_TARGET})
    set(_rust_target $ENV{SOF_RUST_XTENSA_TARGET})
  else()
    set(_rust_target $ENV{HOME}/work/rust/xtensa-intel_ace30_adsp-zephyr-elf.json)
  endif()

  sof_rust_staticlib(rust_hello
    CRATE_DIR ${_rust_hello_dir}/rust
    TARGET    ${_rust_target}
    BUILD_STD
    STRIP_COMPILER_BUILTINS
  )
  target_sources(app PRIVATE ${_rust_hello_dir}/test_rust_hello_ztest.c)
  target_include_directories(app PRIVATE ${_rust_hello_dir}/rust/include)
  target_link_libraries(app PRIVATE rust_hello)
endif()
