/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __SOF_AUDIO_MODULE_ADAPTER_MODULE_COMPRESS_CTRL_H__
#define __SOF_AUDIO_MODULE_ADAPTER_MODULE_COMPRESS_CTRL_H__

#include <stdbool.h>
#include <stdint.h>

/*
 * Stream control parameters for compress modules.
 *
 * The host sends the parameters as struct module_param records. Stream control
 * parameters have SOF_COMPR_CTRL_ID in the upper 16 bits of the id and the
 * control in the lower 16 bits. No codec specific parameter uses this id, so
 * modules without support for these controls skip them.
 */
#define SOF_COMPR_CTRL_ID		0xffffU

/* Absolute byte offset of the end of the stream (stream size), payload: uint64_t */
#define SOF_COMPR_CTRL_STREAM_END	1

#define SOF_COMPR_CTRL_PARAM_ID(ctrl)	((SOF_COMPR_CTRL_ID << 16) | (ctrl))

static inline bool sof_compr_ctrl_is_ctrl(uint32_t param_id)
{
	return (param_id >> 16) == SOF_COMPR_CTRL_ID;
}

static inline uint16_t sof_compr_ctrl_get_ctrl(uint32_t param_id)
{
	return param_id & 0xffff;
}

#endif /* __SOF_AUDIO_MODULE_ADAPTER_MODULE_COMPRESS_CTRL_H__ */
