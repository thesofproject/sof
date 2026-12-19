if(CONFIG_SOF_BOOT_TEST)
  if(NOT CONFIG_SOF_USERSPACE_LL)
    zephyr_library_sources_ifdef(CONFIG_VIRTUAL_HEAP
      vmh.c
    )
  endif()

  zephyr_library_sources_ifdef(CONFIG_SOF_VREGIONS
    vpage.c vregion.c
  )
  zephyr_library_sources_ifdef(CONFIG_SOF_DMA_MEMCPY
    dma_memcpy.c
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
