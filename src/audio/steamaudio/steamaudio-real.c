/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Real C++17 Valve Steam Audio v4.8.1 backend glue for SOF.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include "steamaudio.h"
#include "steamaudio_wrapper.h"

static int real_init(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);

	cd->backend_ctx = NULL;
	return 0;
}

static int real_configure(struct processing_module *mod, int sample_rate_hz,
			  int block_frames, int in_channels)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	struct steamaudio_cfg cfg;
	steamaudio_inst_t *inst;

	steamaudio_backend_enter(mod);
	if (cd->backend_ctx) {
		steamaudio_free((steamaudio_inst_t *)cd->backend_ctx);
		cd->backend_ctx = NULL;
	}

	cfg.sample_rate_hz = sample_rate_hz;
	cfg.frames_per_buffer = (size_t)block_frames;
	cfg.in_channels = (size_t)in_channels;
	cfg.feature_mask = cd->params.feature_mask;
	cfg.master_volume = cd->params.master_volume;

	inst = steamaudio_create(&cfg);
	if (inst)
		steamaudio_set_params(inst, &cd->params);
	steamaudio_backend_exit(mod);

	if (!inst)
		return -ENOMEM;

	cd->backend_ctx = inst;
	return 0;
}

static int real_process(struct processing_module *mod,
			const float *in_interleaved, int in_channels,
			float *out_interleaved, int num_frames)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	steamaudio_inst_t *inst = (steamaudio_inst_t *)cd->backend_ctx;
	int ret;

	if (!inst)
		return -EINVAL;

	steamaudio_backend_enter(mod);
	ret = steamaudio_process(inst, in_interleaved, (size_t)in_channels,
				 out_interleaved, (size_t)num_frames);
	steamaudio_backend_exit(mod);
	return ret;
}

static void real_update_params(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	steamaudio_inst_t *inst = (steamaudio_inst_t *)cd->backend_ctx;

	if (inst)
		steamaudio_set_params(inst, &cd->params);
}

static void real_reset(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	steamaudio_inst_t *inst = (steamaudio_inst_t *)cd->backend_ctx;

	if (inst)
		steamaudio_reset(inst);
}

static void real_free(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);

	if (cd && cd->backend_ctx) {
		steamaudio_backend_enter(mod);
		steamaudio_free((steamaudio_inst_t *)cd->backend_ctx);
		cd->backend_ctx = NULL;
		steamaudio_backend_exit(mod);
	}
}

const struct steamaudio_backend_ops steamaudio_backend = {
	.init = real_init,
	.configure = real_configure,
	.process = real_process,
	.update_params = real_update_params,
	.reset = real_reset,
	.free = real_free,
};
