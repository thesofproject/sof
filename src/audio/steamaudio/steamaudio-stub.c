/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Dependency-free stub backend for Valve Steam Audio CI validation.
 */

#include <stddef.h>
#include "steamaudio.h"

static int stub_init(struct processing_module *mod)
{
	(void)mod;
	return 0;
}

static int stub_configure(struct processing_module *mod, int sample_rate_hz,
			  int block_frames, int in_channels)
{
	(void)mod;
	(void)sample_rate_hz;
	(void)block_frames;
	(void)in_channels;
	return 0;
}

static int stub_process(struct processing_module *mod,
			const float *in_interleaved, int in_channels,
			float *out_interleaved, int num_frames)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	float gain = cd ? cd->params.master_volume : 1.0f;

	for (int i = 0; i < num_frames; ++i) {
		float l = in_interleaved[i * in_channels];
		float r = (in_channels > 1) ? in_interleaved[i * in_channels + 1] : l;

		out_interleaved[2 * i] = l * gain;
		out_interleaved[2 * i + 1] = r * gain;
	}
	return 0;
}

static void stub_update_params(struct processing_module *mod) { (void)mod; }
static void stub_reset(struct processing_module *mod) { (void)mod; }
static void stub_free(struct processing_module *mod) { (void)mod; }

const struct steamaudio_backend_ops steamaudio_backend = {
	.init = stub_init,
	.configure = stub_configure,
	.process = stub_process,
	.update_params = stub_update_params,
	.reset = stub_reset,
	.free = stub_free,
};
