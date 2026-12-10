/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2017 Intel Corporation. All rights reserved.
 *
 * Author: Amery Song <chao.song@intel.com>
 *	   Keyon Jie <yang.jie@linux.intel.com>
 */

/**
 * @file sof/math/fft.h
 * @brief Fast Fourier Transform (FFT) and Inverse FFT (IFFT) interfaces.
 * @ingroup dsp_math_api
 */

#ifndef __SOF_FFT_H__
#define __SOF_FFT_H__

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/format.h>
#include <sof/math/icomplex32.h>
#include <sof/common.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(__XCC__)
#include <xtensa/config/core-isa.h>
#if XCHAL_HAVE_HIFI3 || XCHAL_HAVE_HIFI4
#define FFT_HIFI3
#else
#define FFT_GENERIC
#endif
#elif SOF_USE_ARM_SIMD(MATH_FFT)
#define FFT_ARM
#elif SOF_USE_RISCV_SIMD(MATH_FFT)
#define FFT_RISCV
#else
#define FFT_GENERIC
#endif

#define FFT_SIZE_MIN		1
#define FFT_SIZE_MAX		1024
#define FFT_MULTI_COUNT_MAX	3

struct fft_plan {
	uint32_t size;	/* fft size */
	uint32_t len;	/* fft length in exponent of 2 */
	uint16_t *bit_reverse_idx;	/* pointer to bit reverse index array */
	struct icomplex32 *inb32;	/* pointer to input integer complex buffer */
	struct icomplex32 *outb32;	/* pointer to output integer complex buffer */
	struct icomplex16 *inb16;	/* pointer to input integer complex buffer */
	struct icomplex16 *outb16;	/* pointer to output integer complex buffer */
};

struct fft_multi_plan {
	struct fft_plan *fft_plan[FFT_MULTI_COUNT_MAX];
	struct icomplex32 *tmp_i32[FFT_MULTI_COUNT_MAX]; /* pointer to input buffer */
	struct icomplex32 *tmp_o32[FFT_MULTI_COUNT_MAX]; /* pointer to output buffer */
	struct icomplex32 *inb32;	/* pointer to input integer complex buffer */
	struct icomplex32 *outb32;	/* pointer to output integer complex buffer */
	uint16_t *bit_reverse_idx;
	uint32_t total_size;
	uint32_t fft_size;
	int num_ffts;
};

/**
 * @brief Allocate and initialize an FFT execution plan.
 * @param mod Processing module requesting the plan (for memory allocation).
 * @param inb Pointer to input buffer for complex data.
 * @param outb Pointer to output buffer for complex results.
 * @param size FFT transform size in number of complex bins.
 * @param bits Sample word length in bits (16 or 32).
 * @return Pointer to allocated struct fft_plan, or NULL on failure.
 */
struct fft_plan *mod_fft_plan_new(struct processing_module *mod, void *inb,
				  void *outb, uint32_t size, int bits);

/**
 * @brief Execute a 16-bit complex FFT or IFFT according to an initialized plan.
 * @param plan Pointer to the initialized 16-bit FFT plan.
 * @param ifft True for Inverse Fast Fourier Transform, false for forward FFT.
 */
void fft_execute_16(struct fft_plan *plan, bool ifft);

/**
 * @brief Execute a 32-bit complex FFT or IFFT according to an initialized plan.
 * @param plan Pointer to the initialized 32-bit FFT plan.
 * @param ifft True for Inverse Fast Fourier Transform, false for forward FFT.
 */
void fft_execute_32(struct fft_plan *plan, bool ifft);

/**
 * @brief Free an allocated FFT execution plan and its internal buffers.
 * @param mod Processing module that owns the plan.
 * @param plan Pointer to the FFT plan to free.
 */
void mod_fft_plan_free(struct processing_module *mod, struct fft_plan *plan);

/**
 * mod_fft_multi_plan_new() - Prepare FFT for 2^N size and some other FFT sizes
 * @param mod: Pointer to module
 * @param inb: Buffer to use for complex input data
 * @param outb: Buffer to use for complex output data
 * @param size: Size of FFT as number of bins
 * @param bits: World length of FFT. Currently only 32 is supported.
 * @return Pointer to allocated FFT plan
 *
 * This function does the preparations to calculate FFT. If the size is power of two
 * the operation is similar to mod_fft_plan_new(). Some other FFT sizes like 1536 is
 * supported by allocated multiple FFT plans and by wrapping all needed for similar
 * usage as power of two size FFT.
 */

struct fft_multi_plan *mod_fft_multi_plan_new(struct processing_module *mod, void *inb,
					      void *outb, uint32_t size, int bits);
/**
 * fft_multi_execute_32() - Calculate Fast Fourier Transform (FFT) for 2^size and other
 * @param plan: Pointer to FFT plan created with mod_fft_multi_plan_new()
 * @param ifft: Value 0 calculates FFT, value 1 calculates IFFT
 *
 * This function calculates the FFT with the buffers defined with mod_fft_multi_plan_new().
 */
void fft_multi_execute_32(struct fft_multi_plan *plan, bool ifft);

/**
 * mod_fft_multi_plan_free() - Free the FFT plan
 * @param mod: Pointer to module
 * @param plan: Pointe to FFT plan
 *
 * This function frees the allocations done internally by the function mod_fft_multi_plan_new().
 * The input and output buffers need to be freed separately.
 */
void mod_fft_multi_plan_free(struct processing_module *mod, struct fft_multi_plan *plan);

/**
 * dft3_32() - Discrete Fourier Transform (DFT) for size 3.
 * @param input: Pointer to complex values input array, Q1.31.
 * @param output: Pointer to complex values output array, Q1.31, scaled down by 1/3.
 *
 * This function is useful for calculating some non power of two FFTs. E.g. the
 * FFT for size 1536 is done with three 512 size FFTs and one 3 size DFT.
 */
void dft3_32(struct icomplex32 *input, struct icomplex32 *output);

#endif /* __SOF_FFT_H__ */
