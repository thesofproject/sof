/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Lightweight embedded logging override for Google Resonance Audio on SOF DSP.
 * Eliminates <iostream>, <sstream>, and abort() dependencies from libstdc++.
 */
#ifndef RESONANCE_AUDIO_PLATFORM_LOGGING_H_
#define RESONANCE_AUDIO_PLATFORM_LOGGING_H_

#include <utility>

#undef DCHECK
#undef DCHECK_EQ
#undef DCHECK_NE
#undef DCHECK_LE
#undef DCHECK_LT
#undef DCHECK_GE
#undef DCHECK_GT
#undef CHECK
#undef CHECK_EQ
#undef CHECK_NE
#undef CHECK_LE
#undef CHECK_LT
#undef CHECK_GE
#undef CHECK_GT
#undef CHECK_NOTNULL
#undef LOG

extern "C" void resonance_panic(void);

namespace vraudio_log_detail {

struct NullStream {
	template <typename T>
	NullStream& operator<<(const T&) {
		return *this;
	}
};

struct FatalStream {
	~FatalStream() {
		resonance_panic();
	}
	template <typename T>
	FatalStream& operator<<(const T&) {
		return *this;
	}
};

}  // namespace vraudio_log_detail

#define DCHECK(expr) \
	if (false && (expr)) {} else vraudio_log_detail::NullStream()
#define DCHECK_OP(val1, val2, op) DCHECK((val1) op (val2))

#define DCHECK_EQ(val1, val2) DCHECK_OP((val1), (val2), ==)
#define DCHECK_NE(val1, val2) DCHECK_OP((val1), (val2), !=)
#define DCHECK_LE(val1, val2) DCHECK_OP((val1), (val2), <=)
#define DCHECK_LT(val1, val2) DCHECK_OP((val1), (val2), <)
#define DCHECK_GE(val1, val2) DCHECK_OP((val1), (val2), >=)
#define DCHECK_GT(val1, val2) DCHECK_OP((val1), (val2), >)

#define CHECK(condition) \
	if (!(condition)) { resonance_panic(); } \
	vraudio_log_detail::NullStream()

#define CHECK_OP(val1, val2, op) CHECK((val1) op (val2))

#define CHECK_EQ(val1, val2) CHECK_OP((val1), (val2), ==)
#define CHECK_NE(val1, val2) CHECK_OP((val1), (val2), !=)
#define CHECK_LE(val1, val2) CHECK_OP((val1), (val2), <=)
#define CHECK_LT(val1, val2) CHECK_OP((val1), (val2), <)
#define CHECK_GE(val1, val2) CHECK_OP((val1), (val2), >=)
#define CHECK_GT(val1, val2) CHECK_OP((val1), (val2), >)

template <typename T>
inline T CheckNotNull(T&& t) {
	if (t == nullptr) {
		resonance_panic();
	}
	return std::forward<T>(t);
}
#define CHECK_NOTNULL(val) CheckNotNull(val)

#define LOG(severity) vraudio_log_detail::NullStream()

#endif  // RESONANCE_AUDIO_PLATFORM_LOGGING_H_
