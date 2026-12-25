/* SPDX-License-Identifier: BSD-3-Clause
 *
 * C ABI bridge for Valve Steam Audio v4.8.1 C++ DSP core.
 */
#ifndef __STEAMAUDIO_WRAPPER_H__
#define __STEAMAUDIO_WRAPPER_H__

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Feature enable bitmask (matches runtime config control) */
#define SA_FEAT_DIRECT           (1U << 0)
#define SA_FEAT_BINAURAL         (1U << 1)
#define SA_FEAT_REVERB           (1U << 2)
#define SA_FEAT_AMBISONICS       (1U << 3)
#define SA_FEAT_PANNING          (1U << 4)
#define SA_FEAT_VIRTUAL_SURROUND (1U << 5)

struct steamaudio_cfg {
	int sample_rate_hz;
	size_t frames_per_buffer;
	size_t in_channels;
	uint32_t feature_mask;
	float master_volume;
};

struct steamaudio_params {
	uint32_t feature_mask;
	float direction[3];      /* Unit vector toward source (default 0, 0, -1) */
	float spatial_blend;     /* 0..1 */
	float distance_atten;    /* 0..1 */
	float occlusion;         /* 0..1 */
	float air_absorption[3]; /* 3-band */
	float transmission[3];   /* 3-band */
	float reverb_t60[3];     /* 3-band T60 in seconds */
	float reverb_wet;        /* 0..1 */
	float master_volume;     /* linear gain */
};

typedef struct steamaudio_inst steamaudio_inst_t;

steamaudio_inst_t *steamaudio_create(const struct steamaudio_cfg *cfg);
void steamaudio_free(steamaudio_inst_t *inst);
void steamaudio_reset(steamaudio_inst_t *inst);
void steamaudio_set_params(steamaudio_inst_t *inst,
			   const struct steamaudio_params *params);
int steamaudio_process(steamaudio_inst_t *inst,
		       const float *in_interleaved,
		       size_t in_channels,
		       float *out_interleaved,
		       size_t num_frames);

#ifdef __cplusplus
}
#endif

#endif /* __STEAMAUDIO_WRAPPER_H__ */
