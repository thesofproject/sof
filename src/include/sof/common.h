/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2019 Intel Corporation. All rights reserved.
 *
 * Author: Tomasz Lauda <tomasz.lauda@linux.intel.com>
 *         Janusz Jankowski <janusz.jankowski@linux.intel.com>
 */

#ifndef __SOF_COMMON_H__
#define __SOF_COMMON_H__

#if !defined(LINKER)

/* callers must check/use the return value */
#define __must_check __attribute__((warn_unused_result))

#include <zephyr/sys/util.h>

/* This most basic ALIGN() must be used in header files that are
 * included in both C and assembly code. memory.h files require this
 * exact spelling matching the linker function because memory.h values
 * are _also_ copied unprocessed to the .x[.in] linker script
 */
#define ALIGN(val, align) (((val) + (align) - 1) & ~((align) - 1))

#if !defined(__ASSEMBLER__)

#include <zephyr/toolchain/common.h>
#include <sof/compiler_attributes.h>
#include <stddef.h>

/* use same syntax as Linux for simplicity */
#define container_of(ptr, type, member) \
	({const __typeof__(((type *)0)->member)*__memberptr = (ptr); \
	(type *)((char *)__memberptr - offsetof(type, member)); })
/*
 * typeof() doesn't preserve __attribute__((address_space(x))) sparse
 * annotations, so if an object belongs to such an address space, using the
 * original form of container_of() will lose that annotation, which then will
 * lead to sparse "different address spaces" warnings. We need to explicitly
 * re-inforce the address space onto the new pointer.
 */
#define attr_container_of(ptr, type, member, attr) \
	({const __typeof__(((type *)0)->member) attr *__memberptr = (ptr); \
	(type *)((char attr *)__memberptr - offsetof(type, member)); })

#define ffs(i) __builtin_ffs(i)
#define ffsl(i) __builtin_ffsl(i)
#define ffsll(i) __builtin_ffsll(i)

#define clz(i) __builtin_clz(i)
#define clzl(i) __builtin_clzl(i)
#define clzll(i) __builtin_clzll(i)

#define popcount(x) __builtin_popcount(x)

#define SOF_CONFIG_HIFI(level, component) (CONFIG_ ## component ## _HIFI_ ## level)

/* True if:
 *  (1) EITHER this particular level was manually forced in Kconfig,
 *  (2) OR:  - this component defaulted to "MAX"
 *           - AND this level is the max available in the XC HAL.
 */
#define SOF_USE_HIFI(level, component) (SOF_CONFIG_HIFI(level, component) || \
	(SOF_CONFIG_HIFI(MAX, component) && level == SOF_MAX_XCHAL_HIFI))

/* True if:
 *  (1) EITHER this particular level was manually forced in Kconfig,
 *  (2) OR:  - this component defaulted to "MAX"
 *           - AND this level is less or equal to max available in the XC HAL.
 *
 * Use e.g. for highest optimization level source file, e.g. SOF_USE_MIN_HIFI(4, component)
 * for HiFi4 code version that can be built with HiFi4 or HiFi5 tool chain.
 */
#define SOF_USE_MIN_HIFI(minlevel, component) (SOF_CONFIG_HIFI(minlevel, component) || \
	(SOF_CONFIG_HIFI(MAX, component) && minlevel <= SOF_MAX_XCHAL_HIFI))

#define SOF_CONFIG_ARM_SIMD(component) (CONFIG_ ## component ## _ARM_SIMD)
#define SOF_USE_ARM_SIMD(component) (IS_ENABLED(CONFIG_ ## component ## _ARM_SIMD))
#define SOF_CONFIG_ARM_FPU(component) (CONFIG_ ## component ## _ARM_FPU)
#define SOF_USE_ARM_FPU(component) (IS_ENABLED(CONFIG_ ## component ## _ARM_FPU))

#define SOF_CONFIG_RISCV_SIMD(component) (CONFIG_ ## component ## _RISCV_SIMD)
#define SOF_USE_RISCV_SIMD(component) (IS_ENABLED(CONFIG_ ## component ## _RISCV_SIMD))

#ifndef __XCC__ // Cadence toolchains: either xt-xcc or xt-clang.
#  define SOF_MAX_XCHAL_HIFI NONE
#else
#  include <xtensa/config/core-isa.h>
// Maybe we could make this fully generic (and less readable!) using
// IS_ENABLED() above.
#  if XCHAL_HAVE_HIFI5
#    define SOF_MAX_XCHAL_HIFI 5
#    define SOF_FRAME_BYTE_ALIGN	16
#  elif XCHAL_HAVE_HIFI4
#    define SOF_MAX_XCHAL_HIFI 4
#    define SOF_FRAME_BYTE_ALIGN	8
#  elif XCHAL_HAVE_HIFI3
#    define SOF_MAX_XCHAL_HIFI 3
#    define SOF_FRAME_BYTE_ALIGN	8
#  else
#    define SOF_MAX_XCHAL_HIFI NONE
#  endif
#endif

/* Keep this last after all platform specific align defaults */
#ifndef SOF_FRAME_BYTE_ALIGN
#  define SOF_FRAME_BYTE_ALIGN	4
#endif

/* Default frame-count alignment is 1 */
#define SOF_FRAME_COUNT_ALIGN	1

#ifndef __GLIBC_USE
#define __GLIBC_USE(x) 0
#endif

#if defined(__XCC__) || defined(__CHECKER__)
/* XCC does not currently check alignment for packed data so no need for any
 * compiler hints.
 */
#define ASSUME_ALIGNED(x, a)	x
#else
/* GCC 9.x has checks for pointer alignment within packed structures when
 * cast from one type to another. This macro should only be used after checking
 * alignment. This compiler builtin may not be available on all compilers so
 * this macro can be defined as NULL if needed.
 */
#define ASSUME_ALIGNED(x, a) ((__typeof__(x))__builtin_assume_aligned((x), a))
#endif /* __XCC__ */

#endif /* __ASSEMBLER__ */
#endif /* !LINKER */
#endif /* __SOF_COMMON_H__ */
