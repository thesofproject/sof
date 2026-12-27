/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2019 Intel Corporation. All rights reserved.
 *
 * Author: Marcin Maka <marcin.maka@linux.intel.com>
 */

/**
 * \file include/sof/lib/perf_cnt.h
 * \brief Simple performance counters
 * \author Marcin Maka <marcin.maka@linux.intel.com>
 */

#ifndef __SOF_LIB_PERF_CNT_H__
#define __SOF_LIB_PERF_CNT_H__

#include <sof/lib/cycle.h>
#include <sof/lib/perf_cnt_data.h>

#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#if CONFIG_PERFORMANCE_COUNTERS

#define perf_cnt_trace(ctx, pcd) \
		LOG_INF("perf plat last %u peak %u cpu last %u, peak %u", \
			(uint32_t)((pcd)->plat_delta_last),	\
			(uint32_t)((pcd)->plat_delta_peak),	\
			(uint32_t)((pcd)->cpu_delta_last),	\
			(uint32_t)((pcd)->cpu_delta_peak))

/** \brief Clears performance counters data. */
#define perf_cnt_clear(pcd) memset((pcd), 0, sizeof(struct perf_cnt_data))

/* The "cpu" timestamps come from the Zephyr timing functions, such as the
 * Xtensa CCOUNT. User threads can't read CCOUNT, and the component and LL
 * task counters run in the LL thread, so with user-space LL, and without
 * timing functions, they come from the hardware timer like the "platform"
 * timestamps, and both are equal.
 */
#if CONFIG_TIMING_FUNCTIONS && !CONFIG_SOF_USERSPACE_LL
#include <zephyr/timing/timing.h>
#define perf_cnt_get_cpu_ts timing_counter_get
#else
#define perf_cnt_get_cpu_ts sof_cycle_get_64
#endif

/** \brief Initializes timestamps with current timer values. */
#define perf_cnt_init(pcd) do {						\
		(pcd)->plat_ts = sof_cycle_get_64();			\
		(pcd)->cpu_ts = perf_cnt_get_cpu_ts();			\
	} while (0)

/* Trace macros that can be used as trace_m argument of the perf_cnt_stamp()
 * to trace PCD values if the last arch timer reading exceeds the previous
 * peak value.
 *
 * arg passed to perf_cnt_stamp() is forwarded to the trace_m() macro
 * as the second argument.
 */

/** \brief No trace when detecting peak value. */
#define perf_trace_null(pcd, arg)

/** \brief Simple trace, all values are printed, arg should be a tr_ctx address.
 */
#define perf_trace_simple(pcd, arg) perf_cnt_trace(arg, pcd)

/* perf measurement windows size 2^x */
#define PERF_CNT_CHECK_WINDOW_SIZE 10
#define task_perf_avg_info(pcd, task_p, class)					\
	LOG_INF("perf_cycle task %p, %pU cpu avg %u peak %u", \
		  class, (class)->uid, \
		  (uint32_t)((pcd)->cpu_delta_sum),			\
		  (uint32_t)((pcd)->cpu_delta_peak))
#define task_perf_cnt_avg(pcd, trace_m, arg, class) do {                             \
		(pcd)->cpu_delta_sum += (pcd)->cpu_delta_last;          \
		if (!(++(pcd)->period_cnt & GENMASK(PERF_CNT_CHECK_WINDOW_SIZE - 1, 0))) { \
			(pcd)->cpu_delta_sum >>= PERF_CNT_CHECK_WINDOW_SIZE;      \
			if ((pcd)->period_cnt & BIT(PERF_CNT_CHECK_WINDOW_SIZE)) \
				trace_m(pcd, arg, class);			\
			(pcd)->cpu_delta_sum = 0;                                 \
			(pcd)->plat_delta_peak = 0;                               \
			(pcd)->cpu_delta_peak = 0;                                \
		}                                                             \
		} while (0)

/** \brief Accumulates cpu timer delta samples calculated by perf_cnt_stamp().
 *
 *  If current sample count reaches the window size, compute the average and run trace_m.
 *  \param pcd Performance counters data.
 *  \param trace_m Trace function trace_m(pcd, arg) or trace macro if a
 *         more precise line number is desired in the logs.
 *  \param arg Argument passed to trace_m as arg.
 */
#define perf_cnt_average(pcd, trace_m, arg) do {                             \
		(pcd)->cpu_delta_sum += (pcd)->cpu_delta_last;               \
		if (!(++(pcd)->period_cnt & GENMASK(PERF_CNT_CHECK_WINDOW_SIZE - 1, 0))) { \
			(pcd)->cpu_delta_sum >>= PERF_CNT_CHECK_WINDOW_SIZE; \
			(pcd)->peak_mcps_period_cnt &= GENMASK(PERF_CNT_CHECK_WINDOW_SIZE - 1, 0); \
			if ((pcd)->period_cnt & BIT(PERF_CNT_CHECK_WINDOW_SIZE)) { \
				trace_m(pcd, arg);                                 \
			} \
			(pcd)->cpu_delta_sum = 0;                            \
			(pcd)->plat_delta_peak = 0;                          \
			(pcd)->cpu_delta_peak = 0;                           \
			(pcd)->peak_mcps_period_cnt = 0;			     \
		}                                                            \
	} while (0)

/** \brief Reads the timers and computes delta to the previous readings.
 *
 *  If current arch delta exceeds the previous peak value, trace_m is run.
 *  \param pcd Performance counters data.
 *  \param trace_m Trace function trace_m(pcd, arg) or trace macro if a
 *         more precise line number is desired in the logs.
 *  \param arg Argument passed to trace_m as arg.
 */
#define perf_cnt_stamp(pcd, trace_m, arg) do {					\
		uint32_t plat_ts =						\
			(uint32_t)sof_cycle_get_64();				\
		uint32_t cpu_ts =						\
			(uint32_t)perf_cnt_get_cpu_ts();			\
		(pcd)->plat_delta_last = plat_ts - (pcd)->plat_ts;		\
		(pcd)->cpu_delta_last = cpu_ts - (pcd)->cpu_ts;			\
		if ((pcd)->plat_delta_last > (pcd)->plat_delta_peak) {		\
			(pcd)->plat_delta_peak = (pcd)->plat_delta_last;	\
			(pcd)->peak_mcps_period_cnt = (pcd)->period_cnt;		\
		}								\
		if ((pcd)->cpu_delta_last > (pcd)->cpu_delta_peak) {		\
			(pcd)->cpu_delta_peak = (pcd)->cpu_delta_last;		\
			trace_m(pcd, arg);					\
		}								\
	} while (0)

/**
 * For simple performance measurement and optimization in development stage,
 * tic-toc api is provided. Performance data are traced at each tok call,
 * to allow fast clocks usage deviation estimation. Example:
 *
 * \code{.c}
 * void foo(struct comp_dev *dev) {
 *	static struct perf_cnt_data pcd;
 *
 *	perf_tic(&pcd);
 *	bar();
 *	perf_toc(&pcd, dev);
 * }
 * \endcode
 */

/** \brief Save start timestamp in pcd structure
 *
 * \param pcd Performance counters data.
 */
#define perf_tic(pcd) \
	perf_cnt_init(pcd)

/** \brief Save start timestamp in pcd structure
 *
 * \param pcd Performance counters data.
 * \param comp Component used to get corresponding trace context.
 */
#define perf_toc(pcd, comp) do { \
	perf_cnt_stamp(pcd, perf_trace_null, NULL); \
	perf_trace_simple(pcd, NULL); \
	} while (0)

#else
#define perf_cnt_clear(pcd)
#define perf_cnt_init(pcd)
#define perf_cnt_stamp(pcd, trace_m, arg)
#define perf_cnt_average(pcd, trace_m, arg)
#endif

#endif /* __SOF_LIB_PERF_CNT_H__ */
