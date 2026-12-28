/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 *
 * Minimal host-side shim for Xtensa HiFi4 intrinsics used by
 * src/audio/volume/volume_hifi4_with_peakvol.c (S24_4LE paths) so circular
 * buffer wraparound and boundary checks can be exercised in native_sim ztests.
 */

#ifndef __XTENSA_TIE_XT_HIFI4_H__
#define __XTENSA_TIE_XT_HIFI4_H__

#include <stdint.h>
#include <stdlib.h>

typedef struct {
	int32_t v[2];
} ae_f32x2;

typedef int ae_valign;

static uintptr_t _xt_cbegin0, _xt_cend0;
static uintptr_t _xt_cbegin1, _xt_cend1;

#define AE_SETCBEGIN0(p)	(_xt_cbegin0 = (uintptr_t)(p))
#define AE_SETCEND0(p)		(_xt_cend0 = (uintptr_t)(p))
#define AE_SETCBEGIN1(p)	(_xt_cbegin1 = (uintptr_t)(p))
#define AE_SETCEND1(p)		(_xt_cend1 = (uintptr_t)(p))

static inline ae_valign AE_ZALIGN64(void)
{
	return 0;
}

static inline ae_valign AE_LA64_PP(const ae_f32x2 *p)
{
	(void)p;
	return 0;
}

#define AE_L32X2_XC(val, ptr, inc) do { \
	(val) = *(ptr); \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt_cend0) \
		_next = _xt_cbegin0 + (_next - _xt_cend0); \
	(ptr) = (ae_f32x2 *)_next; \
} while (0)

#define AE_L32X2_XC1(val, ptr, inc) do { \
	(val) = *(ptr); \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt_cend1) \
		_next = _xt_cbegin1 + (_next - _xt_cend1); \
	(ptr) = (ae_f32x2 *)_next; \
} while (0)

#define AE_S32X2_XC1(val, ptr, inc) do { \
	*(ptr) = (val); \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt_cend1) \
		_next = _xt_cbegin1 + (_next - _xt_cend1); \
	(ptr) = (ae_f32x2 *)_next; \
} while (0)

#define AE_LA32X2_IP(val, align, ptr) do { \
	(void)(align); \
	(val) = *(ptr); \
	(ptr)++; \
} while (0)

#define AE_SA32X2_IP(val, align, ptr) do { \
	(void)(align); \
	*(ptr) = (val); \
	(ptr)++; \
} while (0)

#define AE_SA64POS_FP(align, ptr) do { \
	(void)(align); \
	(void)(ptr); \
} while (0)

static inline int32_t _xt_sat32(int64_t x)
{
	if (x > INT32_MAX)
		return INT32_MAX;
	if (x < INT32_MIN)
		return INT32_MIN;
	return (int32_t)x;
}

static inline ae_f32x2 AE_MAXABS32S(ae_f32x2 a, ae_f32x2 b)
{
	ae_f32x2 r;

	for (int i = 0; i < 2; i++) {
		int64_t aa = a.v[i] < 0 ? -(int64_t)a.v[i] : (int64_t)a.v[i];
		int64_t bb = b.v[i] < 0 ? -(int64_t)b.v[i] : (int64_t)b.v[i];

		r.v[i] = _xt_sat32(aa > bb ? aa : bb);
	}
	return r;
}

static inline ae_f32x2 AE_SLAI32(ae_f32x2 a, int shift)
{
	ae_f32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = (int32_t)((uint32_t)a.v[i] << shift);
	return r;
}

static inline ae_f32x2 AE_SLAI32S(ae_f32x2 a, int shift)
{
	ae_f32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = _xt_sat32((int64_t)a.v[i] << shift);
	return r;
}

static inline ae_f32x2 AE_SRAI32(ae_f32x2 a, int shift)
{
	ae_f32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = a.v[i] >> shift;
	return r;
}

static inline ae_f32x2 AE_MULFP32X2RS(ae_f32x2 a, ae_f32x2 b)
{
	ae_f32x2 r;

	for (int i = 0; i < 2; i++) {
		int64_t p = (int64_t)a.v[i] * (int64_t)b.v[i];

		r.v[i] = _xt_sat32((p + (1LL << 30)) >> 31);
	}
	return r;
}

#endif /* __XTENSA_TIE_XT_HIFI4_H__ */
