/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 *
 * Minimal host-side shim for Xtensa HiFi5 intrinsics used by
 * src/audio/volume/volume_hifi5_with_peakvol.c (S24_4LE paths) so circular
 * buffer wraparound and boundary checks can be exercised in native_sim ztests.
 */

#ifndef __XTENSA_TIE_XT_HIFI5_H__
#define __XTENSA_TIE_XT_HIFI5_H__

#include <stdint.h>
#include <stdlib.h>

typedef struct {
	int32_t v[2];
} ae_int32x2;

typedef struct {
	ae_int32x2 lo;
	ae_int32x2 hi;
} ae_int32x4;

typedef int ae_valignx2;

static uintptr_t _xt5_cbegin0, _xt5_cend0;
static uintptr_t _xt5_cbegin1, _xt5_cend1;

#define AE_SETCBEGIN0(p)	(_xt5_cbegin0 = (uintptr_t)(p))
#define AE_SETCEND0(p)		(_xt5_cend0 = (uintptr_t)(p))
#define AE_SETCBEGIN1(p)	(_xt5_cbegin1 = (uintptr_t)(p))
#define AE_SETCEND1(p)		(_xt5_cend1 = (uintptr_t)(p))

static inline ae_valignx2 AE_ZALIGN128(void)
{
	return 0;
}

static inline ae_valignx2 AE_LA128_PP(const ae_int32x4 *p)
{
	(void)p;
	return 0;
}

#define AE_L32X2X2_XC(v0, v1, ptr, inc) do { \
	(v0) = (ptr)->lo; \
	(v1) = (ptr)->hi; \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt5_cend0) \
		_next = _xt5_cbegin0 + (_next - _xt5_cend0); \
	(ptr) = (ae_int32x4 *)_next; \
} while (0)

#define AE_L32X2X2_XC1(v0, v1, ptr, inc) do { \
	(v0) = (ptr)->lo; \
	(v1) = (ptr)->hi; \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt5_cend1) \
		_next = _xt5_cbegin1 + (_next - _xt5_cend1); \
	(ptr) = (ae_int32x4 *)_next; \
} while (0)

#define AE_S32X2X2_XC1(v0, v1, ptr, inc) do { \
	(ptr)->lo = (v0); \
	(ptr)->hi = (v1); \
	uintptr_t _next = (uintptr_t)(ptr) + (inc); \
	if (_next >= _xt5_cend1) \
		_next = _xt5_cbegin1 + (_next - _xt5_cend1); \
	(ptr) = (ae_int32x4 *)_next; \
} while (0)

#define AE_LA32X2X2_IP(v0, v1, align, ptr) do { \
	(void)(align); \
	(v0) = (ptr)->lo; \
	(v1) = (ptr)->hi; \
	(ptr)++; \
} while (0)

#define AE_SA32X2X2_IP(v0, v1, align, ptr) do { \
	(void)(align); \
	(ptr)->lo = (v0); \
	(ptr)->hi = (v1); \
	(ptr)++; \
} while (0)

#define AE_SA128POS_FP(align, ptr) do { \
	(void)(align); \
	(void)(ptr); \
} while (0)

static inline int32_t _xt5_sat32(int64_t x)
{
	if (x > INT32_MAX)
		return INT32_MAX;
	if (x < INT32_MIN)
		return INT32_MIN;
	return (int32_t)x;
}

static inline ae_int32x2 AE_MAXABS32S(ae_int32x2 a, ae_int32x2 b)
{
	ae_int32x2 r;

	for (int i = 0; i < 2; i++) {
		int64_t aa = a.v[i] < 0 ? -(int64_t)a.v[i] : (int64_t)a.v[i];
		int64_t bb = b.v[i] < 0 ? -(int64_t)b.v[i] : (int64_t)b.v[i];

		r.v[i] = _xt5_sat32(aa > bb ? aa : bb);
	}
	return r;
}

static inline ae_int32x2 AE_SLAI32(ae_int32x2 a, int shift)
{
	ae_int32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = (int32_t)((uint32_t)a.v[i] << shift);
	return r;
}

static inline ae_int32x2 AE_SLAI32S(ae_int32x2 a, int shift)
{
	ae_int32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = _xt5_sat32((int64_t)a.v[i] << shift);
	return r;
}

static inline ae_int32x2 AE_SRAI32(ae_int32x2 a, int shift)
{
	ae_int32x2 r;

	for (int i = 0; i < 2; i++)
		r.v[i] = a.v[i] >> shift;
	return r;
}

static inline ae_int32x2 _xt5_mulfp32x2rs(ae_int32x2 a, ae_int32x2 b)
{
	ae_int32x2 r;

	for (int i = 0; i < 2; i++) {
		int64_t p = (int64_t)a.v[i] * (int64_t)b.v[i];

		r.v[i] = _xt5_sat32((p + (1LL << 30)) >> 31);
	}
	return r;
}

#define AE_MULF2P32X4RS(o0, o1, a0, a1, b0, b1) do { \
	(o0) = _xt5_mulfp32x2rs((a0), (b0)); \
	(o1) = _xt5_mulfp32x2rs((a1), (b1)); \
} while (0)

#endif /* __XTENSA_TIE_XT_HIFI5_H__ */
