/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2020 Intel Corporation. All rights reserved.
 *
 * Author: Seppo Ingalsuo <seppo.ingalsuo@linux.intel.com>
 */

#ifndef __SOF_AUDIO_TDFB_CONFIG_H__
#define __SOF_AUDIO_TDFB_CONFIG_H__

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/audio_stream.h>
#include <sof/math/fir_generic.h>
#include <sof/math/fir_hifi2ep.h>
#include <sof/math/fir_hifi3.h>
#include <sof/math/iir_df1.h>
#include <sof/common.h>

/* TDFB and EQFIR depend on math FIR.
 * so align TDFB, math FIR, and EQFIR use same selection.
 */
#if SOF_USE_MIN_HIFI(3, FILTER)
#define TDFB_HIFI3	1
#elif SOF_USE_HIFI(2, FILTER)
#define TDFB_HIFI2	1
#elif SOF_USE_ARM_SIMD(TDFB)
#define TDFB_ARM	1
#elif SOF_USE_RISCV_SIMD(TDFB)
#define TDFB_RISCV	1
#else
#define TDFB_GENERIC	1
#endif

#define TDFB_IN_BUF_LENGTH (2 * CONFIG_PLATFORM_MAX_CHANNELS)
#define TDFB_OUT_BUF_LENGTH (2 * CONFIG_PLATFORM_MAX_CHANNELS)

/* When set to one only one IPC is sent to host. There is not other requests
 * triggered. If set to zero the IPC sent will be empty and the driver will
 * issue an actual control get. In simple  case with known # of control channels
 * including is more efficient.
 */
#define TDFB_ADD_DIRECTION_TO_GET_CMD 1

/* Allocate size is header plus single control value */
#define TDFB_GET_CTRL_DATA_SIZE (sizeof(struct sof_ipc_ctrl_data) + \
	sizeof(struct sof_ipc_ctrl_value_chan))

/* Process max 10% more frames than one period */
#define TDFB_MAX_FRAMES_MULT_Q14 Q_CONVERT_FLOAT(1.10, 14)

#if CONFIG_FORMAT_FLOAT
#include <sof/math/fir_float.h>
#endif

/* TDFB component private data */

struct tdfb_direction_data {
	struct iir_state_df1 emphasis[CONFIG_PLATFORM_MAX_CHANNELS];
	int32_t timediff[CONFIG_PLATFORM_MAX_CHANNELS];
	int32_t timediff_iter[CONFIG_PLATFORM_MAX_CHANNELS];
	int64_t level_ambient;
	uint32_t trigger;
	int32_t level;
	int32_t unit_delay; /* Q1.31 seconds */
	int32_t frame_count_since_control;
	int32_t *df1_delay;
	int32_t *r;
	int16_t *d;
	int16_t *d_end;
	int16_t *wp;
	int16_t *rp;
	int16_t step_sign;
	int16_t az_slow;
	int16_t az;
	int16_t max_lag;
	size_t d_size;
	size_t r_size;
	bool line_array; /* Limit scan to -90 to 90 degrees */
};

struct tdfb_comp_data {
	union {
		struct fir_state_32x16 fir[SOF_TDFB_FIR_MAX_COUNT]; /**< FIR state */
#if CONFIG_FORMAT_FLOAT
		struct fir_state_float fir_f[SOF_TDFB_FIR_MAX_COUNT];
#endif
	};
	struct comp_data_blob_handler *model_handler;
	struct sof_tdfb_config *config;	    /**< pointer to setup blob */
	struct sof_tdfb_angle *filter_angles;
	struct sof_tdfb_mic_location *mic_locations;
	struct sof_ipc_ctrl_data *ctrl_data;
	struct ipc_msg *msg;
	struct tdfb_direction_data direction;
	union {
		int32_t in[TDFB_IN_BUF_LENGTH];	    /**< input samples buffer */
#if CONFIG_FORMAT_FLOAT
		float in_f[TDFB_IN_BUF_LENGTH];
#endif
	};
	union {
		int32_t out[TDFB_IN_BUF_LENGTH];    /**< output samples mix buffer */
#if CONFIG_FORMAT_FLOAT
		float out_f[TDFB_IN_BUF_LENGTH];
#endif
	};
	int32_t *fir_delay;		    /**< pointer to allocated RAM */
#if CONFIG_FORMAT_FLOAT
	float *fir_coef_f;
	size_t fir_coef_f_size;
	enum sof_ipc_frame source_format;
#endif
	int16_t *input_channel_select;	    /**< For each FIR define in ch */
	int16_t *output_channel_mix;	    /**< For each FIR define out ch */
	int16_t *output_stream_mix;	    /**< for each FIR define stream */
	int16_t az_value;		    /**< beam steer azimuth as in control enum */
	int16_t az_value_estimate;	    /**< beam steer azimuth as in control enum */
	int16_t source_channels;	    /**< source channel count cached for validator */
	int16_t sink_channels;		    /**< sink channel count cached for validator */
	size_t sample_bytes;		    /**< sample container size in bytes */
	size_t config_size;		    /**< size of the configuration blob */
	size_t fir_delay_size;		    /**< allocated size */
	unsigned int max_frames;	    /**< max frames to process */
	bool direction_updates:1;	    /**< set true if direction angle control is updated */
	bool direction_change:1;	    /**< set if direction value has significant change */
	bool beam_on:1;			    /**< set true if beam is off */
	bool update:1;			    /**< set true if control enum has been received */
	void (*tdfb_func)(struct tdfb_comp_data *cd,
			  struct cir_buf_source *source, unsigned int in_nch,
			  struct cir_buf_sink *sink, unsigned int out_nch,
			  size_t frames);
};

#if CONFIG_FORMAT_S16LE
void tdfb_fir_s16(struct tdfb_comp_data *cd,
		  struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames);
#endif

#if CONFIG_FORMAT_S24LE
void tdfb_fir_s24(struct tdfb_comp_data *cd,
		  struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames);
#endif

#if CONFIG_FORMAT_S32LE
void tdfb_fir_s32(struct tdfb_comp_data *cd,
		  struct cir_buf_source *source, unsigned int in_nch,
		  struct cir_buf_sink *sink, unsigned int out_nch, size_t frames);
#endif

#if CONFIG_FORMAT_FLOAT
void tdfb_fir_float(struct tdfb_comp_data *cd,
		    struct cir_buf_source *source, unsigned int in_nch,
		    struct cir_buf_sink *sink, unsigned int out_nch,
		    size_t frames);
#endif

int tdfb_direction_init(struct processing_module *mod, int32_t fs, unsigned int channels);
void tdfb_direction_copy_emphasis(struct tdfb_comp_data *cd, unsigned int channels,
				  unsigned int *channel, int32_t x);
void tdfb_direction_estimate(struct tdfb_comp_data *cd, size_t frames, unsigned int channels);
void tdfb_direction_free(struct processing_module *mod);

static inline void tdfb_cinc_s16(int16_t **ptr, int16_t *end, size_t size)
{
	if (*ptr >= end)
		*ptr = (int16_t *)((uint8_t *)*ptr - size);
}

static inline void tdfb_cdec_s16(int16_t **ptr, int16_t *start, size_t size)
{
	if (*ptr < start)
		*ptr = (int16_t *)((uint8_t *)*ptr + size);
}

int tdfb_ipc_notification_init(struct processing_module *mod);
void tdfb_send_ipc_notification(struct processing_module *mod);
int tdfb_get_ipc_config(struct processing_module *mod,
			uint32_t param_id, uint32_t *data_offset_size,
			uint8_t *fragment, size_t fragment_size);
int tdfb_set_ipc_config(struct processing_module *mod, uint32_t param_id,
			enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			size_t response_size);
int tdfb_params(struct processing_module *mod, struct sof_source *source,
		struct sof_sink *sink);

#ifdef UNIT_TEST
void sys_comp_module_tdfb_interface_init(void);
#endif

#endif /* __SOF_AUDIO_TDFB_CONFIG_H__ */
