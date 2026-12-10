add_local_sources(sof copier.c copier_hifi.c copier_arm.c copier_riscv.c
		  copier_generic.c copier_host.c copier_dai.c)
if(CONFIG_IPC4_GATEWAY)
	add_local_sources(sof
		copier_ipcgtw.c
	)
endif()

if(CONFIG_COPIER_GAIN)
	add_local_sources(sof copier_gain.c)
endif()
