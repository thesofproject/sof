# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sof_unit_audio_resonance_audio)

set(SOF_ROOT "${PROJECT_SOURCE_DIR}/../../../../../")
set(sof_top_dir ${SOF_ROOT})

if(NOT DEFINED SOF_RESONANCE_AUDIO_SRC_DIR)
	set(SOF_RESONANCE_AUDIO_SRC_DIR "${SOF_ROOT}/../modules/audio/resonance-audio")
endif()
cmake_path(NORMAL_PATH SOF_RESONANCE_AUDIO_SRC_DIR)

include(${SOF_ROOT}/scripts/cmake/misc.cmake)
include(${SOF_ROOT}/scripts/cmake/uuid-registry.cmake)

set(_res_mod_dir "${SOF_ROOT}/src/audio/resonance_audio")
set(_res_ra_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/resonance_audio")
set(_res_eigen_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/eigen")
set(_res_pffft_dir "${SOF_RESONANCE_AUDIO_SRC_DIR}/third_party/pffft")

target_include_directories(app PRIVATE
	${_res_mod_dir}
	${SOF_ROOT}/zephyr/include
	${SOF_ROOT}/src/include
	${SOF_ROOT}/src/kernel/include
	${SOF_ROOT}/src/kernel/platform/posix/include
	${SOF_ROOT}/src/platform/posix/include
	${SOF_ROOT}/src/audio
	${SOF_ROOT}/tools/rimage/src/include
	${SOF_ROOT}/test/cmocka/include
	${PROJECT_BINARY_DIR}/include/generated
	${SOF_RESONANCE_AUDIO_SRC_DIR}
	${_res_ra_dir}
	${_res_eigen_dir}
	${_res_pffft_dir}
)

target_compile_definitions(app PRIVATE
	-DCONFIG_ZEPHYR_POSIX=1
	-DCONFIG_LIBRARY=1
	-DUNIT_TEST=1
	-DNDEBUG=1
)

set(_res_pffft_srcs
	"${_res_pffft_dir}/pffft.c"
	"${_res_pffft_dir}/fftpack.c"
)

set(_res_cxx_srcs
	"${_res_mod_dir}/resonance_wrapper.cpp"
	"${_res_mod_dir}/resonance_shims.cpp"
	"${_res_ra_dir}/dsp/sh_hrir_creator.cc"
	"${SOF_RESONANCE_AUDIO_SRC_DIR}/platforms/common/room_effects_utils.cc"
	"${_res_ra_dir}/ambisonics/ambisonic_binaural_decoder.cc"
	"${_res_ra_dir}/ambisonics/ambisonic_lookup_table.cc"
	"${_res_ra_dir}/ambisonics/associated_legendre_polynomials_generator.cc"
	"${_res_ra_dir}/ambisonics/foa_rotator.cc"
	"${_res_ra_dir}/ambisonics/hoa_rotator.cc"
	"${_res_ra_dir}/ambisonics/stereo_from_soundfield_converter.cc"
	"${_res_ra_dir}/base/audio_buffer.cc"
	"${_res_ra_dir}/base/channel_view.cc"
	"${_res_ra_dir}/base/misc_math.cc"
	"${_res_ra_dir}/base/simd_utils.cc"
	"${_res_ra_dir}/base/spherical_angle.cc"
	"${_res_ra_dir}/config/source_config.cc"
	"${_res_ra_dir}/dsp/biquad_filter.cc"
	"${_res_ra_dir}/dsp/channel_converter.cc"
	"${_res_ra_dir}/dsp/circular_buffer.cc"
	"${_res_ra_dir}/dsp/delay_filter.cc"
	"${_res_ra_dir}/dsp/distance_attenuation.cc"
	"${_res_ra_dir}/dsp/fft_manager.cc"
	"${_res_ra_dir}/dsp/filter_coefficient_generators.cc"
	"${_res_ra_dir}/dsp/fir_filter.cc"
	"${_res_ra_dir}/dsp/gain.cc"
	"${_res_ra_dir}/dsp/gain_mixer.cc"
	"${_res_ra_dir}/dsp/gain_processor.cc"
	"${_res_ra_dir}/dsp/mixer.cc"
	"${_res_ra_dir}/dsp/mono_pole_filter.cc"
	"${_res_ra_dir}/dsp/multi_channel_iir.cc"
	"${_res_ra_dir}/dsp/near_field_processor.cc"
	"${_res_ra_dir}/dsp/occlusion_calculator.cc"
	"${_res_ra_dir}/dsp/partitioned_fft_filter.cc"
	"${_res_ra_dir}/dsp/resampler.cc"
	"${_res_ra_dir}/dsp/shoe_box_room.cc"
	"${_res_ra_dir}/dsp/stereo_panner.cc"
	"${_res_ra_dir}/dsp/utils.cc"
	"${_res_ra_dir}/graph/ambisonic_binaural_decoder_node.cc"
	"${_res_ra_dir}/graph/ambisonic_mixing_encoder_node.cc"
	"${_res_ra_dir}/graph/buffered_source_node.cc"
	"${_res_ra_dir}/graph/foa_rotator_node.cc"
	"${_res_ra_dir}/graph/gain_mixer_node.cc"
	"${_res_ra_dir}/graph/gain_node.cc"
	"${_res_ra_dir}/graph/graph_manager.cc"
	"${_res_ra_dir}/graph/hoa_rotator_node.cc"
	"${_res_ra_dir}/graph/mixer_node.cc"
	"${_res_ra_dir}/graph/mono_from_soundfield_node.cc"
	"${_res_ra_dir}/graph/near_field_effect_node.cc"
	"${_res_ra_dir}/graph/occlusion_node.cc"
	"${_res_ra_dir}/graph/source_parameters_manager.cc"
	"${_res_ra_dir}/graph/stereo_mixing_panner_node.cc"
	"${_res_ra_dir}/node/processing_node.cc"
	"${_res_ra_dir}/node/sink_node.cc"
	"${_res_ra_dir}/node/source_node.cc"
	"${_res_ra_dir}/utils/buffer_crossfader.cc"
	"${_res_ra_dir}/utils/planar_interleaved_conversion.cc"
	"${_res_ra_dir}/utils/sample_type_conversion.cc"
	"${_res_ra_dir}/utils/sum_and_difference_processor.cc"
)

set(_res_clang_warn_opts "")
if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
	set(_res_clang_warn_opts "-Wno-#warnings")
endif()

set_source_files_properties(${_res_pffft_srcs} PROPERTIES
	COMPILE_DEFINITIONS "PFFFT_SIMD_DISABLE=1;_GNU_SOURCE=1;M_PI=3.14159265358979323846"
	COMPILE_OPTIONS "-Wno-unused-function;-Wno-double-promotion;${_res_clang_warn_opts}"
)

set_source_files_properties(${_res_cxx_srcs} PROPERTIES
	COMPILE_DEFINITIONS "PFFFT_SIMD_DISABLE=1;DISABLE_SIMD=1;EIGEN_MPL2_ONLY=1;EIGEN_NO_DEBUG=1;EIGEN_DONT_VECTORIZE=1;RESONANCE_EMBEDDED=1;RESONANCE_FOA_ONLY=1;RESONANCE_DISABLE_ROOM_REVERB=1"
	COMPILE_OPTIONS "-std=c++17;-fno-exceptions;-fno-rtti;-Wno-unused-function;-Wno-double-promotion;-Wno-deprecated-declarations;-Wno-sign-compare;${_res_clang_warn_opts}"
)

target_sources(app PRIVATE
	resonance_audio_ztest.c
	resonance_audio_test_alloc.c
	${SOF_ROOT}/test/ztest/unit/common/sof_context.c
	${_res_mod_dir}/resonance_audio.c
	${_res_mod_dir}/resonance_audio-real.c
	${_res_mod_dir}/resonance_shims.c
	${_res_pffft_srcs}
	${_res_cxx_srcs}
	${SOF_ROOT}/src/audio/module_adapter/module_adapter.c
	${SOF_ROOT}/src/audio/module_adapter/module_adapter_ipc4.c
	${SOF_ROOT}/src/audio/module_adapter/module/generic.c
	${SOF_ROOT}/src/audio/buffers/comp_buffer.c
	${SOF_ROOT}/src/audio/buffers/audio_buffer.c
	${SOF_ROOT}/src/audio/source_api_helper.c
	${SOF_ROOT}/src/audio/sink_api_helper.c
	${SOF_ROOT}/src/audio/sink_source_utils.c
	${SOF_ROOT}/src/math/numbers.c
	${SOF_ROOT}/src/audio/audio_stream.c
	${SOF_ROOT}/src/audio/component.c
	${SOF_ROOT}/src/audio/data_blob.c
	${SOF_ROOT}/src/module/audio/source_api.c
	${SOF_ROOT}/src/module/audio/sink_api.c
	${SOF_ROOT}/src/ipc/ipc4/helper.c
	${SOF_ROOT}/src/ipc/ipc-common.c
	${SOF_ROOT}/src/ipc/ipc-helper.c
	${SOF_ROOT}/src/lib/objpool.c
)

set_source_files_properties(
	${SOF_ROOT}/src/ipc/ipc4/helper.c
	PROPERTIES COMPILE_OPTIONS "-Wno-unused-variable"
)

sof_append_relative_path_definitions(app)
