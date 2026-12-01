/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Real C++17 Google Resonance Audio backend glue for SOF.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include "resonance_audio.h"
#include "resonance_wrapper.h"

static enum resonance_input_mode resolve_input_mode(int in_channels,
						    uint32_t mode_override)
{
	if (mode_override <= RESONANCE_MODE_FOA_AMBIX)
		return (enum resonance_input_mode)mode_override;

	switch (in_channels) {
	case 1:
		return RESONANCE_MODE_MONO;
	case 2:
		return RESONANCE_MODE_STEREO;
	case 4:
		return RESONANCE_MODE_FOA_AMBIX;
	case 6:
		return RESONANCE_MODE_SURROUND_51;
	case 8:
		return RESONANCE_MODE_SURROUND_71;
	default:
		return RESONANCE_MODE_STEREO;
	}
}

static int real_init(struct processing_module *mod)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	cd->backend_ctx = NULL;
	return 0;
}

static int real_configure(struct processing_module *mod, int sample_rate_hz,
			  int block_frames, int in_channels,
			  uint32_t mode_override, bool speaker_mode,
			  bool room_enable, float master_volume)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	struct resonance_cfg cfg;
	resonance_inst_t *inst;

	resonance_audio_set_active_mod(mod);

	if (cd->backend_ctx) {
		resonance_free((resonance_inst_t *)cd->backend_ctx);
		cd->backend_ctx = NULL;
	}

	cfg.sample_rate_hz = sample_rate_hz;
	cfg.frames_per_buffer = (size_t)block_frames;
	cfg.mode = resolve_input_mode(in_channels, mode_override);
	cfg.stereo_speaker_mode = speaker_mode;
	cfg.room_reverb_enable = room_enable;
	cfg.master_volume = master_volume;

	inst = resonance_create(&cfg);
	if (!inst)
		return -EINVAL;

	resonance_set_head_pose(inst, cd->head_pos, cd->head_quat);
	cd->backend_ctx = inst;
	return 0;
}

static int real_process(struct processing_module *mod,
			const float *in_interleaved, int in_channels,
			float *out_interleaved, int num_frames)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	resonance_inst_t *inst = (resonance_inst_t *)cd->backend_ctx;

	if (!inst)
		return -EINVAL;

	resonance_audio_set_active_mod(mod);
	return resonance_process(inst, in_interleaved, (size_t)in_channels,
				 out_interleaved, (size_t)num_frames);
}

static void real_set_pose(struct processing_module *mod, const float pos[3],
			  const float quat[4])
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	resonance_inst_t *inst = (resonance_inst_t *)cd->backend_ctx;

	if (inst)
		resonance_set_head_pose(inst, pos, quat);
}

static void real_set_speaker_mode(struct processing_module *mod, bool enabled)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	resonance_inst_t *inst = (resonance_inst_t *)cd->backend_ctx;

	if (inst)
		resonance_set_stereo_speaker_mode(inst, enabled);
}

static void real_set_room_enable(struct processing_module *mod, bool enabled)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	resonance_inst_t *inst = (resonance_inst_t *)cd->backend_ctx;

	if (inst)
		resonance_set_room_enabled(inst, enabled);
}

static void real_set_volume(struct processing_module *mod, float volume)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	resonance_inst_t *inst = (resonance_inst_t *)cd->backend_ctx;

	if (inst)
		resonance_set_master_volume(inst, volume);
}

static int real_reset(struct processing_module *mod)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	if (!cd->configured)
		return 0;

	return real_configure(mod, cd->sample_rate, cd->block_frames,
			      cd->in_channels, cd->mode_override,
			      cd->speaker_mode, cd->room_enable,
			      cd->master_volume);
}

static void real_free(struct processing_module *mod)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	resonance_audio_set_active_mod(mod);
	if (cd->backend_ctx) {
		resonance_free((resonance_inst_t *)cd->backend_ctx);
		cd->backend_ctx = NULL;
	}
}

const struct resonance_backend resonance_backend = {
	.name = "resonance-audio-foa",
	.init = real_init,
	.configure = real_configure,
	.process = real_process,
	.set_pose = real_set_pose,
	.set_speaker_mode = real_set_speaker_mode,
	.set_room_enable = real_set_room_enable,
	.set_volume = real_set_volume,
	.reset = real_reset,
	.free = real_free,
};
