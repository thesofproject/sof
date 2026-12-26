// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

/*
 * Compile generic reference implementations of FFT and exponential functions
 * under distinct symbol names so the active SIMD/DSP implementations can be
 * verified bit-for-bit side by side on every target architecture.
 */

#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <sof/math/exp_fcn.h>
#include <zephyr/llext/symbol.h>

#undef FFT_ARM
#undef FFT_RISCV
#undef FFT_HIFI3
#ifndef FFT_GENERIC
#define FFT_GENERIC
#endif

#undef SOFM_EXPONENTIAL_ARM
#undef SOFM_EXPONENTIAL_RISCV
#undef SOFM_EXPONENTIAL_HIFI3
#undef SOFM_EXPONENTIAL_HIFI4
#undef SOFM_EXPONENTIAL_HIFI5
#ifndef EXPONENTIAL_GENERIC
#define EXPONENTIAL_GENERIC 1
#endif

#undef EXPORT_SYMBOL
#define EXPORT_SYMBOL(sym)

#define twiddle_real_16 ref_twiddle_real_16
#define twiddle_imag_16 ref_twiddle_imag_16
#define twiddle_real_32 ref_twiddle_real_32
#define twiddle_imag_32 ref_twiddle_imag_32
#define fft_execute_16 ref_fft_execute_16
#define fft_execute_32 ref_fft_execute_32
#define dft3_32 ref_dft3_32
#define fft_multi_execute_32 ref_fft_multi_execute_32
#define sofm_exp_approx ref_sofm_exp_approx
#define sofm_exp_fixed ref_sofm_exp_fixed
#define sofm_db2lin_fixed ref_sofm_db2lin_fixed

#include "../../../../../src/math/fft/fft_16.c"
#include "../../../../../src/math/fft/fft_32.c"
#include "../../../../../src/math/fft/fft_multi_generic.c"
#include "../../../../../src/math/exp_fcn.c"
