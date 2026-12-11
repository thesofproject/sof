/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Google Resonance Audio spatializer module — SOF module_interface core.
 *
 * Single multi-channel input (1/2/4/6/8 ch) -> 2-channel binaural stereo output.
 * Accumulates interleaved PCM frames into normalized float [-1, 1], applies
 * staged IPC4 kcontrol pose/mode updates on the audio thread, and drains
 * stereo binaural output symmetrically via an output lookahead FIFO.
 */

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/codec_info.h>
#include <module/audio/source_api.h>
#include <module/audio/sink_api.h>
#include <sof/math/numbers.h>
#include <ipc/compress_params.h>
#include <rtos/init.h>
#include <rtos/string.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

#if CONFIG_IPC_MAJOR_4
#include <ipc4/base-config.h>
#include <ipc4/header.h>
#endif

#include "resonance_audio.h"

SOF_DEFINE_REG_UUID(resonance_audio);

LOG_MODULE_REGISTER(resonance_audio, CONFIG_SOF_LOG_LEVEL);

#define RESONANCE_S32_INV_SCALE	(1.0f / 2147483648.0f)
#define RESONANCE_S16_INV_SCALE	(1.0f / 32768.0f)
#define RESONANCE_S32_SCALE	2147483648.0f
#define RESONANCE_S16_SCALE	32768.0f

static void init_default_state(struct resonance_comp_data *cd)
{
	cd->enabled = true;
	cd->speaker_mode = false;
	cd->room_enable = IS_ENABLED(CONFIG_RESONANCE_AUDIO_ROOM_REVERB);
	cd->mode_override = RESONANCE_INPUT_MODE_AUTO;
	cd->master_volume = 1.0f;
	cd->head_pos[0] = 0.0f;
	cd->head_pos[1] = 0.0f;
	cd->head_pos[2] = 0.0f;
	cd->head_quat[0] = 0.0f;
	cd->head_quat[1] = 0.0f;
	cd->head_quat[2] = 0.0f;
	cd->head_quat[3] = 1.0f;
}

__cold static int resonance_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct resonance_comp_data *cd;
	int ret = 0;

	assert_can_be_cold();
	comp_info(dev, "resonance_audio: init");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;
	cd->backend = &resonance_backend;
	init_default_state(cd);

	/* Pin 0: multi-ch PCM audio; Pin 1: optional compressed mmap spatial metadata. */
	mod->max_sources = 2;

	if (cd->backend->init) {
		resonance_audio_backend_enter(mod);
		ret = cd->backend->init(mod);
		resonance_audio_backend_exit(mod);
		if (ret) {
			comp_err(dev, "resonance_audio: backend init failed %d", ret);
			mod_free(mod, cd);
			return ret;
		}
	}

	return 0;
}

static bool is_valid_in_channels(int ch)
{
	return ch == 1 || ch == 2 || ch == 4 || ch == 6 || ch == 8;
}

static bool is_finite_f32(float v)
{
	uint32_t bits;

	memcpy(&bits, &v, sizeof(bits));
	return (bits & 0x7f800000U) != 0x7f800000U;
}

static void resonance_resolve_sources(struct sof_source **sources, int num_of_sources,
				      int *audio_idx, int *meta_idx)
{
	int i;

	*audio_idx = -1;
	*meta_idx = -1;

	for (i = 0; i < num_of_sources; i++) {
#if CONFIG_IPC_MAJOR_4
		uint32_t q = IPC4_SINK_QUEUE_ID(source_get_id(sources[i]));

		if (q == 1 && *meta_idx < 0)
			*meta_idx = i;
		else if (*audio_idx < 0)
			*audio_idx = i;
		else if (*meta_idx < 0)
			*meta_idx = i;
#else
		if (*audio_idx < 0)
			*audio_idx = i;
		else if (*meta_idx < 0)
			*meta_idx = i;
#endif
	}
}

static uint32_t resonance_effective_mode(int in_ch, uint32_t mode_override)
{
	if (mode_override <= RESONANCE_INPUT_MODE_MAX)
		return mode_override;

	switch (in_ch) {
	case 1:
		return 0U; /* RESONANCE_MODE_MONO */
	case 2:
		return 1U; /* RESONANCE_MODE_STEREO */
	case 4:
		return 4U; /* RESONANCE_MODE_FOA_AMBIX */
	case 6:
		return 2U; /* RESONANCE_MODE_SURROUND_51 */
	case 8:
		return 3U; /* RESONANCE_MODE_SURROUND_71 */
	default:
		return RESONANCE_INPUT_MODE_AUTO;
	}
}

#if CONFIG_IPC_MAJOR_4
static bool is_sequential_slot_chmap(uint32_t ch_map, int in_ch)
{
	int c;

	for (c = 0; c < in_ch; c++) {
		if (((ch_map >> (c * 4)) & 0xFU) != (uint32_t)c)
			return false;
	}
	return true;
}

static int find_chmap_slot(uint32_t ch_map, int in_ch, uint8_t target, uint8_t alt)
{
	int c;

	for (c = 0; c < in_ch; c++) {
		if (((ch_map >> (c * 4)) & 0xFU) == target)
			return c;
	}
	if (alt != CHANNEL_INVALID) {
		for (c = 0; c < in_ch; c++) {
			if (((ch_map >> (c * 4)) & 0xFU) == alt)
				return c;
		}
	}
	return -1;
}
#endif

static int resonance_setup_in_chmap(struct processing_module *mod,
				    struct resonance_comp_data *cd, int in_ch)
{
	int c;

	for (c = 0; c < in_ch; c++)
		cd->in_perm[c] = (uint8_t)c;
	cd->in_identity_map = true;

	/* AmbiX 4-channel ACN/SN3D does not follow speaker-position channel maps. */
	if (resonance_effective_mode(in_ch, cd->mode_override) == RESONANCE_INPUT_MODE_MAX)
		return 0;

#if CONFIG_IPC_MAJOR_4
	{
		const struct ipc4_audio_format *fmt0 =
			(mod->priv.cfg.nb_input_pins > 0 && mod->priv.cfg.input_pins) ?
			&mod->priv.cfg.input_pins[0].audio_fmt :
			&mod->priv.cfg.base_cfg.audio_fmt;
		uint32_t ch_map = fmt0->ch_map;

		if (fmt0->channels_count != (uint32_t)in_ch ||
		    ch_map == 0 || ch_map == 0xFFFFFFFFU ||
		    is_sequential_slot_chmap(ch_map, in_ch))
			return 0;

		static const uint8_t want_2ch[2] = { CHANNEL_LEFT, CHANNEL_RIGHT };
		static const uint8_t want_6ch[6] = {
			CHANNEL_LEFT, CHANNEL_RIGHT, CHANNEL_CENTER,
			CHANNEL_LFE, CHANNEL_LEFT_SURROUND, CHANNEL_RIGHT_SURROUND
		};
		static const uint8_t alt_6ch[6] = {
			CHANNEL_INVALID, CHANNEL_INVALID, CHANNEL_INVALID,
			CHANNEL_INVALID, CHANNEL_LEFT_SIDE, CHANNEL_RIGHT_SIDE
		};
		static const uint8_t want_8ch[8] = {
			CHANNEL_LEFT, CHANNEL_RIGHT, CHANNEL_CENTER, CHANNEL_LFE,
			CHANNEL_LEFT_SIDE, CHANNEL_RIGHT_SIDE,
			CHANNEL_LEFT_SURROUND, CHANNEL_RIGHT_SURROUND
		};
		uint32_t used_mask = 0;

		if (in_ch == 1) {
			uint8_t ch0 = ch_map & 0xFU;

			if (ch0 != CHANNEL_LEFT && ch0 != CHANNEL_CENTER &&
			    ch0 != CHANNEL_RIGHT) {
				comp_err(mod->dev,
					 "resonance_audio: unsupported mono ch_map 0x%08x",
					 ch_map);
				return -EINVAL;
			}
			cd->in_perm[0] = 0;
			return 0;
		}

		for (c = 0; c < in_ch; c++) {
			uint8_t want = (in_ch == 2) ? want_2ch[c] :
				       (in_ch == 6) ? want_6ch[c] : want_8ch[c];
			uint8_t alt = (in_ch == 6) ? alt_6ch[c] : CHANNEL_INVALID;
			int slot = find_chmap_slot(ch_map, in_ch, want, alt);

			if (slot < 0 || (used_mask & BIT(slot))) {
				comp_err(mod->dev,
					 "resonance_audio: unsupported ch_map 0x%08x for ch=%d",
					 ch_map, in_ch);
				return -EINVAL;
			}
			used_mask |= BIT(slot);
			cd->in_perm[c] = (uint8_t)slot;
			if (slot != c)
				cd->in_identity_map = false;
		}
	}
#else
	(void)mod;
#endif
	return 0;
}

static int resonance_configure_audio(struct processing_module *mod,
				     struct resonance_comp_data *cd,
				     struct sof_source *audio_src,
				     struct sof_sink *snk)
{
	struct comp_dev *dev = mod->dev;
	int in_rate = source_get_rate(audio_src);
	int out_rate = sink_get_rate(snk);
	int in_fmt = source_get_frm_fmt(audio_src);
	int out_fmt = sink_get_frm_fmt(snk);
	int in_ch = source_get_channels(audio_src);
	int out_ch = sink_get_channels(snk);
	int ret;

	if (!is_valid_in_channels(in_ch)) {
		comp_err(dev, "resonance_audio: unsupported input channels %d", in_ch);
		return -EINVAL;
	}
	if (out_ch != RESONANCE_OUT_CHANNELS) {
		comp_err(dev, "resonance_audio: output must be stereo (got %d)", out_ch);
		return -EINVAL;
	}
	if (in_rate != out_rate || (in_rate != 44100 && in_rate != 48000)) {
		comp_err(dev, "resonance_audio: unsupported rates in=%d out=%d",
			 in_rate, out_rate);
		return -EINVAL;
	}
	if (in_fmt != out_fmt ||
	    (in_fmt != SOF_IPC_FRAME_S16_LE && in_fmt != SOF_IPC_FRAME_S32_LE)) {
		comp_err(dev, "resonance_audio: unsupported formats in=%d out=%d",
			 in_fmt, out_fmt);
		return -EINVAL;
	}

	ret = resonance_setup_in_chmap(mod, cd, in_ch);
	if (ret)
		return ret;

	cd->sample_rate = in_rate;
	cd->in_channels = in_ch;
	cd->out_channels = out_ch;
	cd->block_frames = (in_rate == 48000) ?
		RESONANCE_BLOCK_FRAMES_48K : RESONANCE_BLOCK_FRAMES_DEFAULT;

	comp_info(dev, "resonance_audio: rate=%d in_ch=%d out_ch=%d block=%d",
		  cd->sample_rate, cd->in_channels, cd->out_channels,
		  cd->block_frames);

	if (cd->backend->configure) {
		resonance_audio_backend_enter(mod);
		ret = cd->backend->configure(mod, cd->sample_rate,
					     cd->block_frames, cd->in_channels,
					     cd->mode_override, cd->speaker_mode,
					     cd->room_enable, cd->master_volume);
		resonance_audio_backend_exit(mod);
		if (ret) {
			comp_err(dev, "resonance_audio: backend configure failed %d", ret);
			return ret;
		}
	}

	cd->buffered_in_frames = 0;
	memset(cd->out_fifo, 0,
	       (size_t)cd->block_frames * RESONANCE_OUT_CHANNELS * sizeof(float));
	cd->buffered_out_frames = cd->block_frames;
	cd->pose_dirty = false;
	cd->speaker_dirty = false;
	cd->room_dirty = false;
	cd->volume_dirty = false;
	cd->configured = true;
	return 0;
}

__cold static int resonance_prepare(struct processing_module *mod,
				    struct sof_source **sources, int num_of_sources,
				    struct sof_sink **sinks, int num_of_sinks)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int audio_idx, meta_idx;

	assert_can_be_cold();

	if (num_of_sources < 1 || num_of_sources > 2 || num_of_sinks != 1) {
		comp_err(dev, "resonance_audio: need 1 or 2 sources and 1 sink (got %d/%d)",
			 num_of_sources, num_of_sinks);
		return -EINVAL;
	}

	resonance_resolve_sources(sources, num_of_sources, &audio_idx, &meta_idx);

#if CONFIG_IPC_MAJOR_4
	if (meta_idx >= 0 && mod->priv.cfg.nb_input_pins > 1 && mod->priv.cfg.input_pins)
		ipc4_update_source_format(sources[meta_idx],
					  &mod->priv.cfg.input_pins[1].audio_fmt);
#endif

	cd->meta_buf_len = 0;

	if (audio_idx < 0) {
		/* Pin 1 metadata pipeline opened before Pin 0 audio; defer configure until bind. */
		cd->configured = false;
		return 0;
	}

	return resonance_configure_audio(mod, cd, sources[audio_idx], sinks[0]);
}

static void s32_to_float_interleaved(float *dst, const int32_t *src,
				     int n_frames, int channels,
				     const uint8_t *perm, bool identity)
{
	if (identity) {
		int total = n_frames * channels;
		int i;

		for (i = 0; i < total; i++)
			dst[i] = (float)src[i] * RESONANCE_S32_INV_SCALE;
		return;
	}

	for (int f = 0; f < n_frames; f++) {
		const int32_t *in_f = &src[f * channels];
		float *out_f = &dst[f * channels];

		for (int c = 0; c < channels; c++)
			out_f[c] = (float)in_f[perm[c]] * RESONANCE_S32_INV_SCALE;
	}
}

static void s16_to_float_interleaved(float *dst, const int16_t *src,
				     int n_frames, int channels,
				     const uint8_t *perm, bool identity)
{
	if (identity) {
		int total = n_frames * channels;
		int i;

		for (i = 0; i < total; i++)
			dst[i] = (float)src[i] * RESONANCE_S16_INV_SCALE;
		return;
	}

	for (int f = 0; f < n_frames; f++) {
		const int16_t *in_f = &src[f * channels];
		float *out_f = &dst[f * channels];

		for (int c = 0; c < channels; c++)
			out_f[c] = (float)in_f[perm[c]] * RESONANCE_S16_INV_SCALE;
	}
}

static void float_to_s32_interleaved(int32_t *dst, const float *src,
				     int n_frames, int channels)
{
	int total = n_frames * channels;
	int i;

	for (i = 0; i < total; i++) {
		float f = src[i] * RESONANCE_S32_SCALE;

		if (f >= 2147483520.0f)
			f = 2147483520.0f;
		else if (f < -2147483648.0f)
			f = -2147483648.0f;
		dst[i] = (int32_t)f;
	}
}

static void float_to_s16_interleaved(int16_t *dst, const float *src,
				     int n_frames, int channels)
{
	int total = n_frames * channels;
	int i;

	for (i = 0; i < total; i++) {
		float f = src[i] * RESONANCE_S16_SCALE;

		if (f > 32767.0f)
			f = 32767.0f;
		else if (f < -32768.0f)
			f = -32768.0f;
		dst[i] = (int16_t)f;
	}
}

static void bypass_folddown(const float *in, int in_ch, float *out, int n_frames)
{
	int f;

	for (f = 0; f < n_frames; f++) {
		const float *s = &in[f * in_ch];
		float *d = &out[f * RESONANCE_OUT_CHANNELS];

		if (in_ch == 1) {
			d[0] = s[0];
			d[1] = s[0];
		} else {
			d[0] = s[0];
			d[1] = s[1];
		}
	}
}

static void flush_pending_controls(struct processing_module *mod,
				   struct resonance_comp_data *cd)
{
	if (cd->pose_dirty) {
		cd->pose_dirty = false;
		if (cd->backend->set_pose)
			cd->backend->set_pose(mod, cd->head_pos, cd->head_quat);
	}
	if (cd->speaker_dirty) {
		cd->speaker_dirty = false;
		if (cd->backend->set_speaker_mode)
			cd->backend->set_speaker_mode(mod, cd->speaker_mode);
	}
	if (cd->room_dirty) {
		cd->room_dirty = false;
		if (cd->backend->set_room_enable)
			cd->backend->set_room_enable(mod, cd->room_enable);
	}
	if (cd->volume_dirty) {
		cd->volume_dirty = false;
		if (cd->backend->set_volume)
			cd->backend->set_volume(mod, cd->master_volume);
	}
}

static int resonance_apply_pose_cfg(struct processing_module *mod,
				    struct resonance_comp_data *cd,
				    const uint8_t *data, size_t size)
{
	struct sof_resonance_pose_cfg cfg;
	int i;

	if (size < sizeof(cfg)) {
		comp_err(mod->dev, "resonance_audio: pose cfg too small (%zu < %zu)",
			 size, sizeof(cfg));
		return -EINVAL;
	}

	memcpy(&cfg, data, sizeof(cfg));
	if (cfg.magic != RESONANCE_POSE_CFG_MAGIC ||
	    cfg.version != RESONANCE_POSE_CFG_VERSION) {
		comp_err(mod->dev, "resonance_audio: invalid pose cfg magic/ver 0x%x/%u",
			 cfg.magic, cfg.version);
		return -EINVAL;
	}

	for (i = 0; i < 3; i++) {
		if (!is_finite_f32(cfg.head_pos[i]))
			return -EINVAL;
	}
	for (i = 0; i < 4; i++) {
		if (!is_finite_f32(cfg.head_quat[i]))
			return -EINVAL;
	}
	if (!is_finite_f32(cfg.master_volume))
		return -EINVAL;

	memcpy(cd->head_pos, cfg.head_pos, sizeof(cd->head_pos));
	memcpy(cd->head_quat, cfg.head_quat, sizeof(cd->head_quat));
	cd->pose_dirty = true;

	if (cfg.master_volume > 0.0f) {
		cd->master_volume = cfg.master_volume;
		cd->volume_dirty = true;
	}

	cd->speaker_mode = (cfg.flags & BIT(0)) != 0;
	cd->speaker_dirty = true;
	cd->room_enable = (cfg.flags & BIT(1)) != 0;
	cd->room_dirty = true;
	cd->enabled = (cfg.flags & BIT(2)) != 0;

	if (cfg.input_mode <= RESONANCE_INPUT_MODE_MAX ||
	    cfg.input_mode == RESONANCE_INPUT_MODE_AUTO)
		cd->mode_override = cfg.input_mode;

	return 0;
}

static void resonance_apply_dma_frame(struct processing_module *mod,
				      struct resonance_comp_data *cd,
				      const uint8_t *pkt)
{
	struct sof_resonance_pose_dma_frame frame;

	memcpy(&frame, pkt, sizeof(frame));
	if (frame.cfg.magic != RESONANCE_POSE_CFG_MAGIC ||
	    frame.cfg.version != RESONANCE_POSE_CFG_VERSION ||
	    frame.seq == 0 || frame.seq == cd->dma_last_seq)
		return;

	if (frame.checksum != 0 &&
	    frame.checksum != resonance_pose_dma_checksum(&frame))
		return;

	if (resonance_apply_pose_cfg(mod, cd, (const uint8_t *)&frame.cfg,
				     sizeof(frame.cfg)) == 0) {
		cd->dma_last_seq = frame.seq;
		cd->dma_last_ts_us = frame.timestamp_us;
		cd->dma_pkt_count++;
		if (cd->dma_pkt_count == 1)
			comp_info(mod->dev,
				  "resonance_audio: DMA pose stream active (seq=%u)",
				  frame.seq);
	}
}

static void resonance_consume_meta_bytes(struct processing_module *mod,
					 struct resonance_comp_data *cd,
					 const uint8_t *data, size_t len)
{
	size_t pos = 0;

	while (pos < len) {
		if (cd->meta_buf_len > 0) {
			size_t need = RESONANCE_DMA_PACKET_BYTES - cd->meta_buf_len;
			size_t take = MIN(len - pos, need);

			memcpy(&cd->meta_buf[cd->meta_buf_len], &data[pos], take);
			cd->meta_buf_len += take;
			pos += take;

			if (cd->meta_buf_len >= 4) {
				uint32_t m;

				memcpy(&m, cd->meta_buf, sizeof(m));
				if (m != RESONANCE_POSE_CFG_MAGIC) {
					if (cd->meta_buf_len > 4)
						memmove(cd->meta_buf,
							&cd->meta_buf[4],
							cd->meta_buf_len - 4);
					cd->meta_buf_len -= 4;
					continue;
				}
			}

			if (cd->meta_buf_len == RESONANCE_DMA_PACKET_BYTES) {
				resonance_apply_dma_frame(mod, cd, cd->meta_buf);
				cd->meta_buf_len = 0;
			}
			continue;
		}

		if (len - pos >= 4) {
			uint32_t m;

			memcpy(&m, &data[pos], sizeof(m));
			if (m != RESONANCE_POSE_CFG_MAGIC) {
				pos += 4;
				continue;
			}

			if (len - pos >= RESONANCE_DMA_PACKET_BYTES) {
				resonance_apply_dma_frame(mod, cd, &data[pos]);
				pos += RESONANCE_DMA_PACKET_BYTES;
				continue;
			}
		}

		{
			size_t rem = len - pos;

			memcpy(cd->meta_buf, &data[pos], rem);
			cd->meta_buf_len = rem;
			break;
		}
	}
}

static void resonance_drain_metadata_source(struct processing_module *mod,
					    struct resonance_comp_data *cd,
					    struct sof_source *meta)
{
	size_t avail = source_get_data_available(meta);

	while (avail > 0) {
		size_t chunk = MIN(avail, (size_t)(RESONANCE_DMA_PACKET_BYTES * 4));
		const void *data_ptr = NULL;
		const void *buf_start = NULL;
		const uint8_t *buf_end;
		const uint8_t *r_ptr;
		size_t buf_bytes = 0;
		size_t rem;

		if (source_get_data(meta, chunk, &data_ptr, &buf_start, &buf_bytes))
			break;

		buf_end = (const uint8_t *)buf_start + buf_bytes;
		r_ptr = (const uint8_t *)data_ptr;
		rem = chunk;

		while (rem > 0) {
			size_t contiguous = (size_t)(buf_end - r_ptr);
			size_t span = MIN(rem, contiguous);

			if (!span)
				break;

			resonance_consume_meta_bytes(mod, cd, r_ptr, span);
			rem -= span;
			r_ptr += span;
			if (r_ptr >= buf_end)
				r_ptr = (const uint8_t *)buf_start;
		}

		source_release_data(meta, chunk);
		avail -= chunk;
	}
}

static bool resonance_is_ready_to_process(struct processing_module *mod,
					  struct sof_source **sources,
					  int num_of_sources,
					  struct sof_sink **sinks,
					  int num_of_sinks)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	int audio_idx, meta_idx;

	if (!cd || num_of_sources < 1 || num_of_sinks < 1)
		return false;

	resonance_resolve_sources(sources, num_of_sources, &audio_idx, &meta_idx);
	(void)meta_idx;

	if (audio_idx < 0)
		return false;

	if (!cd->configured) {
		if (resonance_configure_audio(mod, cd, sources[audio_idx], sinks[0]))
			return false;
	}

	/* Pin 1 metadata is optional; never block Pin 0 audio waiting for metadata. */
	return source_get_data_available(sources[audio_idx]) >=
	       source_get_min_available(sources[audio_idx]) &&
	       sink_get_free_size(sinks[0]) >= sink_get_min_free_space(sinks[0]);
}

static int resonance_process(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	struct sof_source *src;
	struct sof_sink *snk;
	enum sof_ipc_frame fmt;
	size_t sample_bytes;
	size_t in_frame_bytes;
	size_t out_frame_bytes;
	int avail, free_frames, n;
	size_t in_nbytes, out_nbytes, src_bytes, snk_bytes;
	struct cir_buf_source source_buf;
	struct cir_buf_sink sink_buf;
	int audio_idx, meta_idx, ret, drain;

	if (num_of_sources < 1 || num_of_sinks < 1)
		return 0;

	resonance_resolve_sources(sources, num_of_sources, &audio_idx, &meta_idx);
	if (meta_idx >= 0)
		resonance_drain_metadata_source(mod, cd, sources[meta_idx]);

	if (audio_idx < 0 || !cd->configured)
		return 0;

	src = sources[audio_idx];
	snk = sinks[0];
	fmt = source_get_frm_fmt(src);
	sample_bytes = (fmt == SOF_IPC_FRAME_S16_LE) ? sizeof(int16_t) : sizeof(int32_t);
	in_frame_bytes = source_get_frame_bytes(src);
	out_frame_bytes = sink_get_frame_bytes(snk);
	avail = (int)source_get_data_frames_available(src);
	free_frames = (int)sink_get_free_frames(snk);
	n = MIN(avail, free_frames);

	if (n <= 0)
		return 0;

	int max_blocks = (RESONANCE_FIFO_FRAMES - cd->buffered_out_frames) / cd->block_frames;
	int max_total_in = max_blocks * cd->block_frames + (cd->block_frames - 1);
	int max_in_fifo = RESONANCE_FIFO_FRAMES - cd->buffered_in_frames;
	int max_for_out = MAX(max_total_in - cd->buffered_in_frames, 0);

	n = MIN(n, MIN(max_in_fifo, max_for_out));
	if (n <= 0)
		return 0;

	in_nbytes = (size_t)n * in_frame_bytes;
	out_nbytes = (size_t)n * out_frame_bytes;

	ret = source_get_data(src, in_nbytes, &source_buf.ptr,
			      &source_buf.buf_start, &src_bytes);
	if (ret)
		return ret;
	source_buf.buf_end = (const char *)source_buf.buf_start + src_bytes;

	ret = sink_get_buffer(snk, out_nbytes, &sink_buf.ptr,
			      &sink_buf.buf_start, &snk_bytes);
	if (ret) {
		source_release_data(src, 0);
		return ret;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + snk_bytes;

	{
		size_t remaining = (size_t)n;
		size_t offset = (size_t)cd->buffered_in_frames;
		const void *r_ptr = source_buf.ptr;

		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(r_ptr, source_buf.buf_end,
								   sample_bytes, cd->in_channels);
			size_t f = MIN(remaining, fmax);
			float *dst = &cd->in_buf[offset * cd->in_channels];

			if (fmt == SOF_IPC_FRAME_S32_LE)
				s32_to_float_interleaved(dst, r_ptr, (int)f, cd->in_channels,
							 cd->in_perm, cd->in_identity_map);
			else
				s16_to_float_interleaved(dst, r_ptr, (int)f, cd->in_channels,
							 cd->in_perm, cd->in_identity_map);

			remaining -= f;
			offset += f;
			r_ptr = source_cir_buf_wrap((const char *)r_ptr + f * in_frame_bytes,
						    source_buf.buf_start, source_buf.buf_end);
		}
	}

	source_release_data(src, in_nbytes);
	cd->buffered_in_frames += n;

	resonance_audio_backend_enter(mod);
	flush_pending_controls(mod, cd);

	while (cd->buffered_in_frames >= cd->block_frames &&
	       cd->buffered_out_frames + cd->block_frames <= RESONANCE_FIFO_FRAMES) {
		int bs = cd->block_frames;
		float *out_dst = &cd->out_fifo[cd->buffered_out_frames * RESONANCE_OUT_CHANNELS];

		if (cd->enabled && cd->backend->process) {
			ret = cd->backend->process(mod, cd->in_buf, cd->in_channels,
						   out_dst, bs);
			if (ret) {
				comp_err(mod->dev, "resonance_audio: process err %d", ret);
				bypass_folddown(cd->in_buf, cd->in_channels, out_dst, bs);
			}
		} else {
			bypass_folddown(cd->in_buf, cd->in_channels, out_dst, bs);
		}

		cd->buffered_out_frames += bs;
		cd->buffered_in_frames -= bs;

		if (cd->buffered_in_frames > 0) {
			memmove(cd->in_buf,
				&cd->in_buf[bs * cd->in_channels],
				(size_t)cd->buffered_in_frames * cd->in_channels * sizeof(float));
		}
	}
	resonance_audio_backend_exit(mod);

	drain = MIN(n, cd->buffered_out_frames);
	if (drain > 0) {
		size_t remaining = (size_t)drain;
		size_t offset = 0;
		void *w_ptr = sink_buf.ptr;

		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(w_ptr, sink_buf.buf_end,
								   sample_bytes,
								   RESONANCE_OUT_CHANNELS);
			size_t f = MIN(remaining, fmax);
			const float *src_f = &cd->out_fifo[offset * RESONANCE_OUT_CHANNELS];

			if (fmt == SOF_IPC_FRAME_S32_LE)
				float_to_s32_interleaved(w_ptr, src_f, (int)f,
							 RESONANCE_OUT_CHANNELS);
			else
				float_to_s16_interleaved(w_ptr, src_f, (int)f,
							 RESONANCE_OUT_CHANNELS);

			remaining -= f;
			offset += f;
			w_ptr = cir_buf_wrap((char *)w_ptr + f * out_frame_bytes,
					     sink_buf.buf_start, sink_buf.buf_end);
		}

		cd->buffered_out_frames -= drain;
		if (cd->buffered_out_frames > 0) {
			memmove(cd->out_fifo,
				&cd->out_fifo[drain * RESONANCE_OUT_CHANNELS],
				(size_t)cd->buffered_out_frames * RESONANCE_OUT_CHANNELS *
				sizeof(float));
		}
	}

	if (drain < n) {
		size_t remaining = (size_t)(n - drain);
		void *w_ptr = (char *)sink_buf.ptr + (size_t)drain * out_frame_bytes;

		w_ptr = cir_buf_wrap(w_ptr, sink_buf.buf_start, sink_buf.buf_end);
		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(w_ptr, sink_buf.buf_end,
								   sample_bytes,
								   RESONANCE_OUT_CHANNELS);
			size_t f = MIN(remaining, fmax);

			memset(w_ptr, 0, f * out_frame_bytes);
			remaining -= f;
			w_ptr = cir_buf_wrap((char *)w_ptr + f * out_frame_bytes,
					     sink_buf.buf_start, sink_buf.buf_end);
		}
	}

	sink_commit_buffer(snk, out_nbytes);
	return 0;
}

static int resonance_apply_switch_ctl(struct processing_module *mod,
				      struct resonance_comp_data *cd,
				      uint32_t id, uint32_t val)
{
	switch (id) {
	case RESONANCE_CTL_ID_ENABLE:
		cd->enabled = (val != 0);
		return 0;
	case RESONANCE_CTL_ID_SPEAKER_MODE:
		cd->speaker_mode = (val != 0);
		cd->speaker_dirty = true;
		return 0;
	case RESONANCE_CTL_ID_ROOM_ENABLE:
		cd->room_enable = (val != 0);
		cd->room_dirty = true;
		return 0;
	default:
		comp_err(mod->dev, "resonance_audio: unknown switch ctl %u", id);
		return -EINVAL;
	}
}

static int resonance_set_config(struct processing_module *mod, uint32_t param_id,
				enum module_cfg_fragment_position pos,
				uint32_t data_offset_size,
				const uint8_t *fragment, size_t fragment_size,
				uint8_t *response, size_t response_size)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	(void)data_offset_size;
	(void)response;
	(void)response_size;

	if (pos != MODULE_CFG_FRAGMENT_SINGLE) {
		comp_err(dev, "resonance_audio: fragmented config unsupported");
		return -EINVAL;
	}

#if CONFIG_IPC_MAJOR_4
	if (param_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		const struct sof_ipc4_control_msg_payload *ctl =
			(const struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(*ctl) + sizeof(struct sof_ipc4_ctrl_value_chan) ||
		    ctl->num_elems != RESONANCE_CTL_NUM_ELEMS) {
			comp_err(dev, "resonance_audio: bad switch payload size %zu",
				 fragment_size);
			return -EINVAL;
		}
		return resonance_apply_switch_ctl(mod, cd, ctl->id, ctl->chanv[0].value);
	}

	if (param_id == SOF_IPC4_BYTES_CONTROL_PARAM_ID) {
		const struct sof_ipc4_control_msg_payload *ctl =
			(const struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(*ctl) ||
		    fragment_size < sizeof(*ctl) + ctl->num_elems) {
			comp_err(dev, "resonance_audio: bad bytes payload size %zu",
				 fragment_size);
			return -EINVAL;
		}
		return resonance_apply_pose_cfg(mod, cd, ctl->data, ctl->num_elems);
	}
#endif

	return resonance_apply_pose_cfg(mod, cd, fragment, fragment_size);
}

static int resonance_get_config(struct processing_module *mod, uint32_t config_id,
				uint32_t *data_offset_size, uint8_t *fragment,
				size_t fragment_size)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

#if CONFIG_IPC_MAJOR_4
	if (config_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		struct sof_ipc4_control_msg_payload *ctl =
			(struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(*ctl) + sizeof(struct sof_ipc4_ctrl_value_chan))
			return -EINVAL;

		switch (ctl->id) {
		case RESONANCE_CTL_ID_ENABLE:
			ctl->chanv[0].value = cd->enabled ? 1 : 0;
			break;
		case RESONANCE_CTL_ID_SPEAKER_MODE:
			ctl->chanv[0].value = cd->speaker_mode ? 1 : 0;
			break;
		case RESONANCE_CTL_ID_ROOM_ENABLE:
			ctl->chanv[0].value = cd->room_enable ? 1 : 0;
			break;
		default:
			return -EINVAL;
		}
		ctl->num_elems = RESONANCE_CTL_NUM_ELEMS;
		ctl->chanv[0].channel = 0;
		*data_offset_size = sizeof(*ctl) + sizeof(struct sof_ipc4_ctrl_value_chan);
		return 0;
	}

	if (config_id == SOF_IPC4_BYTES_CONTROL_PARAM_ID) {
		struct sof_ipc4_control_msg_payload *ctl =
			(struct sof_ipc4_control_msg_payload *)fragment;
		struct sof_resonance_pose_cfg cfg = {
			.magic = RESONANCE_POSE_CFG_MAGIC,
			.version = RESONANCE_POSE_CFG_VERSION,
			.master_volume = cd->master_volume,
			.input_mode = cd->mode_override,
			.flags = (cd->speaker_mode ? BIT(0) : 0) |
				 (cd->room_enable ? BIT(1) : 0) |
				 (cd->enabled ? BIT(2) : 0),
		};

		if (fragment_size < sizeof(*ctl) + sizeof(cfg))
			return -EINVAL;

		memcpy(cfg.head_pos, cd->head_pos, sizeof(cfg.head_pos));
		memcpy(cfg.head_quat, cd->head_quat, sizeof(cfg.head_quat));
		memcpy(ctl->data, &cfg, sizeof(cfg));
		ctl->num_elems = sizeof(cfg);
		*data_offset_size = sizeof(*ctl) + sizeof(cfg);
		return 0;
	}
#endif

	(void)cd;
	(void)config_id;
	(void)data_offset_size;
	(void)fragment;
	(void)fragment_size;
	return -EINVAL;
}

static int resonance_bind(struct processing_module *mod,
			  const struct bind_info *bind_data)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	if (cd && bind_data->bind_type == COMP_BIND_TYPE_SOURCE) {
#if CONFIG_IPC_MAJOR_4
		if (bind_data->ipc4_data &&
		    bind_data->ipc4_data->extension.r.dst_queue == 1)
			cd->meta_buf_len = 0;
#endif
	}
	return 0;
}

static int resonance_unbind(struct processing_module *mod,
			    const struct bind_info *unbind_data)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	if (cd && unbind_data->bind_type == COMP_BIND_TYPE_SOURCE) {
#if CONFIG_IPC_MAJOR_4
		if (unbind_data->ipc4_data &&
		    unbind_data->ipc4_data->extension.r.dst_queue == 1)
			cd->meta_buf_len = 0;
#endif
	}
	return 0;
}

static int resonance_reset(struct processing_module *mod)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);
	int ret = 0;

	comp_dbg(mod->dev, "resonance_audio: reset");
	cd->buffered_in_frames = 0;
	cd->meta_buf_len = 0;
	memset(cd->out_fifo, 0,
	       (size_t)cd->block_frames * RESONANCE_OUT_CHANNELS * sizeof(float));
	cd->buffered_out_frames = cd->block_frames;

	if (cd->backend->reset) {
		resonance_audio_backend_enter(mod);
		ret = cd->backend->reset(mod);
		resonance_audio_backend_exit(mod);
	}
	return ret;
}

__cold static int resonance_free(struct processing_module *mod)
{
	struct resonance_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();
	comp_dbg(mod->dev, "resonance_audio: free");

	if (cd && cd->backend && cd->backend->free) {
		resonance_audio_backend_enter(mod);
		cd->backend->free(mod);
		resonance_audio_backend_exit(mod);
	}

	mod_free(mod, cd);
	return 0;
}

static const struct module_interface resonance_audio_interface = {
	.init                = resonance_init,
	.prepare             = resonance_prepare,
	.is_ready_to_process = resonance_is_ready_to_process,
	.process             = resonance_process,
	.bind                = resonance_bind,
	.unbind              = resonance_unbind,
	.set_configuration   = resonance_set_config,
	.get_configuration   = resonance_get_config,
	.reset               = resonance_reset,
	.free                = resonance_free,
};

static const uint32_t resonance_audio_codec_info_items[]
#if CONFIG_COMP_RESONANCE_AUDIO_MODULE
	__section(SOF_CODEC_INFO_SECTION) __used
#endif
	= {
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_PCM, SOF_IPC_STREAM_PLAYBACK),
	SOF_CODEC_INFO_ITEM(SND_AUDIOCODEC_BESPOKE, SOF_IPC_STREAM_PLAYBACK),
};

#if CONFIG_COMP_RESONANCE_AUDIO_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("RESAUD", &resonance_audio_interface, 1,
				  SOF_REG_UUID(resonance_audio), 40);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_TR_CTX(resonance_audio_tr, SOF_UUID(resonance_audio_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(resonance_audio_interface, resonance_audio_uuid, resonance_audio_tr);

static __maybe_unused void sys_comp_resonance_audio_init(void)
{
	sys_comp_module_resonance_audio_interface_init();
	sof_codec_info_add_items(&resonance_audio_interface,
				 resonance_audio_codec_info_items,
				 ARRAY_SIZE(resonance_audio_codec_info_items));
}

SOF_MODULE_INIT(resonance_audio, sys_comp_resonance_audio_init);

#endif
