/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Valve Steam Audio SOF Processing Module Adapter (IPC4 / LLEXT).
 */

#include <errno.h>
#include <string.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/format.h>
#include <rtos/init.h>
#include "steamaudio.h"

SOF_DEFINE_REG_UUID(steamaudio);

LOG_MODULE_REGISTER(steamaudio, CONFIG_SOF_LOG_LEVEL);

/* Clang HW-FPU / HiFi 4 VFPU PCM conversion helpers (in steamaudio_math.c) */
extern void sa_pcm_s16_pair_to_f32(const int16_t *src, float *dst);
extern void sa_pcm_f32_pair_to_s16(const float *src, int16_t *dst);
extern float sa_pcm_read_f32(const uint8_t *ptr, int fmt);
extern void sa_pcm_write_f32(uint8_t *ptr, int fmt, float v);

static inline int sa_fmt_code(enum sof_ipc_frame fmt)
{
	switch (fmt) {
	case SOF_IPC_FRAME_S16_LE:
		return 0;
	case SOF_IPC_FRAME_S24_4LE:
		return 1;
	case SOF_IPC_FRAME_S32_LE:
		return 2;
	case SOF_IPC_FRAME_FLOAT:
		return 3;
	default:
		return -1;
	}
}

static inline float sa_read_sample_f32(const uint8_t *ptr, enum sof_ipc_frame fmt)
{
	return sa_pcm_read_f32(ptr, sa_fmt_code(fmt));
}

static inline void sa_write_sample_f32(uint8_t *ptr, enum sof_ipc_frame fmt, float v)
{
	sa_pcm_write_f32(ptr, sa_fmt_code(fmt), v);
}

static inline uint32_t sa_read_ccount(void)
{
#if defined(__XTENSA__)
	uint32_t c;
	__asm__ volatile("rsr.ccount %0" : "=a"(c));
	return c;
#else
	return 0;
#endif
}

static inline size_t sa_sample_bytes(enum sof_ipc_frame fmt)
{
	return (fmt == SOF_IPC_FRAME_S16_LE) ? 2U : 4U;
}

__cold static int sa_mod_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct steamaudio_comp_data *cd;

	comp_info(mod->dev, "steamaudio: init (Valve C++ LLEXT)");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	cd->enable = true;
	cd->params.feature_mask = SA_FEAT_DIRECT | SA_FEAT_BINAURAL;
	cd->params.direction[0] = 0.7071f;
	cd->params.direction[1] = 0.0f;
	cd->params.direction[2] = -0.7071f;
	cd->params.spatial_blend = 1.0f;
	cd->params.distance_atten = 1.0f;
	cd->params.occlusion = 1.0f;
	cd->params.air_absorption[0] = 1.0f;
	cd->params.air_absorption[1] = 0.95f;
	cd->params.air_absorption[2] = 0.88f;
	cd->params.transmission[0] = 1.0f;
	cd->params.transmission[1] = 1.0f;
	cd->params.transmission[2] = 1.0f;
	cd->params.reverb_t60[0] = 1.2f;
	cd->params.reverb_t60[1] = 1.0f;
	cd->params.reverb_t60[2] = 0.8f;
	cd->params.reverb_wet = 0.25f;
	cd->params.master_volume = 1.0f;

	md->private = cd;
	return steamaudio_backend.init(mod);
}

static int sa_mod_prepare(struct processing_module *mod,
			      struct sof_source **sources, int num_of_sources,
			      struct sof_sink **sinks, int num_of_sinks)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	int ret;

	if (num_of_sources < 1 || num_of_sinks < 1)
		return -EINVAL;

	cd->sample_rate = (int)source_get_rate(sources[0]);
	cd->in_channels = (int)source_get_channels(sources[0]);
	cd->out_channels = (int)sink_get_channels(sinks[0]);
	cd->in_fmt = source_get_frm_fmt(sources[0]);
	cd->out_fmt = sink_get_frm_fmt(sinks[0]);

	if (cd->in_channels < 1 || cd->in_channels > STEAMAUDIO_MAX_IN_CH)
		return -EINVAL;
	if (cd->out_channels < 1 || cd->out_channels > STEAMAUDIO_OUT_CH)
		return -EINVAL;

	cd->in_fill = 0;
	cd->out_read = 0;
	cd->out_avail = 0;
	cd->prof_cycles_sum = 0;
	cd->prof_cycles_max = 0;
	cd->prof_blocks = 0;
	memset(cd->in_accum, 0, sizeof(cd->in_accum));
	memset(cd->out_accum, 0, sizeof(cd->out_accum));

	comp_info(mod->dev, "steamaudio: prepare start rate=%d in_ch=%d out_ch=%d",
		  cd->sample_rate, cd->in_channels, cd->out_channels);

	uint32_t t0 = sa_read_ccount();
	ret = steamaudio_backend.configure(mod, cd->sample_rate,
					   STEAMAUDIO_BLOCK_FRAMES,
					   cd->in_channels);
	uint32_t prep_cycles = sa_read_ccount() - t0;
	if (ret < 0) {
		comp_err(mod->dev, "steamaudio: backend configure failed (%d)", ret);
		return ret;
	}

	comp_info(mod->dev, "steamaudio: prepared rate=%d in_ch=%d out_ch=%d fmt=%d/%d prep_cycles=%u",
		  cd->sample_rate, cd->in_channels, cd->out_channels,
		  cd->in_fmt, cd->out_fmt, prep_cycles);
	return 0;
}

static int sa_mod_process(struct processing_module *mod,
			      struct sof_source **sources, int num_of_sources,
			      struct sof_sink **sinks, int num_of_sinks)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);
	struct sof_source *src = sources[0];
	struct sof_sink *snk = sinks[0];
	size_t in_sb = sa_sample_bytes(cd->in_fmt);
	size_t out_sb = sa_sample_bytes(cd->out_fmt);
	size_t in_fb = in_sb * (size_t)cd->in_channels;
	size_t out_fb = out_sb * (size_t)cd->out_channels;
	int frames;
	uint8_t const *src_ptr, *src_start;
	uint8_t *dst_ptr, *dst_start;
	size_t src_buf_sz, dst_buf_sz;
	int ret;

	(void)num_of_sources;
	(void)num_of_sinks;

	frames = MIN((int)source_get_data_frames_available(src),
		     (int)sink_get_free_frames(snk));
	if (frames <= 0)
		return 0;

	if (!cd->enable)
		return source_to_sink_copy(src, snk, true, (size_t)frames * in_fb);

	ret = source_get_data(src, (size_t)frames * in_fb,
			      (void const **)&src_ptr,
			      (void const **)&src_start, &src_buf_sz);
	if (ret < 0)
		return ret;

	ret = sink_get_buffer(snk, (size_t)frames * out_fb,
			      (void **)&dst_ptr,
			      (void **)&dst_start, &dst_buf_sz);
	if (ret < 0) {
		source_release_data(src, 0);
		return ret;
	}

	const uint8_t *src_end = src_start + src_buf_sz;
	uint8_t *dst_end = dst_start + dst_buf_sz;

	const bool fast_in_s16_st = (cd->in_fmt == SOF_IPC_FRAME_S16_LE && cd->in_channels == 2);
	const bool fast_out_s16_st = (cd->out_fmt == SOF_IPC_FRAME_S16_LE && cd->out_channels == 2);

	for (int f = 0; f < frames; ++f) {
		/* Read one input frame into accumulation buffer (HiFi 4 VFPU float.sx2 fast path) */
		if (fast_in_s16_st && (src_ptr + 4 <= src_end)) {
			sa_pcm_s16_pair_to_f32((const int16_t *)src_ptr,
					       &cd->in_accum[cd->in_fill * 2]);
			src_ptr += 4;
			if (src_ptr >= src_end)
				src_ptr = src_start;
		} else {
			for (int c = 0; c < cd->in_channels; ++c) {
				cd->in_accum[cd->in_fill * cd->in_channels + c] =
					sa_read_sample_f32(src_ptr, cd->in_fmt);
				src_ptr += in_sb;
				if (src_ptr >= src_end)
					src_ptr = src_start;
			}
		}
		cd->in_fill++;

		/* Run Valve Steam Audio block when 128 frames are ready */
		if (cd->in_fill >= STEAMAUDIO_BLOCK_FRAMES) {
			uint32_t c0 = sa_read_ccount();
			steamaudio_backend.process(mod, cd->in_accum, cd->in_channels,
						   cd->out_accum, STEAMAUDIO_BLOCK_FRAMES);
			uint32_t cyc = sa_read_ccount() - c0;

			cd->prof_cycles_sum += cyc;
			if (cyc > cd->prof_cycles_max)
				cd->prof_cycles_max = cyc;
			cd->prof_blocks++;

			/* Log MCPS summary every 375 blocks (~1.0s at 48kHz / 128-frame) */
			if (cd->prof_blocks >= 375) {
				uint32_t avg = (uint32_t)(cd->prof_cycles_sum / cd->prof_blocks);
				uint32_t mcps_x100 = (uint32_t)(((uint64_t)avg * 375ULL) / 10000ULL);
				comp_info(mod->dev,
					  "steamaudio: perf avg_cyc=%u max_cyc=%u mcps=%u.%02u (375 blks)",
					  avg, cd->prof_cycles_max,
					  mcps_x100 / 100U, mcps_x100 % 100U);
				cd->prof_cycles_sum = 0;
				cd->prof_cycles_max = 0;
				cd->prof_blocks = 0;
			}

			cd->in_fill = 0;
			cd->out_read = 0;
			cd->out_avail = STEAMAUDIO_BLOCK_FRAMES;
		}

		/* Write one output frame (HiFi 4 VFPU trunc.sx2 fast path) */
		float out_lr[2] = { 0.0f, 0.0f };

		if (cd->out_avail > 0) {
			out_lr[0] = cd->out_accum[cd->out_read * 2];
			out_lr[1] = cd->out_accum[cd->out_read * 2 + 1];
			cd->out_read++;
			cd->out_avail--;
		}

		if (fast_out_s16_st && (dst_ptr + 4 <= dst_end)) {
			sa_pcm_f32_pair_to_s16(out_lr, (int16_t *)dst_ptr);
			dst_ptr += 4;
			if (dst_ptr >= dst_end)
				dst_ptr = dst_start;
		} else {
			sa_write_sample_f32(dst_ptr, cd->out_fmt, out_lr[0]);
			dst_ptr += out_sb;
			if (dst_ptr >= dst_end)
				dst_ptr = dst_start;

			if (cd->out_channels > 1) {
				sa_write_sample_f32(dst_ptr, cd->out_fmt, out_lr[1]);
				dst_ptr += out_sb;
				if (dst_ptr >= dst_end)
					dst_ptr = dst_start;
			}
		}
	}

	source_release_data(src, (size_t)frames * in_fb);
	sink_commit_buffer(snk, (size_t)frames * out_fb);
	return 0;
}

static int sa_mod_reset(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);

	if (cd) {
		cd->in_fill = 0;
		cd->out_read = 0;
		cd->out_avail = 0;
		steamaudio_backend.reset(mod);
	}
	return 0;
}

__cold static int sa_mod_free(struct processing_module *mod)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);

	steamaudio_backend.free(mod);
	if (cd)
		mod_free(mod, cd);
	return 0;
}

static int sa_mod_set_configuration(struct processing_module *mod,
					uint32_t config_id,
					enum module_cfg_fragment_position pos,
					uint32_t data_offset_size,
					const uint8_t *fragment,
					size_t fragment_size,
					uint8_t *response,
					size_t response_size)
{
	struct steamaudio_comp_data *cd = module_get_private_data(mod);

	(void)config_id;
	(void)pos;
	(void)data_offset_size;
	(void)response;
	(void)response_size;

	const uint8_t *payload = fragment;
	size_t payload_sz = fragment_size;

	/* Strip 32-byte SOF ABI header if present ("SOF\0" = 0x00464F53) */
	if (payload && payload_sz >= 32U + sizeof(struct steamaudio_params)) {
		uint32_t magic;
		memcpy(&magic, payload, sizeof(magic));
		if (magic == 0x00464F53U) {
			payload += 32U;
			payload_sz -= 32U;
		}
	}

	if (payload && payload_sz >= sizeof(struct steamaudio_params)) {
		memcpy(&cd->params, payload, sizeof(struct steamaudio_params));
		cd->enable = (cd->params.feature_mask != 0U);
		steamaudio_backend.update_params(mod);
		comp_info(mod->dev, "steamaudio: params updated mask=0x%x enable=%d",
			  cd->params.feature_mask, (int)cd->enable);
	}
	return 0;
}

static const struct module_interface steamaudio_interface = {
	.init = sa_mod_init,
	.prepare = sa_mod_prepare,
	.process = sa_mod_process,
	.set_configuration = sa_mod_set_configuration,
	.reset = sa_mod_reset,
	.free = sa_mod_free,
};

#if CONFIG_COMP_STEAMAUDIO_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("STEAMAUD", &steamaudio_interface, 1,
				  SOF_REG_UUID(steamaudio), 40);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_TR_CTX(steamaudio_tr, SOF_UUID(steamaudio_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(steamaudio_interface, steamaudio_uuid, steamaudio_tr);
SOF_MODULE_INIT(steamaudio, sys_comp_module_steamaudio_interface_init);

#endif
