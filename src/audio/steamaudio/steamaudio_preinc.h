/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Pre-include header for cross-compiling Valve Steam Audio C++ DSP core
 * into a bare-metal SOF LLEXT module (-fno-exceptions -fno-rtti).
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

#ifndef __ZEPHYR__
#define __ZEPHYR__ 1
#endif

/* Redirect Valve's IPL_THROW() to SOF panic when built with -fno-exceptions. */
#define IPL_THROW(status) steamaudio_panic()

#endif /* __STEAMAUDIO_PREINC_H__ */
