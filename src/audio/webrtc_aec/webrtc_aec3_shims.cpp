/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#include <new>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <zephyr/kernel.h>
#include "absl/strings/string_view.h"
#include "rtc_base/experiments/field_trial_parser.h"

extern "C" {
void *rmalloc_align(uint32_t flags, size_t bytes, uint32_t alignment);
void *rmalloc(uint32_t flags, size_t bytes);
void rfree(void *ptr);
void *webrtc_cxx_malloc(size_t size);
void webrtc_cxx_free(void *ptr);
}

#define SOF_MEM_FLAG_USER (1 << 8)

#if defined(CONFIG_MINIMAL_LIBCPP)
/*
 * The Zephyr minimal C++ library, needed by other C++ modules such as MWW,
 * defines the global new and delete operators with malloc() from the small
 * libc arena. That arena is too small for AEC3, so the linker wraps these
 * symbols (see CMakeLists.txt) and every reference in the image resolves to
 * the versions below. They serve also the other C++ modules, so they use the
 * AEC3 arena only while it is open for the creating thread, and otherwise the
 * system heap, never the allocator of the AEC module. The names are the
 * Itanium C++ ABI manglings for a 32-bit size_t.
 */
static void *webrtc_aec3_new(std::size_t size)
{
    void *p = webrtc_cxx_malloc(size);

    if (!p)
        k_panic();
    return p;
}

extern "C" {
void *__wrap__Znwj(std::size_t size) { return webrtc_aec3_new(size); }
void *__wrap__Znaj(std::size_t size) { return webrtc_aec3_new(size); }
void *__wrap__ZnwjRKSt9nothrow_t(std::size_t size, const std::nothrow_t &)
{
    return webrtc_cxx_malloc(size);
}
void *__wrap__ZnajRKSt9nothrow_t(std::size_t size, const std::nothrow_t &)
{
    return webrtc_cxx_malloc(size);
}
void __wrap__ZdlPv(void *ptr) { webrtc_cxx_free(ptr); }
void __wrap__ZdaPv(void *ptr) { webrtc_cxx_free(ptr); }
void __wrap__ZdlPvj(void *ptr, std::size_t) { webrtc_cxx_free(ptr); }
void __wrap__ZdaPvj(void *ptr, std::size_t) { webrtc_cxx_free(ptr); }
}

/* Not defined by Zephyr, so no wrapping is needed for these */
void operator delete(void* ptr, const std::nothrow_t&) noexcept {
    webrtc_cxx_free(ptr);
}

void operator delete[](void* ptr, const std::nothrow_t&) noexcept {
    webrtc_cxx_free(ptr);
}
#else
void* operator new(std::size_t size) {
    void* p = webrtc_cxx_malloc(size);
    if (!p)
        k_panic();
    return p;
}

void* operator new[](std::size_t size) {
    void* p = webrtc_cxx_malloc(size);
    if (!p)
        k_panic();
    return p;
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return webrtc_cxx_malloc(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return webrtc_cxx_malloc(size);
}

void operator delete(void* ptr) noexcept {
    webrtc_cxx_free(ptr);
}

void operator delete[](void* ptr) noexcept {
    webrtc_cxx_free(ptr);
}

void operator delete(void* ptr, std::size_t size) noexcept {
    (void)size;
    webrtc_cxx_free(ptr);
}

void operator delete[](void* ptr, std::size_t size) noexcept {
    (void)size;
    webrtc_cxx_free(ptr);
}

void operator delete(void* ptr, const std::nothrow_t&) noexcept {
    webrtc_cxx_free(ptr);
}

void operator delete[](void* ptr, const std::nothrow_t&) noexcept {
    webrtc_cxx_free(ptr);
}
#endif /* CONFIG_MINIMAL_LIBCPP */

extern "C" {
void* __dso_handle = nullptr;
#if !defined(CONFIG_CPP)
/* With CONFIG_CPP the Zephyr C++ runtime provides these */
int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }
void __cxa_pure_virtual() { k_panic(); }
#endif
}

namespace std {
void __throw_bad_alloc() { k_panic(); }
void __throw_bad_array_new_length() { k_panic(); }
void __throw_length_error(char const*) { k_panic(); }
void __throw_logic_error(char const*) { k_panic(); }
void __throw_out_of_range(char const*) { k_panic(); }
void __throw_out_of_range_fmt(char const*, ...) { k_panic(); }
void __throw_bad_function_call() { k_panic(); }
template char* basic_string<char>::_M_create(basic_string<char>::size_type&, basic_string<char>::size_type);
template void basic_string<char>::reserve(basic_string<char>::size_type);
}

namespace webrtc {

void* GetRightAlign(const void* pointer, size_t alignment) {
    if (!pointer) return nullptr;
    uintptr_t start_pos = reinterpret_cast<uintptr_t>(pointer);
    return reinterpret_cast<void*>((start_pos + alignment - 1) & ~(alignment - 1));
}

void* AlignedMalloc(size_t size, size_t alignment) {
    if (size == 0) return nullptr;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    size_t total = size + alignment + sizeof(void*);
    void* orig = webrtc_cxx_malloc(total);
    if (!orig)
        k_panic();
    uintptr_t raw = reinterpret_cast<uintptr_t>(orig) + sizeof(void*);
    void* aligned = reinterpret_cast<void*>((raw + alignment - 1) & ~(alignment - 1));
    reinterpret_cast<void**>(aligned)[-1] = orig;
    return aligned;
}

void AlignedFree(void* mem_block) {
    if (!mem_block) return;
    void* orig = reinterpret_cast<void**>(mem_block)[-1];
    webrtc_cxx_free(orig);
}

namespace field_trial {
std::string FindFullName(absl::string_view name) {
    (void)name;
    return std::string();
}
bool IsEnabled(absl::string_view name) {
    (void)name;
    return false;
}
bool IsDisabled(absl::string_view name) {
    (void)name;
    return false;
}
void InitFieldTrialsFromString(const char* trials_string) { (void)trials_string; }
const char* GetFieldTrialString() { return ""; }
bool FieldTrialsStringIsValid(absl::string_view trials_string) { (void)trials_string; return true; }
std::string MergeFieldTrialsStrings(absl::string_view first, absl::string_view second) {
    (void)first; (void)second;
    return std::string();
}
} // namespace field_trial

FieldTrialParameterInterface::FieldTrialParameterInterface(absl::string_view key) {
    (void)key;
}
FieldTrialParameterInterface::~FieldTrialParameterInterface() = default;

void ParseFieldTrial(
    std::initializer_list<FieldTrialParameterInterface*> fields,
    absl::string_view trial_string) {
    (void)fields;
    (void)trial_string;
}

template <>
std::optional<double> ParseTypedParameter<double>(absl::string_view) { return std::nullopt; }
template <>
std::optional<int> ParseTypedParameter<int>(absl::string_view) { return std::nullopt; }

template class FieldTrialParameter<double>;
template class FieldTrialParameter<int>;

} // namespace webrtc
