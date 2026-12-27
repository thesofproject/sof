/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2016 Intel Corporation. All rights reserved.
 *
 * Author: Seppo Ingalsuo <seppo.ingalsuo@linux.intel.com>
 *         Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *         Keyon Jie <yang.jie@linux.intel.com>
 */

/**
 * @file sof/math/numbers.h
 * @brief Fixed-point arithmetic, saturation, rounding, and number format conversions.
 * @ingroup dsp_math_api
 */

#ifndef __SOF_MATH_NUMBERS_H__
#define __SOF_MATH_NUMBERS_H__

#include <stdint.h>

#ifndef __ZEPHYR__
/* Unsafe and portable macros for consistency with Zephyr.
 * See SEI CERT-C PRE31-C
 */
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) < (b) ? (b) : (a))
#endif

#ifndef ROUND_DOWN
#define ROUND_DOWN(size, alignment) ({			\
	__typeof__(size) __size = (size);			\
	__typeof__(alignment) __alignment = (alignment);	\
	__size - (__size % __alignment);		\
})
#endif

#ifndef ROUND_UP
#define ROUND_UP(size, alignment) ({			\
	__typeof__(size) __size = (size);			\
	__typeof__(alignment) __alignment = (alignment);	\
	((__size + __alignment - 1) / __alignment) * __alignment;	\
})
#endif
#endif /* ! __ZEPHYR__ */

#define ABS(a) ({		\
	__typeof__(a) __a = (a);	\
	__a < 0 ? -__a : __a;	\
})
#define SGN(a) ({		\
	__typeof__(a) __a = (a);	\
	__a < 0 ? -1 :		\
	__a > 0 ? 1 : 0;	\
})

/* Zephyr added gcd() in 2025/Nov to sys/util.h */
#ifndef gcd
#define USE_SOF_GCD 1
/**
 * \brief Calculate the greatest common divisor of two integers
 *
 * If one of the arguments is zero, the other one is returned as such, so
 * gcd(0, 0) returns 0. Otherwise the signs of the arguments are ignored and
 * the result is positive. INT_MIN is not supported when both arguments are
 * nonzero, because its negation overflows.
 *
 * \param[in]	a	first value
 * \param[in]	b	second value
 * \return greatest common divisor of a and b
 */
int gcd(int a, int b);
#endif

/* This is a divide function that returns ceil of the quotient.
 * E.g. ceil_divide(9, 3) returns 3, ceil_divide(10, 3) returns 4.
 */
static inline int ceil_divide(int a, int b)
{
	int c;

	c = a / b;

	/* First, we check whether the signs of the params are different.
	 * If they are, we already know the result is going to be negative and
	 * therefore, is going to be already rounded up (truncated).
	 *
	 * If the signs are the same, we check if there was any remainder in
	 * the division by multiplying the number back.
	 */
	if (!((a ^ b) & (1U << ((sizeof(int) * 8) - 1))) && c * b != a)
		c++;

	return c;
}

/**
 * \brief Cross product function
 *
 * Calculate cross product for vectors AB(a, b, c) and AC(d, e, f), where A, B, and C
 * are points of a triangle in 3D space. Cross product is used in computational
 * geometry. Cross product AB x AC is (b * f - c * e, c * d - a * f, a * e - b * d)
 *
 * \param[out]	px	x-axis component of cross product vector
 * \param[out]	py	y-axis component of cross product vector
 * \param[out]	pz	z-axis component of cross product vector
 * \param[in]	a	x-axis component of vector AB
 * \param[in]	b	y-axis component of vector AB
 * \param[in]	c	z-axis component of vector AB
 * \param[in]	d	x-axis component of vector AC
 * \param[in]	e	y-axis component of vector AC
 * \param[in]	f	z-axis component of vector AC
 */
static inline void cross_product_s16(int32_t *px, int32_t *py, int32_t *pz,
				     int16_t a, int16_t b, int16_t c,
				     int16_t d, int16_t e, int16_t f)
{
	*px = (int32_t)b * f - (int32_t)c * e;
	*py = (int32_t)c * d - (int32_t)a * f;
	*pz = (int32_t)a * e - (int32_t)b * d;
}

/**
 * \brief Find the indices of the values equal to n in a vector
 *
 * The indices are stored to idx[] in ascending order. The search stops when
 * max_results matches have been found. With max_results set to 1 only the
 * first match is returned, and idx can point to a single variable.
 *
 * \param[out]	idx		indices of the matching values, with room for
 *				max_results entries, or for vec_length entries
 *				if max_results is zero or negative
 * \param[in]	vec		vector to search from
 * \param[in]	n		value to search for
 * \param[in]	vec_length	number of values in vec, from 0 to INT16_MAX + 1
 * \param[in]	max_results	maximum number of matches to return, zero or
 *				negative to return all matches
 * \return number of matches stored to idx
 */
int find_equal_int16(int16_t idx[], const int16_t vec[], int n, int vec_length,
		     int max_results);

/**
 * \brief Find the smallest value in a vector
 *
 * \param[in]	vec		vector of values
 * \param[in]	vec_length	number of values in vec, at least one
 * \return smallest value in vec
 */
int16_t find_min_int16(const int16_t vec[], int vec_length);

/**
 * \brief Find the largest absolute value in a vector
 *
 * \note The value INT32_MIN is not supported in vec, its negation overflows.
 *
 * \param[in]	vec		vector of values
 * \param[in]	vec_length	number of values in vec, at least one
 * \return largest absolute value in vec
 */
int32_t find_max_abs_int32(const int32_t vec[], int vec_length);

/**
 * \brief Count the left shift that normalizes a 32 bit signed integer
 *
 * The result is the number of bits the value can be shifted left without
 * overflow, i.e. the number of redundant sign bits.
 *
 * \param[in]	val	value to normalize
 * \return shift amount, from 0 to 31. Both 0 and -1 return 31.
 */
int norm_int32(int32_t val);

/**
 * \brief Calculate the CRC-32 checksum of a block of data
 *
 * Uses the reversed polynomial 0xEDB88320. To continue the checksum of data
 * that is processed in several blocks, pass the result of the previous block
 * as base.
 *
 * \param[in]	base	initial checksum value, zero to start a new checksum
 * \param[in]	data	data to calculate the checksum for
 * \param[in]	bytes	size of the data in bytes
 * \return CRC-32 checksum
 */
uint32_t crc32(uint32_t base, const void *data, uint32_t bytes);

/* merges two 16-bit values into a single 32-bit value */
#define merge_16b16b(high, low) (((uint32_t)(high) << 16) | \
				 ((low) & 0xFFFF))

/* merges two 4-bit values into a single 8-bit value */
#define merge_4b4b(high, low) (((uint8_t)(high) << 4) | \
			       ((low) & 0xF))

/* Get max and min signed integer values for N bits word length */
#define INT_MAX_FOR_NUMBER_OF_BITS(N)	((int64_t)((1ULL << ((N) - 1)) - 1))
#define INT_MIN_FOR_NUMBER_OF_BITS(N)	((int64_t)(-((1ULL << ((N) - 1)) - 1) - 1))

/* Speed of sound (m/s) in 20 C temperature at standard atmospheric pressure */
#define SPEED_OF_SOUND		343
#define RECIPROCAL_SPEED_OF_SOUND_Q31 6260885 /* Q1.31 */

#endif /* __SOF_MATH_NUMBERS_H__ */
