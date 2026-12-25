/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Valve Steam Audio SOF processing module internal header.
 */
#ifndef __SOF_AUDIO_STEAMAUDIO_H__
#define __SOF_AUDIO_STEAMAUDIO_H__

#include <stdbool.h>
#include <stdint.h>
#include <sof/audio/module_adapter/module/generic.h>
#include "steamaudio_wrapper.h"

#define STEAMAUDIO_BLOCK_FRAMES 128
#define STEAMAUDIO_MAX_IN_CH    6
#define STEAMAUDIO_OUT_CH       2

struct steamaudio_comp_data;

struct steamaudio_backend_ops {
	int (*init)(struct processing_module *mod);
	int (*configure)(struct processing_module *mod, int sample_rate_hz,
			 int block_frames, int in_channels);
	int (*process)(struct processing_module *mod,
		       const float *in_interleaved, int in_channels,
		       float *out_interleaved, int num_frames);
	void (*update_params)(struct processing_module *mod);
	void (*reset)(struct processing_module *mod);
	void (*free)(struct processing_module *mod);
};

extern const struct steamaudio_backend_ops steamaudio_backend;

void steamaudio_backend_enter(struct processing_module *mod);
void steamaudio_backend_exit(struct processing_module *mod);

struct steamaudio_comp_data {
	void *backend_ctx;
	bool enable;
	int sample_rate;
	int in_channels;
	int out_channels;
	enum sof_ipc_frame in_fmt;
	enum sof_ipc_frame out_fmt;
	struct steamaudio_params params;

	/* Block accumulation ring buffers (to feed fixed 128-frame blocks to Valve FFT) */
	float in_accum[STEAMAUDIO_BLOCK_FRAMES * STEAMAUDIO_MAX_IN_CH];
	float out_accum[STEAMAUDIO_BLOCK_FRAMES * STEAMAUDIO_OUT_CH];
	int in_fill;
	int out_read;
	int out_avail;

	/* CCOUNT cycle profiling */
	uint64_t prof_cycles_sum;
	uint32_t prof_cycles_max;
	uint32_t prof_blocks;
};

#endif /* __SOF_AUDIO_STEAMAUDIO_H__ */
