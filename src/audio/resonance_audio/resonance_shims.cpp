/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal C++17 runtime shims for Google Resonance Audio on SOF DSP
 * (eliminates libstdc++.a unwinding/locale/iostream bloat).
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <typeinfo>
#include <unordered_map>

extern "C" {
void *res_shim_malloc(size_t size);
void res_shim_free(void *ptr);
void resonance_panic(void);
}

void *operator new(std::size_t size)
{
	void *p = res_shim_malloc(size);

	if (!p)
		resonance_panic();
	return p;
}

void *operator new[](std::size_t size)
{
	void *p = res_shim_malloc(size);

	if (!p)
		resonance_panic();
	return p;
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
	return res_shim_malloc(size);
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept
{
	return res_shim_malloc(size);
}

void operator delete(void *ptr) noexcept
{
	res_shim_free(ptr);
}

void operator delete[](void *ptr) noexcept
{
	res_shim_free(ptr);
}

void operator delete(void *ptr, std::size_t size) noexcept
{
	(void)size;
	res_shim_free(ptr);
}

void operator delete[](void *ptr, std::size_t size) noexcept
{
	(void)size;
	res_shim_free(ptr);
}

void operator delete(void *ptr, const std::nothrow_t &) noexcept
{
	res_shim_free(ptr);
}

void operator delete[](void *ptr, const std::nothrow_t &) noexcept
{
	res_shim_free(ptr);
}

#if __cpp_aligned_new
void *operator new(std::size_t size, std::align_val_t align)
{
	std::size_t a = static_cast<std::size_t>(align);

	if (a < sizeof(void *))
		a = sizeof(void *);

	void *orig = res_shim_malloc(size + a + sizeof(void *));

	if (!orig)
		resonance_panic();

	std::uintptr_t raw = reinterpret_cast<std::uintptr_t>(orig) + sizeof(void *);
	void *aligned = reinterpret_cast<void *>((raw + a - 1) & ~(a - 1));

	reinterpret_cast<void **>(aligned)[-1] = orig;
	return aligned;
}

void *operator new[](std::size_t size, std::align_val_t align)
{
	return ::operator new(size, align);
}

void operator delete(void *ptr, std::align_val_t) noexcept
{
	if (!ptr)
		return;
	res_shim_free(reinterpret_cast<void **>(ptr)[-1]);
}

void operator delete[](void *ptr, std::align_val_t align) noexcept
{
	::operator delete(ptr, align);
}

void operator delete(void *ptr, std::size_t, std::align_val_t align) noexcept
{
	::operator delete(ptr, align);
}

void operator delete[](void *ptr, std::size_t, std::align_val_t align) noexcept
{
	::operator delete(ptr, align);
}
#endif

extern "C" {
void *__dso_handle = nullptr;
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }
void __cxa_pure_virtual() { resonance_panic(); }
}

#if !defined(UNIT_TEST) && !defined(CONFIG_ZEPHYR_POSIX)
namespace std {
void __throw_bad_alloc() { resonance_panic(); }
void __throw_bad_array_new_length() { resonance_panic(); }
void __throw_length_error(char const *) { resonance_panic(); }
void __throw_logic_error(char const *) { resonance_panic(); }
void __throw_out_of_range(char const *) { resonance_panic(); }
void __throw_out_of_range_fmt(char const *, ...) { resonance_panic(); }
void __throw_bad_function_call() { resonance_panic(); }
void __throw_system_error(int) { resonance_panic(); }
template char *basic_string<char>::_M_create(basic_string<char>::size_type &,
					    basic_string<char>::size_type);
template void basic_string<char>::reserve(basic_string<char>::size_type);
template basic_string<char> &basic_string<char>::_M_replace(
	basic_string<char>::size_type, basic_string<char>::size_type,
	const char *, basic_string<char>::size_type);
template void basic_string<char>::_M_replace_cold(
	char *, basic_string<char>::size_type, const char *,
	basic_string<char>::size_type, basic_string<char>::size_type);
template void basic_string<char>::_M_mutate(
	basic_string<char>::size_type, basic_string<char>::size_type,
	const char *, basic_string<char>::size_type);
template void basic_string<char>::_M_assign(const basic_string<char> &);

bool _Sp_make_shared_tag::_S_eq(const type_info &) noexcept
{
	return false;
}

namespace __detail {

static const unsigned long kResPrimes[] = {
	2UL, 5UL, 11UL, 23UL, 47UL, 97UL, 199UL, 409UL, 823UL, 1741UL,
	3469UL, 6949UL, 14033UL, 28411UL, 57557UL, 116731UL, 236897UL
};

std::size_t _Prime_rehash_policy::_M_next_bkt(std::size_t n) const
{
	const std::size_t count = sizeof(kResPrimes) / sizeof(kResPrimes[0]);
	std::size_t res = kResPrimes[count - 1];

	for (std::size_t i = 0; i < count; ++i) {
		if (kResPrimes[i] >= n) {
			res = kResPrimes[i];
			break;
		}
	}
	_M_next_resize = static_cast<std::size_t>(
		static_cast<float>(res) * _M_max_load_factor);
	if (_M_next_resize == 0)
		_M_next_resize = res;
	return res;
}

std::pair<bool, std::size_t> _Prime_rehash_policy::_M_need_rehash(
	std::size_t n_bkt, std::size_t n_elt, std::size_t n_ins) const
{
	if (n_elt + n_ins > _M_next_resize) {
		float min_bkts = static_cast<float>(n_elt + n_ins) / _M_max_load_factor;
		std::size_t min_bkt_i = static_cast<std::size_t>(min_bkts) + 1U;

		if (min_bkt_i >= n_bkt)
			return { true, _M_next_bkt(min_bkt_i) };

		_M_next_resize = static_cast<std::size_t>(
			static_cast<float>(n_bkt) * _M_max_load_factor);
		return { false, 0 };
	}
	return { false, 0 };
}

} // namespace __detail
}
#endif
