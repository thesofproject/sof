/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Pre-include header for cross-compiling Valve's unmodified Steam Audio v4.8.1
 * C++ core into a bare-metal SOF LLEXT module (-fno-exceptions -fno-rtti).
 */
#ifndef __STEAMAUDIO_PREINC_H__
#define __STEAMAUDIO_PREINC_H__

#include <cstdlib>
#include <cstring>
#include <cwchar>
#if defined(__has_include) && __has_include(<malloc.h>)
#include <malloc.h>
#endif

extern "C" {
void *sa_shim_malloc(size_t size);
void *sa_shim_calloc(size_t nmemb, size_t size);
void *sa_shim_realloc(void *ptr, size_t size);
void sa_shim_free(void *ptr);
int sa_shim_posix_memalign(void **memptr, size_t alignment, size_t size);
[[noreturn]] void steamaudio_panic(void);
}

namespace std {
using ::sa_shim_malloc;
using ::sa_shim_calloc;
using ::sa_shim_realloc;
using ::sa_shim_free;
}

#define malloc sa_shim_malloc
#define calloc sa_shim_calloc
#define realloc sa_shim_realloc
#define free sa_shim_free
#define posix_memalign sa_shim_posix_memalign

/* Valve's platform.h selects OS/CPU based on compiler macros.
 * For Phase 1 as-is Xtensa LLEXT build, map to IPL_OS_LINUX + IPL_CPU_ARMV7
 * backed by shim_inc/arm_neon.h so zero Valve source lines are modified.
 */
#if defined(__XTENSA__)
#ifndef __linux__
#define __linux__ 1
#endif
#ifndef __arm__
#define __arm__ 1
#endif
#endif

/* Pre-include standard C++ headers BEFORE defining `throw` so any legacy
 * `throw()` exception specifications inside libstdc++ headers are untouched.
 */
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

/* Under -fno-exceptions, redirect the handful of `throw Exception(...)` sites
 * in Valve's core (memory_allocator.cpp, pffft_fft.cpp, hrtf_map.cpp) to panic.
 */
#if !defined(__cpp_exceptions)
struct _sa_throw_trap {
	template <typename T>
	[[noreturn]] void operator=(const T &) const {
		steamaudio_panic();
		__builtin_unreachable();
	}
};
#define throw _sa_throw_trap() =
#endif

#endif /* __STEAMAUDIO_PREINC_H__ */
