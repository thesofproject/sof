/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Pure-C ABI wrapper for Google Resonance Audio spatializer.
 */
#ifndef __RESONANCE_WRAPPER_H__
#define __RESONANCE_WRAPPER_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct resonance_inst resonance_inst_t;

enum resonance_input_mode {
	RESONANCE_MODE_MONO = 0,          /* 1ch -> virtual center -> 2ch binaural */
	RESONANCE_MODE_STEREO = 1,        /* 2ch (+/-30 deg) -> 2ch binaural */
	RESONANCE_MODE_SURROUND_51 = 2,   /* 6ch (L,R,C,LFE,LS,RS) -> 2ch binaural */
	RESONANCE_MODE_SURROUND_71 = 3,   /* 8ch (L,R,C,LFE,LS1,RS1,LS2,RS2) -> 2ch binaural */
	RESONANCE_MODE_FOA_AMBIX = 4,     /* 4ch AmbiX (ACN/SN3D) -> 2ch binaural */
};

struct resonance_cfg {
	int sample_rate_hz;
	size_t frames_per_buffer;
	enum resonance_input_mode mode;
	bool stereo_speaker_mode;
	bool room_reverb_enable;
	float master_volume;
};

resonance_inst_t *resonance_create(const struct resonance_cfg *cfg);
int resonance_process(resonance_inst_t *inst, const float *in_interleaved,
		      size_t in_channels, float *out_interleaved,
		      size_t num_frames);
void resonance_set_head_pose(resonance_inst_t *inst, const float pos[3],
			     const float quat[4]);
void resonance_set_stereo_speaker_mode(resonance_inst_t *inst, bool enabled);
void resonance_set_master_volume(resonance_inst_t *inst, float volume);
void resonance_set_room_enabled(resonance_inst_t *inst, bool enabled);
void resonance_free(resonance_inst_t *inst);

#ifdef __cplusplus
}
#endif

#endif /* __RESONANCE_WRAPPER_H__ */
