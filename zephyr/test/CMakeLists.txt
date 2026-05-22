if(CONFIG_SOF_BOOT_TEST)
  if(NOT CONFIG_SOF_USERSPACE_LL)
    zephyr_library_sources_ifdef(CONFIG_VIRTUAL_HEAP
      vmh.c
    )
  endif()

  zephyr_library_sources_ifdef(CONFIG_SOF_VREGIONS
    vpage.c vregion.c
  )
  zephyr_library_sources_ifdef(CONFIG_USERSPACE
    userspace/ksem.c
  )
  if(CONFIG_SOF_USERSPACE_APPLICATION AND CONFIG_ZEPHYR_DP_SCHEDULER)
    zephyr_library_sources(dp_cancel.c)
  endif()
endif()

if(CONFIG_SOF_BOOT_TEST_STANDALONE AND CONFIG_SOF_USERSPACE_INTERFACE_DMA)
  if(CONFIG_DT_HAS_INTEL_ADSP_HDA_HOST_IN_ENABLED)
    zephyr_library_sources(userspace/test_intel_hda_dma.c)
  endif()
  if(CONFIG_DT_HAS_INTEL_ADSP_HDA_SSP_CAP_ENABLED)
    zephyr_library_sources(userspace/test_intel_ssp_dai.c)
  endif()
endif()

if(CONFIG_SOF_BOOT_TEST_STANDALONE AND CONFIG_USERSPACE)
  zephyr_library_sources(userspace/test_mailbox.c)
endif()

if(CONFIG_SOF_BOOT_TEST_STANDALONE AND CONFIG_SOF_USERSPACE_LL)
  zephyr_library_sources(userspace/test_ll_task.c)
  zephyr_library_sources(userspace/test_ll_karea.c)
  zephyr_library_sources(userspace/test_ipc_msg_queue.c)
  zephyr_library_sources(userspace/test_ll_user_heap.c)
endif()

if(CONFIG_SOF_BOOT_TEST_STANDALONE AND CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK AND
   CONFIG_IPC_MAJOR_4)
  zephyr_library_sources(userspace/test_syscall_caller.c)
endif()

if(CONFIG_SOF_BOOT_TEST_STANDALONE AND CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK AND
   CONFIG_SOF_USERSPACE_APPLICATION AND CONFIG_ZEPHYR_DP_SCHEDULER)
  zephyr_library_sources(userspace/test_dp_kick.c)
endif()

# Rust template module ZTest. Cross-builds the all-Rust SOF audio
# module crate (src/audio/rust_template/rust) as a staticlib and links
# it into the firmware, so audio/test_rust_template.c can drive the
# function pointers in rust_template_interface directly.
if(CONFIG_RUST_TEMPLATE_ZTEST)
  set(_sof_root ${ZEPHYR_CURRENT_MODULE_DIR})
  include(${_sof_root}/scripts/cmake/rust.cmake)

  if(DEFINED ENV{SOF_RUST_XTENSA_TARGET})
    set(_rust_target $ENV{SOF_RUST_XTENSA_TARGET})
  else()
    set(_rust_target $ENV{HOME}/work/rust/xtensa-intel_ace30_adsp-zephyr-elf.json)
  endif()

  sof_rust_staticlib(rust_template_rust
    CRATE_DIR ${_sof_root}/src/audio/rust_template/rust
    TARGET    ${_rust_target}
    BUILD_STD
    STRIP_COMPILER_BUILTINS
  )
  zephyr_library_sources(audio/test_rust_template.c)
  # Out-of-line wrappers for the static inline source/sink helpers.
  zephyr_library_sources(${_sof_root}/rust/sof_module/c_shim/sof_rust_source_sink.c)
  # Out-of-line wrappers for mod_alloc()/mod_free(), used by the
  # sof_module global allocator.
  zephyr_library_sources(${_sof_root}/rust/sof_module/c_shim/sof_rust_mod_alloc.c)
  # Accessors for struct bind_info, used by sof_module::BindData.
  zephyr_library_sources(${_sof_root}/rust/sof_module/c_shim/sof_rust_bind.c)
  # LOG shims for the sof_rust_template_log_*() calls in the crate.
  zephyr_library_sources(${_sof_root}/src/audio/rust_template/rust_template_log.c)
  zephyr_library_link_libraries(rust_template_rust)
endif()
