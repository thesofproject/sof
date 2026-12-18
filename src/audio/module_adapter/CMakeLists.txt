# SPDX-License-Identifier: BSD-3-Clause

if(CONFIG_IPC_MAJOR_3)
	add_local_sources(sof module_adapter.c module_adapter_ipc3.c module/generic.c)
elseif(CONFIG_IPC_MAJOR_4)
	add_local_sources(sof module_adapter.c module_adapter_ipc4.c module/generic.c)
endif()

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

	# modules and codecs in alphabetical order
if (CONFIG_IPC_MAJOR_3)
	zephyr_library_sources_ifdef(CONFIG_CADENCE_CODEC module/cadence.c module/cadence_ipc3.c)
elseif (CONFIG_IPC_MAJOR_4)
	zephyr_include_directories(${sof_top_dir}/src/include/sof/audio/cadence)
	zephyr_library_sources_ifdef(CONFIG_CADENCE_CODEC module/cadence.c module/cadence_ipc4.c)
endif()

	# Import a Cadence codec library. A plain file name is looked up in
	# CONFIG_CADENCE_CODEC_LIB_DIR (relative to the SOF top directory),
	# a path with a directory component is used as is.
	function(sof_cadence_lib_import name lib)
		cmake_path(GET lib PARENT_PATH lib_dir)
		if(lib_dir STREQUAL "")
			cmake_path(ABSOLUTE_PATH CONFIG_CADENCE_CODEC_LIB_DIR
				BASE_DIRECTORY ${sof_top_dir} NORMALIZE
				OUTPUT_VARIABLE lib_dir)
			set(lib "${lib_dir}/${lib}")
			if(NOT EXISTS "${lib}")
				message(FATAL_ERROR "Cadence library ${lib} not found, "
					"check CONFIG_CADENCE_CODEC_LIB_DIR. The libraries "
					"must be built for the HiFi version of the DSP.")
			endif()
		endif()
		zephyr_library_import(${name} ${lib})
	endfunction()

	if (CONFIG_CADENCE_CODEC_AAC_DEC)
		sof_cadence_lib_import(xa_aac_dec ${CONFIG_CADENCE_CODEC_AAC_DEC_LIB})
	endif()

	if (CONFIG_CADENCE_CODEC_VORBIS_DEC)
		sof_cadence_lib_import(xa_vorbis_dec ${CONFIG_CADENCE_CODEC_VORBIS_DEC_LIB})
	endif()

	if (CONFIG_CADENCE_CODEC_FLAC_DEC)
		sof_cadence_lib_import(xa_flac_dec ${CONFIG_CADENCE_CODEC_FLAC_DEC_LIB})
	endif()

	if (CONFIG_CADENCE_CODEC_MP3_DEC)
		sof_cadence_lib_import(xa_mp3_dec ${CONFIG_CADENCE_CODEC_MP3_DEC_LIB})
	endif()

	if (CONFIG_CADENCE_CODEC_MP3_ENC)
		sof_cadence_lib_import(xa_mp3_enc ${CONFIG_CADENCE_CODEC_MP3_ENC_LIB})
	endif()

	zephyr_library_sources_ifdef(CONFIG_SOF_COMPRESS_CODEC_PCM_DEC
		module/compress_other/xa_pcm_dec.c)

	if (CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING)
		if(CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING STREQUAL "m" AND DEFINED CONFIG_LLEXT)
			add_subdirectory(module/dolby/llext
					 ${PROJECT_BINARY_DIR}/dolby_dax_audio_processing_llext)
			add_dependencies(app dolby_dax_audio_processing)
		else()
			zephyr_library_sources(
				module/dolby/dax.c
				module/dolby/dax_instance_manager.c
			)
			if (CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING_MOCK)
				zephyr_library_sources(
					module/dolby/dax_mock.c
				)
			else()
				target_link_libraries(SOF INTERFACE m)
				target_link_libraries(SOF INTERFACE c)
				zephyr_library_import(dax_effect
						      ${sof_top_dir}/third_party/lib/libdax.a)
			endif()
		endif()
	endif()

	zephyr_include_directories_ifdef(CONFIG_LIBRARY_MANAGER
		${SOF_SRC_PATH}/include/sof/audio/module_adapter/iadk/
		${SOF_SRC_PATH}/include/sof/audio/module_adapter/library/
	)

	zephyr_library_sources_ifdef(CONFIG_LIBRARY_MANAGER
		library/native_system_agent.c
	)

	zephyr_library_sources_ifdef(CONFIG_INTEL_MODULES
		module/modules.c
		iadk/module_initial_settings_concrete.cpp
		iadk/iadk_module_adapter.cpp
		iadk/system_agent.cpp
		iadk/timestamping_service_provider.cpp
		library/native_system_service.c
	)
	if(CONFIG_INTEL_MODULES AND CONFIG_COMP_KPB)
		zephyr_library_sources(
			iadk/kpb_service.cpp
			library/kpb_service_bridge.c
		)
	endif()

	zephyr_library_sources_ifdef(CONFIG_SOF_USERSPACE_PROXY
		library/userspace_proxy_user.c
	)

	zephyr_library_sources_ifdef(CONFIG_PASSTHROUGH_CODEC
		module/passthrough.c
	)

	if(CONFIG_WAVES_CODEC)
		set(WAVES_DIR module/waves)
		if(CONFIG_WAVES_CODEC STREQUAL "m" AND DEFINED CONFIG_LLEXT)
			add_subdirectory(${WAVES_DIR}/llext ${PROJECT_BINARY_DIR}/waves_llext)
			add_dependencies(app waves)
		else()
			zephyr_library_sources(${WAVES_DIR}/waves.c)
			if(CONFIG_WAVES_CODEC_STUB)
				zephyr_library_sources_ifdef(CONFIG_WAVES_CODEC_STUB
							     ${WAVES_DIR}/maxx_stub.c)
			else()
				zephyr_library_import(waves_codec
					${sof_top_dir}/third_party/lib/libMaxxChrome.a)
			endif()
		endif()
	endif()

	return()
endif()

if(CONFIG_CADENCE_CODEC)
	add_local_sources(sof module/cadence.c)

	if(CONFIG_CADENCE_CODEC_WRAPPER)
		sof_add_static_library(codec_wrapper_lib ${CONFIG_CADENCE_CODEC_WRAPPER_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_AAC_DEC)
		sof_add_static_library(xa_aac_dec ${CONFIG_CADENCE_CODEC_AAC_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_BSAC_DEC)
		sof_add_static_library(xa_bsac_dec ${CONFIG_CADENCE_CODEC_BSAC_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_DAB_DEC)
		sof_add_static_library(xa_dab_dec ${CONFIG_CADENCE_CODEC_DAB_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_DRM_DEC)
		sof_add_static_library(xa_drm_dec ${CONFIG_CADENCE_CODEC_DRM_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_MP3_DEC)
		sof_add_static_library(xa_mp3_dec ${CONFIG_CADENCE_CODEC_MP3_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_MP3_ENC)
		sof_add_static_library(xa_mp3_enc ${CONFIG_CADENCE_CODEC_MP3_ENC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_SBC_DEC)
		sof_add_static_library(xa_sbc_dec ${CONFIG_CADENCE_CODEC_SBC_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_VORBIS_DEC)
		sof_add_static_library(xa_vorbis_dec ${CONFIG_CADENCE_CODEC_VORBIS_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_FLAC_DEC)
		sof_add_static_library(xa_flac_dec ${CONFIG_CADENCE_CODEC_FLAC_DEC_LIB})
	endif()

	if(CONFIG_CADENCE_CODEC_SRC_PP)
		sof_add_static_library(xa_src_pp ${CONFIG_CADENCE_CODEC_SRC_PP_LIB})
	endif()

endif()

if(CONFIG_SOF_COMPRESS_CODEC_PCM_DEC)
	add_subdirectory(module/compress_other)
endif()

if(CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING)
	target_include_directories(sof PRIVATE ${PROJECT_SOURCE_DIR}/third_party/include)
	add_local_sources(sof module/dolby/dax.c)
	add_local_sources(sof module/dolby/dax_instance_manager.c)
	if (CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING_MOCK)
		add_local_sources(sof module/dolby/dax_mock.c)
	else()
		target_link_libraries(sof PRIVATE m)
		target_link_libraries(sof PRIVATE c)
		sof_add_static_library(dax_effect
			${PROJECT_SOURCE_DIR}/third_party/lib/libdax.a)
	endif()
endif()

if(CONFIG_PASSTHROUGH_CODEC)
	add_local_sources(sof module/passthrough.c)
endif()

if(CONFIG_WAVES_CODEC)
	add_local_sources(sof module/waves/waves.c)
	if (CONFIG_WAVES_CODEC_STUB)
		add_local_sources(sof module/waves/maxx_stub.c)
	else()
		sof_add_static_library(MaxxChrome ${CMAKE_CURRENT_LIST_DIR}/lib/release/libMaxxChrome.a)
	endif()
# folder with Waves API must be among include directories
endif()
