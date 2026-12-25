/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Portable scalar fallback for <arm_neon.h> used in Phase 1 to compile
 * Valve's unmodified Steam Audio v4.8.1 C++ core (neon_float4.h and
 * array_math.cpp) on Xtensa DSPs without modifying Valve sources.
 * Replaced in Phase 2 by native Xtensa HiFi 4/5 intrinsics upstream in Valve.
 */
#ifndef __STEAMAUDIO_SCALAR_ARM_NEON_H__
#define __STEAMAUDIO_SCALAR_ARM_NEON_H__

#include <stdint.h>
#include <string.h>
#include <math.h>

typedef struct { float v[4]; } float32x4_t;
typedef struct { uint32_t v[4]; } uint32x4_t;
typedef struct { int32_t v[4]; } int32x4_t;
typedef struct { float32x4_t val[2]; } float32x4x2_t;

static inline uint32x4_t vreinterpretq_u32_f32(float32x4_t a)
{
	uint32x4_t r;
	memcpy(&r, &a, sizeof(r));
	return r;
}

static inline float32x4_t vreinterpretq_f32_u32(uint32x4_t a)
{
	float32x4_t r;
	memcpy(&r, &a, sizeof(r));
	return r;
}

static inline int32x4_t vreinterpretq_s32_f32(float32x4_t a)
{
	int32x4_t r;
	memcpy(&r, &a, sizeof(r));
	return r;
}

static inline float32x4_t vreinterpretq_f32_s32(int32x4_t a)
{
	float32x4_t r;
	memcpy(&r, &a, sizeof(r));
	return r;
}

static inline float32x4_t vaddq_f32(float32x4_t a, float32x4_t b)
{
	float32x4_t r = { { a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3] } };
	return r;
}

static inline float32x4_t vsubq_f32(float32x4_t a, float32x4_t b)
{
	float32x4_t r = { { a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2], a.v[3] - b.v[3] } };
	return r;
}

static inline float32x4_t vmulq_f32(float32x4_t a, float32x4_t b)
{
	float32x4_t r = { { a.v[0] * b.v[0], a.v[1] * b.v[1], a.v[2] * b.v[2], a.v[3] * b.v[3] } };
	return r;
}

static inline float32x4_t vrecpeq_f32(float32x4_t a)
{
	float32x4_t r = { {
		a.v[0] != 0.0f ? 1.0f / a.v[0] : 0.0f,
		a.v[1] != 0.0f ? 1.0f / a.v[1] : 0.0f,
		a.v[2] != 0.0f ? 1.0f / a.v[2] : 0.0f,
		a.v[3] != 0.0f ? 1.0f / a.v[3] : 0.0f
	} };
	return r;
}

static inline float32x4_t vrsqrteq_f32(float32x4_t a)
{
	float32x4_t r = { {
		a.v[0] > 0.0f ? 1.0f / sqrtf(a.v[0]) : 0.0f,
		a.v[1] > 0.0f ? 1.0f / sqrtf(a.v[1]) : 0.0f,
		a.v[2] > 0.0f ? 1.0f / sqrtf(a.v[2]) : 0.0f,
		a.v[3] > 0.0f ? 1.0f / sqrtf(a.v[3]) : 0.0f
	} };
	return r;
}

static inline float32x4_t vminq_f32(float32x4_t a, float32x4_t b)
{
	float32x4_t r = { {
		a.v[0] < b.v[0] ? a.v[0] : b.v[0],
		a.v[1] < b.v[1] ? a.v[1] : b.v[1],
		a.v[2] < b.v[2] ? a.v[2] : b.v[2],
		a.v[3] < b.v[3] ? a.v[3] : b.v[3]
	} };
	return r;
}

static inline float32x4_t vmaxq_f32(float32x4_t a, float32x4_t b)
{
	float32x4_t r = { {
		a.v[0] > b.v[0] ? a.v[0] : b.v[0],
		a.v[1] > b.v[1] ? a.v[1] : b.v[1],
		a.v[2] > b.v[2] ? a.v[2] : b.v[2],
		a.v[3] > b.v[3] ? a.v[3] : b.v[3]
	} };
	return r;
}

static inline uint32x4_t vandq_u32(uint32x4_t a, uint32x4_t b)
{
	uint32x4_t r = { { a.v[0] & b.v[0], a.v[1] & b.v[1], a.v[2] & b.v[2], a.v[3] & b.v[3] } };
	return r;
}

static inline int32x4_t vandq_s32(int32x4_t a, int32x4_t b)
{
	int32x4_t r = { { a.v[0] & b.v[0], a.v[1] & b.v[1], a.v[2] & b.v[2], a.v[3] & b.v[3] } };
	return r;
}

static inline uint32x4_t vorrq_u32(uint32x4_t a, uint32x4_t b)
{
	uint32x4_t r = { { a.v[0] | b.v[0], a.v[1] | b.v[1], a.v[2] | b.v[2], a.v[3] | b.v[3] } };
	return r;
}

static inline int32x4_t vorrq_s32(int32x4_t a, int32x4_t b)
{
	int32x4_t r = { { a.v[0] | b.v[0], a.v[1] | b.v[1], a.v[2] | b.v[2], a.v[3] | b.v[3] } };
	return r;
}

static inline uint32x4_t vbicq_u32(uint32x4_t a, uint32x4_t b)
{
	uint32x4_t r = { { a.v[0] & ~b.v[0], a.v[1] & ~b.v[1], a.v[2] & ~b.v[2], a.v[3] & ~b.v[3] } };
	return r;
}

static inline uint32x4_t veorq_u32(uint32x4_t a, uint32x4_t b)
{
	uint32x4_t r = { { a.v[0] ^ b.v[0], a.v[1] ^ b.v[1], a.v[2] ^ b.v[2], a.v[3] ^ b.v[3] } };
	return r;
}

static inline uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b)
{
	uint32x4_t r = { {
		a.v[0] > b.v[0] ? 0xffffffffU : 0U, a.v[1] > b.v[1] ? 0xffffffffU : 0U,
		a.v[2] > b.v[2] ? 0xffffffffU : 0U, a.v[3] > b.v[3] ? 0xffffffffU : 0U
	} };
	return r;
}

static inline uint32x4_t vcltq_f32(float32x4_t a, float32x4_t b)
{
	uint32x4_t r = { {
		a.v[0] < b.v[0] ? 0xffffffffU : 0U, a.v[1] < b.v[1] ? 0xffffffffU : 0U,
		a.v[2] < b.v[2] ? 0xffffffffU : 0U, a.v[3] < b.v[3] ? 0xffffffffU : 0U
	} };
	return r;
}

static inline uint32x4_t vcgeq_f32(float32x4_t a, float32x4_t b)
{
	uint32x4_t r = { {
		a.v[0] >= b.v[0] ? 0xffffffffU : 0U, a.v[1] >= b.v[1] ? 0xffffffffU : 0U,
		a.v[2] >= b.v[2] ? 0xffffffffU : 0U, a.v[3] >= b.v[3] ? 0xffffffffU : 0U
	} };
	return r;
}

static inline uint32x4_t vcleq_f32(float32x4_t a, float32x4_t b)
{
	uint32x4_t r = { {
		a.v[0] <= b.v[0] ? 0xffffffffU : 0U, a.v[1] <= b.v[1] ? 0xffffffffU : 0U,
		a.v[2] <= b.v[2] ? 0xffffffffU : 0U, a.v[3] <= b.v[3] ? 0xffffffffU : 0U
	} };
	return r;
}

static inline uint32x4_t vceqq_f32(float32x4_t a, float32x4_t b)
{
	uint32x4_t r = { {
		a.v[0] == b.v[0] ? 0xffffffffU : 0U, a.v[1] == b.v[1] ? 0xffffffffU : 0U,
		a.v[2] == b.v[2] ? 0xffffffffU : 0U, a.v[3] == b.v[3] ? 0xffffffffU : 0U
	} };
	return r;
}

static inline float32x4_t vld1q_f32(const float *p)
{
	float32x4_t r;
	memcpy(r.v, p, sizeof(r.v));
	return r;
}

static inline float32x4_t vld1q_dup_f32(const float *p)
{
	float32x4_t r = { { *p, *p, *p, *p } };
	return r;
}

static inline void vst1q_f32(float *p, float32x4_t x)
{
	memcpy(p, x.v, sizeof(x.v));
}

static inline float32x4_t vdupq_n_f32(float v)
{
	float32x4_t r = { { v, v, v, v } };
	return r;
}

static inline int32x4_t vdupq_n_s32(int32_t v)
{
	int32x4_t r = { { v, v, v, v } };
	return r;
}

static inline float vgetq_lane_f32(float32x4_t a, int lane)
{
	return a.v[lane & 3];
}

static inline float32x4x2_t vld2q_f32(const float *p)
{
	float32x4x2_t r;
	for (int i = 0; i < 4; ++i) {
		r.val[0].v[i] = p[2 * i];
		r.val[1].v[i] = p[2 * i + 1];
	}
	return r;
}

static inline void vst2q_f32(float *p, float32x4x2_t x)
{
	for (int i = 0; i < 4; ++i) {
		p[2 * i]     = x.val[0].v[i];
		p[2 * i + 1] = x.val[1].v[i];
	}
}

#ifdef __cplusplus
static inline float32x4_t operator+(float32x4_t a, float32x4_t b) { return vaddq_f32(a, b); }
static inline float32x4_t operator-(float32x4_t a, float32x4_t b) { return vsubq_f32(a, b); }
static inline float32x4_t operator*(float32x4_t a, float32x4_t b) { return vmulq_f32(a, b); }
static inline float32x4_t operator/(float32x4_t a, float32x4_t b) { return vmulq_f32(a, vrecpeq_f32(b)); }
#endif

#endif /* __STEAMAUDIO_SCALAR_ARM_NEON_H__ */
