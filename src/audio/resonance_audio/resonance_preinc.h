/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __RESONANCE_PREINC_H__
#define __RESONANCE_PREINC_H__

#include <cstdlib>
#include <cstring>
#include <cwchar>
#if defined(__has_include) && __has_include(<malloc.h>)
#include <malloc.h>
#endif

extern "C" {
void *res_shim_malloc(size_t size);
void *res_shim_calloc(size_t nmemb, size_t size);
void *res_shim_realloc(void *ptr, size_t size);
void res_shim_free(void *ptr);
}

namespace std {
using ::res_shim_malloc;
using ::res_shim_calloc;
using ::res_shim_realloc;
using ::res_shim_free;
}

#define malloc res_shim_malloc
#define calloc res_shim_calloc
#define realloc res_shim_realloc
#define free res_shim_free

#endif /* __RESONANCE_PREINC_H__ */
