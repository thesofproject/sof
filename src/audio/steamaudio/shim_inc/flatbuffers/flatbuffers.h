/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal FlatBuffers header stub for Valve Steam Audio DSP-only LLEXT build
 * (direct_effect.h transitively includes serialized_object.h for type decls only;
 * no FlatBuffers serialization code is compiled or called on the DSP).
 */
#ifndef FLATBUFFERS_FLATBUFFERS_H_
#define FLATBUFFERS_FLATBUFFERS_H_

#include <cstdint>
#include <cstddef>

namespace flatbuffers {

template <typename T>
struct Offset {
	uint32_t o;
	Offset() : o(0) {}
	explicit Offset(uint32_t _o) : o(_o) {}
};

class FlatBufferBuilder {
public:
	FlatBufferBuilder() = default;
	uint8_t *GetBufferPointer() const { return nullptr; }
	uint32_t GetSize() const { return 0; }
	template <typename T> void Finish(Offset<T>) {}
};

} /* namespace flatbuffers */

#endif /* FLATBUFFERS_FLATBUFFERS_H_ */
