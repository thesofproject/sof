/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2016 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#ifndef __SOF_AUDIO_PIPELINE_TRACE_H__
#define __SOF_AUDIO_PIPELINE_TRACE_H__

#include <rtos/sof.h>
#include <sof/trace/trace.h>
#include <user/trace.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

/* pipeline tracing */
extern struct tr_ctx pipe_tr;

#define trace_pipe_get_id(pipe_p) ((pipe_p)->pipeline_id)
#define trace_pipe_get_subid(pipe_p) ((pipe_p)->comp_id)

#if CONFIG_IPC_MAJOR_4
#define __PIPE_FMT "pipe:%u %#x "
#else
#define __PIPE_FMT "pipe:%u.%u "
#endif

#define LOG_ERR_PIPE(pipe_p, fmt, ...) \
	LOG_ERR(__PIPE_FMT fmt, trace_pipe_get_id(pipe_p), \
		trace_pipe_get_subid(pipe_p), ##__VA_ARGS__)

#define LOG_WRN_PIPE(pipe_p, fmt, ...) \
	LOG_WRN(__PIPE_FMT fmt, trace_pipe_get_id(pipe_p), \
		trace_pipe_get_subid(pipe_p), ##__VA_ARGS__)

#define LOG_INF_PIPE(pipe_p, fmt, ...) \
	LOG_INF(__PIPE_FMT fmt, trace_pipe_get_id(pipe_p), \
		trace_pipe_get_subid(pipe_p), ##__VA_ARGS__)

#define LOG_DBG_PIPE(pipe_p, fmt, ...) \
	LOG_DBG(__PIPE_FMT fmt, trace_pipe_get_id(pipe_p), \
		trace_pipe_get_subid(pipe_p), ##__VA_ARGS__)

/* Legacy transition aliases (to be removed once all callers migrate to LOG_* / LOG_*_PIPE) */
#define pipe_cl_err(__e, ...) LOG_ERR(__e, ##__VA_ARGS__)
#define pipe_cl_warn(__e, ...) LOG_WRN(__e, ##__VA_ARGS__)
#define pipe_cl_info(__e, ...) LOG_INF(__e, ##__VA_ARGS__)
#define pipe_cl_dbg(__e, ...) LOG_DBG(__e, ##__VA_ARGS__)

#define pipe_err(pipe_p, __e, ...) LOG_ERR_PIPE(pipe_p, __e, ##__VA_ARGS__)
#define pipe_warn(pipe_p, __e, ...) LOG_WRN_PIPE(pipe_p, __e, ##__VA_ARGS__)
#define pipe_info(pipe_p, __e, ...) LOG_INF_PIPE(pipe_p, __e, ##__VA_ARGS__)
#define pipe_dbg(pipe_p, __e, ...) LOG_DBG_PIPE(pipe_p, __e, ##__VA_ARGS__)

#endif
