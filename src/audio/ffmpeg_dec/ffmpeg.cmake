# SPDX-License-Identifier: BSD-3-Clause
#
# Cross-build decoder-only FFmpeg static libraries for the ffmpeg_dec module.
#
# Invokes FFmpeg's autotools build as an ExternalProject, cross-compiled with the
# Zephyr target toolchain, enabling only the decoders selected in Kconfig. The
# source comes from the west-pinned FFmpeg project (see west.yml). Produces
# libavcodec/libavutil/libswresample .a under ${FFMPEG_INSTALL_DIR} for the LLEXT
# to link, and defines the 'ffmpeg_ext' target it must depend on.

include(ExternalProject)

# --- 1. Locate the FFmpeg source (west module), overridable for local trees ---
if(NOT DEFINED SOF_FFMPEG_SRC_DIR)
	set(SOF_FFMPEG_SRC_DIR "${sof_top_dir}/../modules/audio/ffmpeg"
	    CACHE PATH "FFmpeg source tree (west-pinned)")
endif()
cmake_path(NORMAL_PATH SOF_FFMPEG_SRC_DIR)
if(NOT EXISTS "${SOF_FFMPEG_SRC_DIR}/configure")
	message(FATAL_ERROR
		"ffmpeg_dec: FFmpeg source not found at '${SOF_FFMPEG_SRC_DIR}'.\n"
		"Run 'west update' (FFmpeg is pinned in west.yml) or pass "
		"-DSOF_FFMPEG_SRC_DIR=<path-to-clean-ffmpeg-checkout>.")
endif()

# --- 2. Kconfig -> --enable-decoder / --enable-parser / --enable-encoder lists ---
set(_ff_decoders "")
set(_ff_parsers "")
set(_ff_encoders "")
if(CONFIG_FFMPEG_DEC_FLAC)
	list(APPEND _ff_decoders flac)
	list(APPEND _ff_parsers  flac)
endif()
if(CONFIG_FFMPEG_DEC_AAC)
	list(APPEND _ff_decoders aac_fixed)
	list(APPEND _ff_parsers  aac aac_latm)
endif()
if(CONFIG_FFMPEG_DEC_OPUS)
	list(APPEND _ff_decoders opus)
	list(APPEND _ff_parsers  opus)
endif()
if(CONFIG_FFMPEG_DEC_MP3)
	list(APPEND _ff_decoders mp3)
	list(APPEND _ff_parsers  mpegaudio)
endif()
if(CONFIG_FFMPEG_DEC_ALAC)
	list(APPEND _ff_decoders alac)
endif()
if(CONFIG_FFMPEG_DEC_SBC)
	list(APPEND _ff_decoders sbc)
	list(APPEND _ff_parsers  sbc)
endif()
if(CONFIG_FFMPEG_DEC_G722)
	list(APPEND _ff_decoders adpcm_g722)
endif()
if(CONFIG_FFMPEG_DEC_APTX)
	list(APPEND _ff_decoders aptx)
endif()
if(CONFIG_FFMPEG_DEC_APTX_HD)
	list(APPEND _ff_decoders aptx_hd)
endif()
if(CONFIG_FFMPEG_DEC_G726)
	list(APPEND _ff_decoders adpcm_g726 adpcm_g726le)
endif()
if(CONFIG_FFMPEG_DEC_ALAW)
	list(APPEND _ff_decoders pcm_alaw)
endif()
if(CONFIG_FFMPEG_DEC_MULAW)
	list(APPEND _ff_decoders pcm_mulaw)
endif()
if(CONFIG_FFMPEG_DEC_VORBIS)
	list(APPEND _ff_decoders vorbis)
endif()
if(CONFIG_FFMPEG_ENC_FLAC)
	list(APPEND _ff_encoders flac)
endif()
if(CONFIG_FFMPEG_ENC_ALAC)
	list(APPEND _ff_encoders alac)
endif()
if(CONFIG_FFMPEG_ENC_SBC)
	list(APPEND _ff_encoders sbc)
endif()
if(CONFIG_FFMPEG_ENC_G722)
	list(APPEND _ff_encoders adpcm_g722)
endif()
if(CONFIG_FFMPEG_ENC_APTX)
	list(APPEND _ff_encoders aptx)
endif()
if(CONFIG_FFMPEG_ENC_APTX_HD)
	list(APPEND _ff_encoders aptx_hd)
endif()
if(CONFIG_FFMPEG_ENC_G726)
	list(APPEND _ff_encoders adpcm_g726 adpcm_g726le)
endif()
if(CONFIG_FFMPEG_ENC_ALAW)
	list(APPEND _ff_encoders pcm_alaw)
endif()
if(CONFIG_FFMPEG_ENC_MULAW)
	list(APPEND _ff_encoders pcm_mulaw)
endif()
if(CONFIG_FFMPEG_ENC_OPUS)
	list(APPEND _ff_encoders opus)
endif()
# At least one decoder, encoder, or filter must be selected.
if(NOT _ff_decoders AND NOT _ff_encoders AND NOT CONFIG_FFMPEG_ENC_MP3 AND NOT CONFIG_FFMPEG_ENC_AAC AND NOT CONFIG_FFMPEG_BUILD_AVFILTER)
	message(FATAL_ERROR "ffmpeg_dec: no decoder, encoder, or filter selected (Kconfig FFMPEG_DEC_*/FFMPEG_ENC_*/FFMPEG_FILTER_*)")
endif()
set(_ff_dec_cfg "")
if(_ff_decoders)
	list(JOIN _ff_decoders "," _ff_dec_csv)
	list(APPEND _ff_dec_cfg --enable-decoder=${_ff_dec_csv})
endif()
if(_ff_parsers)
	list(JOIN _ff_parsers  "," _ff_par_csv)
	list(APPEND _ff_dec_cfg --enable-parser=${_ff_par_csv})
endif()
set(_ff_enc_cfg "")
if(_ff_encoders)
	list(JOIN _ff_encoders "," _ff_enc_csv)
	set(_ff_enc_cfg --enable-encoder=${_ff_enc_csv})
endif()

# --- 2b. Kconfig -> libavfilter audio filters (off unless a filter is chosen) ---
set(_ff_avfilter_cfg --disable-avfilter)
if(CONFIG_FFMPEG_BUILD_AVFILTER)
	set(_ff_filters "")
	if(CONFIG_FFMPEG_FILTER_AFFTDN)
		list(APPEND _ff_filters afftdn)
	endif()
	if(CONFIG_FFMPEG_FILTER_ALIMITER)
		list(APPEND _ff_filters alimiter)
	endif()
	list(JOIN _ff_filters "," _ff_filt_csv)
	# abuffer/abuffersink feed/drain a filter graph; aformat negotiates format.
	set(_ff_avfilter_cfg
		--enable-avfilter
		--enable-filter=abuffer,abuffersink,aformat,${_ff_filt_csv})
	message(STATUS "ffmpeg_dec: enabling avfilter, filters [${_ff_filt_csv}]")
endif()

# --- 3. Derive the cross toolchain + per-compiler cross flags ---
if(CONFIG_LLEXT_BUILD_PIC OR NOT CONFIG_COMP_FFMPEG_DEC STREQUAL "m")
	set(_ff_pic_cflag "-fPIC")
	set(_ff_pic_cfg "--enable-pic")
else()
	set(_ff_pic_cflag "-fno-pic -fno-pie")
	set(_ff_pic_cfg "--disable-pic")
endif()
# GCC 14 (Zephyr SDK) promotes these to errors; FFmpeg 7.x trips them.
set(_ff_extra_cflags "${_ff_pic_cflag} -mlongcalls -mtext-section-literals -Wno-error=incompatible-pointer-types -Wno-error=implicit-function-declaration")
if(NOT CONFIG_FFMPEG_DEC_COLD_SPLIT)
	set(_ff_extra_cflags "${_ff_extra_cflags} -ffunction-sections -fdata-sections -fvisibility=hidden")
endif()

# SOF decodes AAC-LC only. Tell the AAC decoder to skip the per-element SBR/PS
# storage (~437 KiB of a ~554 KiB ExtChannelElement); LC never exercises SBR,
# parametric stereo or AAC-Main prediction, so this keeps the element small
# enough for the DSP heap. See libavcodec/aacsbr_template.c.
if(CONFIG_FFMPEG_DEC_AAC)
	set(_ff_extra_cflags "${_ff_extra_cflags} -DSOF_AAC_LC_ONLY=1")
endif()

# FFmpeg's stock FlacEncodeContext embeds fixed arrays for 8 channels x 65535
# blocksize + 32 exact-Rice partition tables (~7.35 MiB). SOF's FLAC encoder
# runs at compression_level=1 (1152-sample blocksize, <=2 channels, estimated
# Rice params where only sums[0] is used); cap FlacEncodeContext in the
# out-of-tree build copy of flacenc.c so priv_data shrinks to ~60 KiB.
set(_ff_flacenc_prep "")
if(CONFIG_FFMPEG_ENC_FLAC)
	set(_ff_extra_cflags "${_ff_extra_cflags} -I${SOF_FFMPEG_SRC_DIR}/libavcodec")
	set(_ff_flacenc_prep
		COMMAND sh -c "sed -e 's/\\[FLAC_MAX_BLOCKSIZE\\]/[1152]/g' -e 's/\\[FLAC_MAX_BLOCKSIZE+11\\]/[1152+11]/g' -e 's/> FLAC_MAX_BLOCKSIZE/> 1152/g' -e 's/rc_sums\\[32\\]/rc_sums[1]/g' -e 's/subframes\\[FLAC_MAX_CHANNELS\\]/subframes[2]/g' -e 's/channels > FLAC_MAX_CHANNELS/channels > 2/g' <SOURCE_DIR>/libavcodec/flacenc.c > <BINARY_DIR>/libavcodec/flacenc.c")
endif()

# FFmpeg's Opus psychoacoustic pass runs 24 full-frame PVQ RDO searches
# per stereo frame (22 in celt_search_for_intensity + 2 in dual_stereo)
# in soft-float, exceeding 1x real-time on DSP targets. Keep the full-band
# mid/side stereo defaults initialized in ff_opus_psy_celt_frame_init().
set(_ff_opusenc_prep "")
if(CONFIG_FFMPEG_ENC_OPUS)
	set(_ff_extra_cflags "${_ff_extra_cflags} -I${SOF_FFMPEG_SRC_DIR}/libavcodec/opus")
	set(_ff_opusenc_prep
		COMMAND sh -c "mkdir -p <BINARY_DIR>/libavcodec/opus && sed -e 's/nb_channels < 2)/nb_channels <= 2)/g' <SOURCE_DIR>/libavcodec/opus/enc_psy.c > <BINARY_DIR>/libavcodec/opus/enc_psy.c")
endif()

if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
	# LLVM/xt-clang build. clang is a generic driver, so unlike the target-
	# specific GCC it needs the target/core/sysroot spelled out, it uses the
	# Zephyr-SDK GNU binutils for ar/as/nm/objcopy, and it cannot link the bare-
	# metal configure *test* executables itself (no default crt/linker script) --
	# so those are linked with the GNU gcc via --ld. We only ever build .a
	# archives (ar), so the linker choice affects configure tests only.
	# The GNU binutils cross-prefix normally comes from CMAKE_AR, but the Zephyr
	# LLVM toolchain (cmake/toolchain/llvm/target.cmake, BINTOOLS=llvm) sets
	# CMAKE_AR=llvm-ar and only names the SDK GNU tools through the ld it puts in
	# CMAKE_EXE_LINKER_FLAGS (--ld-path=.../xtensa-<core>_zephyr-elf-ld). Prefer
	# CMAKE_AR when it is already the SDK's xtensa ar (xt-clang), else recover the
	# SDK cross-prefix from that --ld-path. e.g. .../bin/xtensa-intel_ace30_ptl_zephyr-elf-ar:
	get_filename_component(_ff_ar_name "${CMAKE_AR}" NAME)
	if(_ff_ar_name MATCHES "^xtensa-.+_zephyr-elf-ar$")
		set(_ff_ar "${CMAKE_AR}")
	elseif(CMAKE_EXE_LINKER_FLAGS MATCHES "--ld-path=([^ ]+xtensa-[^ /]+_zephyr-elf)-ld")
		set(_ff_ar "${CMAKE_MATCH_1}-ar")
	else()
		message(FATAL_ERROR
			"ffmpeg_dec: cannot locate the Zephyr SDK xtensa binutils for the "
			"FFmpeg cross-build (CMAKE_AR='${CMAKE_AR}' is not an SDK ar and no "
			"--ld-path in CMAKE_EXE_LINKER_FLAGS). FFmpeg's configure needs the "
			"SDK sysroot/linker; clang alone has no bare-metal libc/crt.")
	endif()
	string(REGEX REPLACE "ar$" "" _ff_cross_prefix "${_ff_ar}")     # ...-elf-
	get_filename_component(_tc_dir  "${_ff_ar}" DIRECTORY)          # .../bin
	get_filename_component(_ff_gnuroot "${_tc_dir}" DIRECTORY)      # gnu root
	get_filename_component(_ff_triple  "${_ff_cross_prefix}" NAME)  # ...-elf-
	string(REGEX REPLACE "-$" "" _ff_triple "${_ff_triple}")        # triple
	set(_ff_sysroot "${_ff_gnuroot}/${_ff_triple}")
	# SDK toolchain core: triple minus the xtensa- prefix and _zephyr-elf suffix
	# (xtensa-intel_ace30_ptl_zephyr-elf -> intel_ace30_ptl).
	string(REGEX REPLACE "^xtensa-" "" _ff_core "${_ff_triple}")
	string(REGEX REPLACE "_zephyr-elf$" "" _ff_core "${_ff_core}")
	# clang's -mcpu is the upstream LLVM Xtensa core id, which for some Intel ADSP
	# cores differs from the SDK toolchain target (intel_ace30_ptl -> intel_ace30_adsp).
	# Mirror the mapping in cmake/toolchain/llvm/target.cmake (env override first,
	# then the few names that differ, else identity) so the FFmpeg objects target
	# the exact same core as the rest of the image.
	set(_ff_mcpu "$ENV{XTENSA_CORE_ID}")
	if(NOT _ff_mcpu)
		if(_ff_core STREQUAL "intel_ace30_ptl")
			set(_ff_mcpu "intel_ace30_adsp")
		elseif(_ff_core STREQUAL "intel_ace40")
			set(_ff_mcpu "intel_ace40_adsp")
		elseif(_ff_core STREQUAL "intel_ace15_mtpm")
			set(_ff_mcpu "intel_ace15_adsp")
		else()
			set(_ff_mcpu "${_ff_core}")
		endif()
	endif()
	set(_ff_cc "${CMAKE_C_COMPILER} --target=xtensa -mcpu=${_ff_mcpu} --sysroot=${_ff_sysroot}")
	# NOTE: FFmpeg is built soft-float for the scalar FPU -- see the _ff_cc_ff
	# definition at the end of this branch. (It is scoped to FFmpeg's own --cc and
	# must NOT reach the newlib libm build, so it is applied there, not here where
	# _ff_cc is shared with libm.)
	set(_ff_ld "${_ff_cross_prefix}gcc")
	# clang --sysroot does NOT add GCC's internal fixed-include directory, and
	# that is where <xtensa/config/core-isa.h> lives (the GNU driver adds it
	# implicitly). Without it __has_include(<xtensa/config/core-isa.h>) fails,
	# XCHAL_HAVE_HIFI*_VFPU stay undefined, and libavutil/xtensa/float_dsp_init.c
	# silently falls back to scalar C -- i.e. the HiFi5 .sx2x2 float SIMD is
	# dropped from the ace40 build. The header lives under xtensa/ in GCC's fixed-
	# include dir, but that dir ALSO holds GCC's own <stdatomic.h> -- and putting
	# the whole dir on the include path (any of -I/-idirafter/-isystem) makes
	# clang's hosted <stdatomic.h> #include_next into GCC's, whose atomic_* macros
	# expand to the GNU __atomic_* builtins on _Atomic(int)* pointers that clang
	# rejects ("address argument to atomic operation must be a pointer to a
	# trivially-copyable type" -- hit by libavcodec/threadprogress.h). So expose
	# ONLY the xtensa/ subtree via a private dir (symlink) and -I that: clang finds
	# <xtensa/config/core-isa.h> for the VFPU detection but keeps using its own
	# freestanding <stdatomic.h> (__c11_atomic_*). (core-isa.h includes nothing
	# outside xtensa/, so the single symlink is sufficient.)
	execute_process(
		COMMAND ${_ff_cross_prefix}gcc -print-file-name=include
		OUTPUT_VARIABLE _ff_gcc_inc OUTPUT_STRIP_TRAILING_WHITESPACE)
	if(_ff_gcc_inc AND IS_DIRECTORY "${_ff_gcc_inc}/xtensa/config")
		set(_ff_xinc "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-xtensa-inc")
		file(MAKE_DIRECTORY "${_ff_xinc}")
		file(REMOVE "${_ff_xinc}/xtensa")
		file(CREATE_LINK "${_ff_gcc_inc}/xtensa" "${_ff_xinc}/xtensa" SYMBOLIC)
		set(_ff_cc "${_ff_cc} -I${_ff_xinc}")
	endif()
	# The LLVM Xtensa backend cannot lower the SLP-vectorised v2i32 bswap that
	# FFmpeg byteswap code produces ("Cannot select: v2i32 = bswap"); disable
	# vectorisation to avoid it (and it buys nothing -- no packed float SIMD).
	set(_ff_extra_cflags "${_ff_extra_cflags} -fno-vectorize -fno-slp-vectorize")
	# A switch() compiles to a jump table whose base address is materialised with
	# an L32R against a literal pool. This Xtensa target has L32R-range/relocation
	# issues (see the zephyr auto-litpool revert), and a mis-relocated table base
	# sends the switch dispatch into garbage -- observed as a silent spin (no
	# exception breadcrumb) inside av_opt_set_defaults2's switch on option type.
	# Force branch-chain lowering (no jump-table base literal) instead.
	set(_ff_extra_cflags "${_ff_extra_cflags} -fno-jump-tables")
	# Scalar soft-float for FFmpeg. The ace30/40 core-isa reports XCHAL_HAVE_FP=1
	# (a single-precision scalar FP0 unit), so LLVM lowers plain-C float math to
	# hardware FP0 ops (mul.s, mov.s, ...). But the firmware is built CONFIG_FPU=n:
	# the scalar FP coprocessor is never enabled for any thread (SOF's own float
	# code uses the HiFi VECTOR VFPU, a separate always-available feature). An FP0
	# instruction therefore faults at runtime as EXCCAUSE 0 (illegal instruction)
	# the first time a libav* codec runs scalar float math (e.g. ff_mpadsp_init's
	# MP3 synthesis-window table setup). Integer codecs (FLAC) never emit one, which
	# is why they worked. Disabling the 'fp' target feature makes LLVM emit
	# soft-float libcalls (__mulsf3, __truncdfsf2, ...) -- correct on a CONFIG_FPU=n
	# image, and free for MP3 whose per-frame decode is fixed-point (float appears
	# only in one-time table init). The HiFi VFPU vector-float intrinsics use a
	# separate feature and are unaffected.
	#
	# This is applied to FFmpeg's own --cc (_ff_cc_ff) AND to the newlib libm build
	# (_ff_cc_libm, below). The float decoders (AAC/Opus) pull in libm's single-
	# precision functions (sinf/cosf/__rem_pio2f/...) which emit the same faulting
	# FP0 ops, so libm needs -fp off too -- see the _ff_cc_libm block for the fenv
	# shim that unblocks compiling libm with the feature disabled.
	set(_ff_cc_ff "${_ff_cc} -Xclang -target-feature -Xclang -fp")

	# newlib libm: scalar soft-float (-fp off) like FFmpeg. Its single-precision
	# functions (sinf/cosf/__rem_pio2f, reached by the AAC/Opus float MDCT/tx path)
	# otherwise emit scalar FP0 instructions (wfr/rfr/add.s) that fault EXCCAUSE 0 on
	# this CONFIG_FPU=n image -- exactly the class the FFmpeg -fp off above avoids.
	# The blocker to -fp off used to be <fenv.h>: machine/fenv.h selects fenv-fp.h
	# `#if XCHAL_HAVE_FP` (a core-isa.h macro, still 1 -- the core HAS an FP0 unit,
	# we simply never enable it), and fenv-fp.h's rur.fcr/rur.fsr inline asm needs the
	# 'fp' feature to name the FPU control regs, so fma/nearbyint/sqrt failed to build.
	# Shadow machine/fenv.h with a shim that unconditionally pulls the SDK's own no-op
	# soft-float variant (machine/fenv-softfloat.h): its feclearexcept/fe*round/
	# feholdexcept/... are stubs (no exception flags, round-to-nearest only) -- the
	# correct semantics for a soft-float image, and no FPU-control-reg access. This
	# also fixes the fenv wrapper in the DOUBLE nearbyint/rint (linked by AAC), which
	# with 'fp' on emitted rur.fcr/wur.fcr even though its arithmetic is soft-float.
	set(_ff_fenv_shim "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-fenv-soft")
	file(MAKE_DIRECTORY "${_ff_fenv_shim}/machine")
	file(WRITE "${_ff_fenv_shim}/machine/fenv.h"
"#ifndef _MACHINE_FENV_H
#define _MACHINE_FENV_H
#include <sys/cdefs.h>
_BEGIN_STD_C
typedef unsigned long fenv_t;
typedef unsigned long fexcept_t;
#define FE_DIVBYZERO 0x08
#define FE_INEXACT 0x01
#define FE_INVALID 0x10
#define FE_OVERFLOW 0x04
#define FE_UNDERFLOW 0x02
#define FE_ALL_EXCEPT (FE_DIVBYZERO|FE_INEXACT|FE_INVALID|FE_OVERFLOW|FE_UNDERFLOW)
#define FE_DOWNWARD 0x3
#define FE_TONEAREST 0x0
#define FE_TOWARDZERO 0x1
#define FE_UPWARD 0x2
#define _FE_EXCEPTION_FLAGS_OFFSET 7
#define _FE_EXCEPTION_FLAG_MASK (FE_ALL_EXCEPT << _FE_EXCEPTION_FLAGS_OFFSET)
#define _FE_EXCEPTION_ENABLE_OFFSET 2
#define _FE_EXCEPTION_ENABLE_MASK (FE_ALL_EXCEPT << _FE_EXCEPTION_ENABLE_OFFSET)
#define _FE_ROUND_MODE_OFFSET 0
#define _FE_ROUND_MODE_MASK (0x3 << _FE_ROUND_MODE_OFFSET)
#define _FE_FLOATING_ENV_MASK (_FE_EXCEPTION_FLAG_MASK|_FE_EXCEPTION_ENABLE_MASK|_FE_ROUND_MODE_MASK)
#if !defined(__declare_fenv_inline) && defined(__declare_extern_inline)
#define __declare_fenv_inline(type) __declare_extern_inline(type)
#endif
#ifdef __declare_fenv_inline
#include <machine/fenv-softfloat.h>
#endif
_END_STD_C
#endif
")
	set(_ff_cc_libm "${_ff_cc} -I${_ff_fenv_shim} -Xclang -target-feature -Xclang -fp")
else()
	# GCC (Zephyr SDK): target-specific driver, brings its own sysroot + crt.
	# e.g. .../bin/xtensa-intel_ace30_ptl_zephyr-elf-gcc -> prefix ...-elf-
	get_filename_component(_tc_dir  "${CMAKE_C_COMPILER}" DIRECTORY)
	get_filename_component(_tc_name "${CMAKE_C_COMPILER}" NAME)
	string(REGEX REPLACE "gcc$" "" _tc_prefix_name "${_tc_name}")
	set(_ff_cross_prefix "${_tc_dir}/${_tc_prefix_name}")
	set(_ff_cc "${CMAKE_C_COMPILER}")
	set(_ff_ld "${CMAKE_C_COMPILER}")
endif()
# FFmpeg's compile uses _ff_cc_ff and the newlib libm uses _ff_cc_libm (both the
# scalar soft-float variant on LLVM; libm additionally with the soft-float fenv
# shim); everything else uses plain _ff_cc. On the GCC branch they are identical.
if(NOT DEFINED _ff_cc_ff)
	set(_ff_cc_ff "${_ff_cc}")
endif()
if(NOT DEFINED _ff_cc_libm)
	set(_ff_cc_libm "${_ff_cc}")
endif()

# --- 3c. Build a private newlib math archive (vendored source, -mlongcalls) ---
# libavcodec/libavutil reference double libm (sin/cos/exp/log/pow/scalbn/...); the
# lossy decoders (AAC/Opus/Vorbis) actually call it. The base image uses
# CONFIG_MINIMAL_LIBC, which ships NO double libm, so the math must come from
# newlib.
#
# The SDK's PRE-BUILT newlib math cannot be linked as-is: the image is compiled
# -mlongcalls and linked --no-relax, but the SDK objects use direct call8 (there is
# no -mlongcalls multilib), so an out-of-range inter-object call (e.g. -> memset)
# is a link-time "dangerous relocation: call8: call target out of range". So we
# compile newlib's math FROM SOURCE with -mlongcalls -mtext-section-literals -- the
# compiler then emits callx8 (L32R+CALLX, unlimited range), which links cleanly
# under --no-relax. The sources are vendored under libm/ (newlib libm math/ +
# common/, the exact member set the SDK's libc.a selects -- see libm/README).
#
# Linked as an archive (FFMPEG_TARGET_LIBM, last on the link line) it pulls only
# the math objects a decoder actually calls; the whole set's external tail is
# compiler soft-float builtins (__adddf3/__muldf3/comparisons/conversions) + memset
# (already in the image) + __errno on the error paths (bridged to Zephyr's
# per-thread errno in ffmpeg_dec-builtin-libc.c).
set(_ff_libm_src "${CMAKE_CURRENT_LIST_DIR}/libm")
set(_ff_libm_dir "${CMAKE_CURRENT_BINARY_DIR}/newlib-libm")
set(FFMPEG_TARGET_LIBM "${_ff_libm_dir}/libnewlib_m.a"
    CACHE INTERNAL "newlib math compiled from source (-mlongcalls) for libav* double math")
# newlib_math_sources.cmake defines NEWLIB_MATH_SOURCES: the exact files to compile
# (relative to libm/). The 13 common/*.c it omits are only textually #included by
# their s_*.c wrappers -- compiling them standalone would multiply-define exp/log/
# pow/... (see libm/README).
include("${_ff_libm_src}/newlib_math_sources.cmake")
if(NOT NEWLIB_MATH_SOURCES)
	message(FATAL_ERROR
		"ffmpeg_dec: vendored newlib math manifest empty/missing "
		"('${_ff_libm_src}/newlib_math_sources.cmake').")
endif()
set(_ff_libm_abs "")
foreach(_s IN LISTS NEWLIB_MATH_SOURCES)
	list(APPEND _ff_libm_abs "${_ff_libm_src}/${_s}")
endforeach()
# Compile each source with the same core/sysroot as the rest of the image, soft-float
# (_ff_cc_libm = _ff_cc + soft-float fenv shim + -fp off) plus the same codegen guards
# (_ff_extra_cflags: -fno-vectorize/-fno-jump-tables/...) and -mlongcalls
# -mtext-section-literals for --no-relax linkability, then archive. -ffreestanding:
# this is bare-metal math, no hosted libc assumptions.
string(REPLACE ";" " " _ff_libm_srclist "${_ff_libm_abs}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/newlib-m-build.sh"
"#!/bin/sh
set -e
CC=\"${_ff_cc_libm}\"
OBJDIR=${_ff_libm_dir}/obj
mkdir -p \"\$OBJDIR\"
: > ${_ff_libm_dir}/objs.txt
for f in ${_ff_libm_srclist}; do
	o=\"\$OBJDIR/\$(basename \"\$f\").o\"
	\$CC ${_ff_extra_cflags} -mlongcalls -mtext-section-literals -O2 -ffreestanding \\
		-I${_ff_libm_src}/common -I${_ff_libm_src}/math -c \"\$f\" -o \"\$o\"
	echo \"\$o\" >> ${_ff_libm_dir}/objs.txt
done
rm -f ${FFMPEG_TARGET_LIBM}
${_ff_cross_prefix}ar rcs ${FFMPEG_TARGET_LIBM} \$(cat ${_ff_libm_dir}/objs.txt)
")
add_custom_command(
	OUTPUT "${FFMPEG_TARGET_LIBM}"
	COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/newlib-m-build.sh"
	DEPENDS ${_ff_libm_abs} "${_ff_libm_src}/newlib_math_sources.cmake"
	COMMENT "ffmpeg_dec: building newlib math archive (libnewlib_m.a, -mlongcalls)"
	VERBATIM)
add_custom_target(newlib_m DEPENDS "${FFMPEG_TARGET_LIBM}")

set(FFMPEG_INSTALL_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-install" CACHE INTERNAL "ffmpeg_dec libs")

# Hot/cold split: GCC emits av_cold (init/setup) functions into .text.unlikely.
# We rename that to SOF's .cold (post-install, below) so the LLEXT loader places
# it in DRAM. -mtext-section-literals interleaves each function's Xtensa L32R
# literals into its text section (as SOF does for LLEXT module code) so the
# renamed section carries its literals and L32R stays in range. We deliberately
# do NOT use -ffunction-sections: keeping one .text.unlikely per object lets a
# single objcopy --rename-section catch it, and lets .cold be placed by SOF's
# existing orphan .cold handling (a hand-written linker script that forces .cold
# ahead of .text overruns the SRAM budget and overlaps .rodata for big codecs).
if(CONFIG_FFMPEG_DEC_COLD_SPLIT)
	# -mlongcalls: cold code lives in DRAM (.cold, relocated by the loader) far
	# from the hot SRAM .text, so calls between them exceed call8 range; longcalls
	# emit an indirect L32R+CALLX with unlimited range. -mtext-section-literals
	# keeps each function's literals in its own text section so the rename carries
	# them. Coarse split: rename the whole FFmpeg .text (not just av_cold) into
	# .cold so essentially all of libav* executes from DRAM, freeing SRAM.
	set(_ff_extra_cflags "${_ff_extra_cflags} -mtext-section-literals -mlongcalls")
	set(_ff_objcopy "${_ff_cross_prefix}objcopy")
	set(_ff_cold_rename
		COMMAND ${_ff_objcopy} --rename-section .text=.cold
			${FFMPEG_INSTALL_DIR}/lib/libavcodec.a
		COMMAND ${_ff_objcopy} --rename-section .text=.cold
			${FFMPEG_INSTALL_DIR}/lib/libavutil.a
		COMMAND ${_ff_objcopy} --rename-section .text=.cold
			${FFMPEG_INSTALL_DIR}/lib/libswresample.a)
	if(CONFIG_FFMPEG_BUILD_AVFILTER)
		list(APPEND _ff_cold_rename
			COMMAND ${_ff_objcopy} --rename-section .text=.cold
				${FFMPEG_INSTALL_DIR}/lib/libavfilter.a)
	endif()
endif()

# --- 3b. MP3 encoder via libshine (fixed-point; FFmpeg has no native one) ---
set(_ff_cfg_env "PATH=${_tc_dir}:$ENV{PATH}")
set(_ff_shine_cfg "")
set(_ff_shine_dep "")
if(CONFIG_FFMPEG_ENC_MP3)
	set(SHINE_SRC "${sof_top_dir}/../modules/audio/shine")
	if(NOT EXISTS "${SHINE_SRC}/src/lib/layer3.h")
		message(FATAL_ERROR "ffmpeg_dec: libshine source not at '${SHINE_SRC}'; run 'west update'")
	endif()
	set(SHINE_INSTALL "${CMAKE_CURRENT_BINARY_DIR}/shine-install")
	file(MAKE_DIRECTORY "${SHINE_INSTALL}/lib/pkgconfig" "${SHINE_INSTALL}/include/shine")
	# pkg-config file for FFmpeg's require_pkg_config libshine.
	file(WRITE "${SHINE_INSTALL}/lib/pkgconfig/shine.pc"
"prefix=${SHINE_INSTALL}
libdir=\${prefix}/lib
includedir=\${prefix}/include
Name: shine
Description: Shine fixed-point MP3 encoder
Version: 3.1.1
Libs: -L\${libdir} -lshine ${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.o
Cflags: -I\${includedir}
")
	# FFmpeg's -lshine link *test* pulls newlib malloc -> Zephyr runtime syms
	# (z_errno_wrap, ...) that only exist at module load. Provide dummies so the
	# configure test links; --extra-ldflags only affects tests, not the .a build.
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.c"
"int z_errno_wrap(void){return 0;}
void *stdout;
int open(const char *p, int f, ...){return -1;}
void *sbrk(int i){return (void *)-1;}
")
	# libshine's lib needs no config.h; build the objects directly and archive
	# (its autotools CLI/shared link cannot work bare-metal).
	file(GLOB _shine_srcs CONFIGURE_DEPENDS
		"${SHINE_SRC}/src/lib/*.c"
		"${SHINE_SRC}/src/lib/*.h")
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/shine-build.sh"
"#!/bin/sh
set -e
export PATH=${_tc_dir}:\$PATH
CC=\"${_ff_cc}\"
mkdir -p ${CMAKE_CURRENT_BINARY_DIR}/shine-obj
for f in ${SHINE_SRC}/src/lib/*.c; do
	\$CC -O2 ${_ff_pic_cflag} -ffunction-sections -fdata-sections -fvisibility=hidden -mlongcalls -mtext-section-literals -DSHINE_HAVE_BSWAP_H \\
		-I${SHINE_SRC}/src/lib -c \"\$f\" \\
		-o ${CMAKE_CURRENT_BINARY_DIR}/shine-obj/\$(basename \"\$f\").o
done
${_ff_cross_prefix}ar rcs ${SHINE_INSTALL}/lib/libshine.a ${CMAKE_CURRENT_BINARY_DIR}/shine-obj/*.o
cp ${SHINE_SRC}/src/lib/layer3.h ${SHINE_INSTALL}/include/shine/layer3.h
\$CC ${_ff_pic_cflag} -c ${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.c \\
	-o ${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.o
")
	add_custom_command(
		OUTPUT "${SHINE_INSTALL}/lib/libshine.a"
		       "${SHINE_INSTALL}/include/shine/layer3.h"
		       "${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.o"
		COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/shine-build.sh"
		DEPENDS ${_shine_srcs}
			"${CMAKE_CURRENT_BINARY_DIR}/shine-build.sh"
			"${CMAKE_CURRENT_BINARY_DIR}/shine_cfgstub.c"
		VERBATIM)
	add_custom_target(shine_ext DEPENDS "${SHINE_INSTALL}/lib/libshine.a")

	set(_ff_cfg_env "PATH=${_tc_dir}:$ENV{PATH}" "PKG_CONFIG_PATH=${SHINE_INSTALL}/lib/pkgconfig")
	# NOTE: the cfgstub is scoped to libshine's OWN detection via shine.pc
	# Libs (as an object), NOT a global --extra-ldflags. A global stub makes
	# FFmpeg's generic check_func tests (posix_memalign/strerror_r/iconv)
	# link against sbrk and false-positive HAVE_*=1, emitting libc calls that
	# do not exist in the =y newlib env -> final firmware link fails. Scoping
	# keeps this build's FFmpeg config identical to the decoder builds.
	# --disable-iconv guards the one live check (iconv, probed after libshine).
	set(_ff_shine_cfg --enable-libshine --enable-encoder=libshine --pkg-config=pkg-config
		--disable-iconv
		# The precomputed shine init tables (shine_precomp.h) add ~52KB of
		# .rodata to libshine. FFmpeg's bare-metal -lshine configure *probe*
		# links against the default GNU linker script whose 'flash' region is
		# only 64KB, so the probe overflows ("region flash overflowed"). Grow
		# the probe's flash region via --defsym. This affects configure test
		# links ONLY (--disable-programs builds .a archives, no real link) and
		# provides no symbols, so unlike a global libc stub it cannot trigger
		# false-positive HAVE_* detection.
		"--extra-ldflags=-Wl,--defsym,__flash_size=0x400000")
	set(_ff_shine_dep shine_ext)
	message(STATUS "ffmpeg_dec: enabling MP3 encoder via libshine (${SHINE_SRC})")
endif()

# --- 3c. AAC encoder via vo-aacenc (fixed-point integer AAC-LC) ---
set(_ff_vo_aacenc_dep "")
if(CONFIG_FFMPEG_ENC_AAC)
	set(VO_AACENC_SRC "${sof_top_dir}/../modules/audio/vo-aacenc")
	if(NOT EXISTS "${VO_AACENC_SRC}/common/include/voAAC.h")
		message(FATAL_ERROR "ffmpeg_dec: vo-aacenc source not at '${VO_AACENC_SRC}'; run 'west update'")
	endif()
	set(VO_AACENC_INSTALL "${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-install")
	file(MAKE_DIRECTORY "${VO_AACENC_INSTALL}/lib" "${VO_AACENC_INSTALL}/include/vo-aacenc")

	set(_vo_aacenc_srcs
		"${VO_AACENC_SRC}/common/cmnMemory.c"
		"${VO_AACENC_SRC}/aacenc/basic_op/basicop2.c"
		"${VO_AACENC_SRC}/aacenc/basic_op/oper_32b.c"
		"${VO_AACENC_SRC}/aacenc/src/aac_rom.c"
		"${VO_AACENC_SRC}/aacenc/src/aacenc.c"
		"${VO_AACENC_SRC}/aacenc/src/aacenc_core.c"
		"${VO_AACENC_SRC}/aacenc/src/adj_thr.c"
		"${VO_AACENC_SRC}/aacenc/src/band_nrg.c"
		"${VO_AACENC_SRC}/aacenc/src/bit_cnt.c"
		"${VO_AACENC_SRC}/aacenc/src/bitbuffer.c"
		"${VO_AACENC_SRC}/aacenc/src/bitenc.c"
		"${VO_AACENC_SRC}/aacenc/src/block_switch.c"
		"${VO_AACENC_SRC}/aacenc/src/channel_map.c"
		"${VO_AACENC_SRC}/aacenc/src/dyn_bits.c"
		"${VO_AACENC_SRC}/aacenc/src/grp_data.c"
		"${VO_AACENC_SRC}/aacenc/src/interface.c"
		"${VO_AACENC_SRC}/aacenc/src/line_pe.c"
		"${VO_AACENC_SRC}/aacenc/src/memalign.c"
		"${VO_AACENC_SRC}/aacenc/src/ms_stereo.c"
		"${VO_AACENC_SRC}/aacenc/src/pre_echo_control.c"
		"${VO_AACENC_SRC}/aacenc/src/psy_configuration.c"
		"${VO_AACENC_SRC}/aacenc/src/psy_main.c"
		"${VO_AACENC_SRC}/aacenc/src/qc_main.c"
		"${VO_AACENC_SRC}/aacenc/src/quantize.c"
		"${VO_AACENC_SRC}/aacenc/src/sf_estim.c"
		"${VO_AACENC_SRC}/aacenc/src/spreading.c"
		"${VO_AACENC_SRC}/aacenc/src/stat_bits.c"
		"${VO_AACENC_SRC}/aacenc/src/tns.c"
		"${VO_AACENC_SRC}/aacenc/src/transform.c")
	file(GLOB _vo_aacenc_hdrs CONFIGURE_DEPENDS
		"${VO_AACENC_SRC}/aacenc/inc/*.h"
		"${VO_AACENC_SRC}/aacenc/basic_op/*.h"
		"${VO_AACENC_SRC}/common/include/*.h")
	string(REPLACE ";" " " _vo_aacenc_srclist "${_vo_aacenc_srcs}")

	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-build.sh"
"#!/bin/sh
set -e
export PATH=${_tc_dir}:\$PATH
CC=\"${_ff_cc}\"
mkdir -p ${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-obj
for f in ${_vo_aacenc_srclist}; do
	\$CC -O2 -DNDEBUG ${_ff_pic_cflag} -ffunction-sections -fdata-sections -fvisibility=hidden -mlongcalls -mtext-section-literals -D__unused= \\
		-I${VO_AACENC_SRC}/aacenc/inc \\
		-I${VO_AACENC_SRC}/aacenc/basic_op \\
		-I${VO_AACENC_SRC}/common/include \\
		-c \"\$f\" \\
		-o ${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-obj/\$(basename \"\$f\").o
done
${_ff_cross_prefix}ar rcs ${VO_AACENC_INSTALL}/lib/libvo-aacenc.a ${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-obj/*.o
cp ${VO_AACENC_SRC}/common/include/*.h ${VO_AACENC_INSTALL}/include/vo-aacenc/
")
	add_custom_command(
		OUTPUT "${VO_AACENC_INSTALL}/lib/libvo-aacenc.a"
		COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-build.sh"
		DEPENDS ${_vo_aacenc_srcs}
			${_vo_aacenc_hdrs}
			"${CMAKE_CURRENT_BINARY_DIR}/vo-aacenc-build.sh"
		VERBATIM)
	add_custom_target(vo_aacenc_ext DEPENDS "${VO_AACENC_INSTALL}/lib/libvo-aacenc.a")
	set(_ff_vo_aacenc_dep vo_aacenc_ext)
	message(STATUS "ffmpeg_dec: enabling AAC encoder via vo-aacenc (${VO_AACENC_SRC})")
endif()

# --- 4. Configure + make + install (out-of-tree; source must be clean) ---
set(FFMPEG_EXT_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-build" CACHE INTERNAL "ffmpeg_ext build dir")
set(FFMPEG_CC_FF "${_ff_cc_ff}" CACHE INTERNAL "ffmpeg C compiler command")
set(FFMPEG_EXTRA_CFLAGS "${_ff_extra_cflags}" CACHE INTERNAL "ffmpeg extra cflags")
set(FFMPEG_CROSS_PREFIX "${_ff_cross_prefix}" CACHE INTERNAL "ffmpeg cross prefix")

set(_ff_byproducts
	${FFMPEG_INSTALL_DIR}/lib/libavcodec.a
	${FFMPEG_INSTALL_DIR}/lib/libavcodec_noco.a
	${FFMPEG_INSTALL_DIR}/lib/libavutil.a
	${FFMPEG_INSTALL_DIR}/lib/libswresample.a)
set(_ff_noco_cmds
	COMMAND ${CMAKE_COMMAND} -E copy
		${FFMPEG_INSTALL_DIR}/lib/libavcodec.a
		${FFMPEG_INSTALL_DIR}/lib/libavcodec_noco.a
	COMMAND ${_ff_cross_prefix}ar d
		${FFMPEG_INSTALL_DIR}/lib/libavcodec_noco.a
		allcodecs.o parsers.o)
if(CONFIG_FFMPEG_BUILD_AVFILTER)
	list(APPEND _ff_byproducts
		${FFMPEG_INSTALL_DIR}/lib/libavfilter.a
		${FFMPEG_INSTALL_DIR}/lib/libavfilter_noco.a)
	list(APPEND _ff_noco_cmds
		COMMAND ${CMAKE_COMMAND} -E copy
			${FFMPEG_INSTALL_DIR}/lib/libavfilter.a
			${FFMPEG_INSTALL_DIR}/lib/libavfilter_noco.a
		COMMAND ${_ff_cross_prefix}ar d
			${FFMPEG_INSTALL_DIR}/lib/libavfilter_noco.a
			allfilters.o)
endif()

ExternalProject_Add(ffmpeg_ext
	DEPENDS ${_ff_shine_dep} ${_ff_vo_aacenc_dep}
	SOURCE_DIR      "${SOF_FFMPEG_SRC_DIR}"
	BINARY_DIR      "${FFMPEG_EXT_BUILD_DIR}"
	BUILD_IN_SOURCE 0
	CONFIGURE_COMMAND
		${CMAKE_COMMAND} -E env ${_ff_cfg_env}
		<SOURCE_DIR>/configure
			--prefix=${FFMPEG_INSTALL_DIR}
			--enable-cross-compile --target-os=none --arch=xtensa
			--cross-prefix=${_ff_cross_prefix} "--cc=${_ff_cc_ff}" "--ld=${_ff_ld}"
			# NOTE: do NOT pass --disable-asm. FFmpeg treats every per-arch
			# optimisation dir (incl. our C-intrinsic libavutil/xtensa/) as
			# "asm"; --disable-asm forces arch=c and drops them. There is no
			# Xtensa assembly, so leaving asm enabled is safe (HiFi kernels are
			# C intrinsics) and is required to build ff_float_dsp_init_xtensa.
			--disable-all --disable-everything --disable-autodetect
			--disable-programs --disable-doc --disable-network
			--disable-avformat --disable-avdevice ${_ff_avfilter_cfg}
			--disable-swscale
			--disable-pthreads --disable-w32threads --disable-os2threads
			--disable-runtime-cpudetect --disable-debug
			--enable-avcodec --enable-avutil --enable-swresample
			${_ff_dec_cfg}
			${_ff_enc_cfg}
			${_ff_shine_cfg}
			--enable-small ${_ff_pic_cfg} --enable-hardcoded-tables
			"--extra-cflags=${_ff_extra_cflags}"
		${_ff_flacenc_prep}
		${_ff_opusenc_prep}
	BUILD_COMMAND
		${CMAKE_COMMAND} -E env "PATH=${_tc_dir}:$ENV{PATH}" make -j 8
	INSTALL_COMMAND make install
		${_ff_cold_rename}
		${_ff_noco_cmds}
	BUILD_BYPRODUCTS
		${_ff_byproducts}
)

message(STATUS "ffmpeg_dec: cross-building FFmpeg decoders [${_ff_dec_csv}] from ${SOF_FFMPEG_SRC_DIR}")
