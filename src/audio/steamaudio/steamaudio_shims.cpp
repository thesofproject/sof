/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal C++17 runtime shims for Valve Steam Audio on SOF DSP
 * (eliminates libstdc++.a unwinding/locale/iostream bloat).
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <typeinfo>
#include <unordered_map>

extern "C" {
void *sa_shim_malloc(size_t size);
void sa_shim_free(void *ptr);
int sa_shim_posix_memalign(void **memptr, size_t alignment, size_t size);
[[noreturn]] void steamaudio_panic(void);
}

void *operator new(std::size_t size)
{
	void *p = sa_shim_malloc(size);

	if (!p)
		steamaudio_panic();
	return p;
}

void *operator new[](std::size_t size)
{
	void *p = sa_shim_malloc(size);

	if (!p)
		steamaudio_panic();
	return p;
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
	return sa_shim_malloc(size);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept
{
	return sa_shim_malloc(size);
}

void operator delete(void *ptr) noexcept { sa_shim_free(ptr); }
void operator delete[](void *ptr) noexcept { sa_shim_free(ptr); }
void operator delete(void *ptr, std::size_t) noexcept { sa_shim_free(ptr); }
void operator delete[](void *ptr, std::size_t) noexcept { sa_shim_free(ptr); }
void operator delete(void *ptr, const std::nothrow_t &) noexcept { sa_shim_free(ptr); }
void operator delete[](void *ptr, const std::nothrow_t &) noexcept { sa_shim_free(ptr); }

#if __cpp_aligned_new
void *operator new(std::size_t size, std::align_val_t align)
{
	void *p = nullptr;

	if (sa_shim_posix_memalign(&p, static_cast<size_t>(align), size) != 0 || !p)
		steamaudio_panic();
	return p;
}

void *operator new[](std::size_t size, std::align_val_t align)
{
	return ::operator new(size, align);
}

void operator delete(void *ptr, std::align_val_t) noexcept { sa_shim_free(ptr); }
void operator delete[](void *ptr, std::align_val_t) noexcept { sa_shim_free(ptr); }
void operator delete(void *ptr, std::size_t, std::align_val_t) noexcept { sa_shim_free(ptr); }
void operator delete[](void *ptr, std::size_t, std::align_val_t) noexcept { sa_shim_free(ptr); }
#endif

extern "C" {
void *__dso_handle = nullptr;
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }
void __cxa_pure_virtual() { steamaudio_panic(); }
}

#if !defined(UNIT_TEST) && !defined(CONFIG_ZEPHYR_POSIX)
namespace std {
void __throw_bad_alloc() { steamaudio_panic(); }
void __throw_bad_array_new_length() { steamaudio_panic(); }
void __throw_length_error(char const *) { steamaudio_panic(); }
void __throw_logic_error(char const *) { steamaudio_panic(); }
void __throw_out_of_range(char const *) { steamaudio_panic(); }
void __throw_out_of_range_fmt(char const *, ...) { steamaudio_panic(); }
void __throw_bad_function_call() { steamaudio_panic(); }
void __throw_system_error(int) { steamaudio_panic(); }

bool _Sp_make_shared_tag::_S_eq(const type_info &) noexcept
{
	return false;
}

void random_device::_M_init(const string &) {}
void random_device::_M_fini() {}
random_device::result_type random_device::_M_getval()
{
	static unsigned int s = 0x51ea4d01U;
	s = s * 1664525U + 1013904223U;
	return s;
}
}
#endif
