/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Dependency-free stub backend for Google Resonance Audio (CI / stub builds).
 * Downmixes/copies input channels cleanly to stereo output without HRTF.
 */

#include <string.h>
#include "resonance_audio.h"

void resonance_audio_backend_enter(struct processing_module *mod)
{
	(void)mod;
}

void resonance_audio_backend_exit(struct processing_module *mod)
{
	(void)mod;
}

void resonance_audio_set_active_mod(struct processing_module *mod)
{
	(void)mod;
}

struct processing_module *resonance_audio_get_active_mod(void)
{
	return NULL;
}

static int stub_init(struct processing_module *mod)
{
	(void)mod;
	return 0;
}

static int stub_configure(struct processing_module *mod, int sample_rate_hz,
			  int block_frames, int in_channels,
			  uint32_t mode_override, bool speaker_mode,
			  bool room_enable, float master_volume)
{
	(void)mod;
	(void)sample_rate_hz;
	(void)block_frames;
	(void)in_channels;
	(void)mode_override;
	(void)speaker_mode;
	(void)room_enable;
	(void)master_volume;
	return 0;
}

static int stub_process(struct processing_module *mod,
			const float *in_interleaved, int in_channels,
			float *out_interleaved, int num_frames)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	float gain = cd ? cd->master_volume : 1.0f;
	int f;

	for (f = 0; f < num_frames; f++) {
		const float *in = &in_interleaved[f * in_channels];
		float *out = &out_interleaved[f * RESONANCE_OUT_CHANNELS];

		if (in_channels == 1) {
			out[0] = in[0] * gain;
			out[1] = in[0] * gain;
		} else if (in_channels == 2) {
			out[0] = in[0] * gain;
			out[1] = in[1] * gain;
		} else if (in_channels == 4) {
			/* Basic FOA W+Y M-S decode: L = W + Y, R = W - Y */
			out[0] = (in[0] + in[1]) * 0.5f * gain;
			out[1] = (in[0] - in[1]) * 0.5f * gain;
		} else {
			/* 5.1 / 7.1 simple stereo folddown (L, R, C, LS, RS) */
			float c = (in_channels >= 3) ? in[2] * 0.707f : 0.0f;
			float ls = (in_channels >= 6) ? in[4] * 0.5f : 0.0f;
			float rs = (in_channels >= 6) ? in[5] * 0.5f : 0.0f;

			out[0] = (in[0] + c + ls) * 0.5f * gain;
			out[1] = (in[1] + c + rs) * 0.5f * gain;
		}
	}

	return 0;
}

static int stub_reset(struct processing_module *mod)
{
	(void)mod;
	return 0;
}

static void stub_free(struct processing_module *mod)
{
	(void)mod;
}

const struct resonance_backend resonance_backend = {
	.name = "resonance-audio-stub",
	.init = stub_init,
	.configure = stub_configure,
	.process = stub_process,
	.reset = stub_reset,
	.free = stub_free,
};
