// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Opus per-codec encoder implementation for ffmpeg_dec (native libavcodec CELT/PVQ + Ogg).

#include <sof/audio/module_adapter/module/generic.h>
#include <ipc/compress_params.h>
#include <rtos/string.h>
#include <errno.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/samplefmt.h>
#include "ffmpeg_dec.h"
#include "ffmpeg_dec-convert.h"
#include "ffmpeg_dec-ogg.h"

LOG_MODULE_DECLARE(ffmpeg_dec, CONFIG_SOF_LOG_LEVEL);

#define OPUS_ENC_SAMPLE_RATE		48000
#define OPUS_ENC_DEFAULT_STEREO_BITRATE	128000
#define OPUS_ENC_DEFAULT_MONO_BITRATE	64000
#define OPUS_ENC_OGG_SERIAL		0x534f4601U

static const uint8_t opus_canon_tags[] = {
	'O', 'p', 'u', 's', 'T', 'a', 'g', 's',
	0x03, 0x00, 0x00, 0x00,
	'S', 'O', 'F',
	0x00, 0x00, 0x00, 0x00,
};

struct ffmpeg_enc_opus_data {
	const AVCodec *codec;
	AVCodecContext *avctx;
	AVPacket *pkt;
	AVFrame *frame;
	uint8_t *page_buf;
	size_t page_cap;
	uint32_t page_seq;
	uint64_t granule_pos;
	bool header_sent;
	uint32_t enc_channels;
};

/* Compute 48 kHz sample duration encoded inside one Opus packet per RFC 6716 Section 3.1. */
static uint32_t opus_packet_samples(const uint8_t *pkt, size_t len, int fallback)
{
	static const uint16_t silk_dur[4] = { 480, 960, 1920, 2880 };
	static const uint16_t celt_dur[4] = { 120, 240, 480, 960 };
	uint8_t toc, cfg, code;
	uint32_t frame_samples, frames = 1;

	if (!pkt || len < 1) {
		return fallback > 0 ? (uint32_t)fallback : 960;
	}

	toc = pkt[0];
	cfg = toc >> 3;
	code = toc & 0x03;

	/* Map TOC config field to per-frame 48 kHz samples across SILK/Hybrid/CELT modes. */
	if (cfg < 12) {
		frame_samples = silk_dur[cfg & 0x03];
	} else if (cfg < 16) {
		frame_samples = (cfg & 0x01) ? 960 : 480;
	} else {
		frame_samples = celt_dur[cfg & 0x03];
	}

	/* Decode RFC 6716 frame packing code (0: 1 frame, 1/2: 2 frames, 3: M in byte 1). */
	if (code == 1 || code == 2) {
		frames = 2;
	} else if (code == 3 && len >= 2) {
		frames = pkt[1] & 0x3f;
	}

	if (!frames) {
		frames = 1;
	}

	return frames * frame_samples;
}

/* Convert 2-channel interleaved SOF PCM into mono AV_SAMPLE_FMT_FLTP (L+R)/2. */
static int opus_pcm_stereo_to_fltp_mono(const uint8_t *in, float *dst,
					int src_fmt, int nb_samples)
{
	/* Average left and right channels per sample in normalized [-1.0, 1.0) float. */
	for (int i = 0; i < nb_samples; i++) {
		float l, r;

		switch (src_fmt) {
		case SOF_IPC_FRAME_S16_LE: {
			const int16_t *p = (const int16_t *)in;

			l = Q_CONVERT_QTOF(p[i * 2], 15);
			r = Q_CONVERT_QTOF(p[i * 2 + 1], 15);
			break;
		}
		case SOF_IPC_FRAME_S24_4LE: {
			const int32_t *p = (const int32_t *)in;

			l = Q_CONVERT_QTOF(sign_extend_s24(p[i * 2]), 23);
			r = Q_CONVERT_QTOF(sign_extend_s24(p[i * 2 + 1]), 23);
			break;
		}
		case SOF_IPC_FRAME_S32_LE: {
			const int32_t *p = (const int32_t *)in;

			l = Q_CONVERT_QTOF(p[i * 2], 31);
			r = Q_CONVERT_QTOF(p[i * 2 + 1], 31);
			break;
		}
		default:
			return -EINVAL;
		}
		dst[i] = 0.5f * (l + r);
	}

	return 0;
}

static int ffmpeg_enc_opus_validate_params(struct processing_module *mod,
					   const struct snd_codec *codec_params)
{
	struct comp_dev *dev = mod->dev;

	if (codec_params->sample_rate != 0 &&
	    codec_params->sample_rate != OPUS_ENC_SAMPLE_RATE) {
		comp_err(dev, "unsupported Opus sample rate %u (must be 48000)",
			 codec_params->sample_rate);
		return -ENOTSUP;
	}

	/*
	 * Accept UNDEFINED (0), RAW stream format flags, and the ALSA
	 * SNDRV_PCM_FORMAT_S16_LE (2) / S24_LE (6) / S32_LE (10) values
	 * that tinycompress crecord places in codec.format via -F. Output is
	 * always encapsulated in Ogg Opus pages (OpusHead + OpusTags + audio).
	 */
	if (codec_params->format != SND_AUDIOSTREAMFORMAT_UNDEFINED &&
	    codec_params->format != SND_AUDIOSTREAMFORMAT_RAW &&
	    codec_params->format != 2 &&
	    codec_params->format != 6 &&
	    codec_params->format != 10) {
		comp_err(dev, "unsupported Opus stream format 0x%x",
			 codec_params->format);
		return -ENOTSUP;
	}

	return 0;
}

static int ffmpeg_enc_opus_init(struct processing_module *mod, struct ffmpeg_enc_data *e)
{
	struct comp_dev *dev = mod->dev;
	struct ffmpeg_enc_opus_data *opus;

	opus = mod_zalloc(mod, sizeof(*opus));
	if (!opus) {
		return -ENOMEM;
	}

	opus->codec = avcodec_find_encoder(AV_CODEC_ID_OPUS);
	if (!opus->codec) {
		comp_err(dev, "libavcodec Opus encoder not found");
		mod_free(mod, opus);
		return -ENODEV;
	}

	/* Allocate encoder context, packet/frame containers, and single-page scratch buffer. */
	opus->avctx = avcodec_alloc_context3(opus->codec);
	opus->pkt = av_packet_alloc();
	opus->frame = av_frame_alloc();
	opus->page_cap = 4096;
	opus->page_buf = mod_alloc(mod, opus->page_cap);
	if (!opus->avctx || !opus->pkt || !opus->frame || !opus->page_buf) {
		if (opus->page_buf) {
			mod_free(mod, opus->page_buf);
		}
		if (opus->frame) {
			av_frame_free(&opus->frame);
		}
		if (opus->pkt) {
			av_packet_free(&opus->pkt);
		}
		if (opus->avctx) {
			avcodec_free_context(&opus->avctx);
		}
		mod_free(mod, opus);
		return -ENOMEM;
	}

	e->codec_priv = opus;
	return 0;
}

static int ffmpeg_enc_opus_configure(struct processing_module *mod, struct ffmpeg_enc_data *e)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);
	struct ffmpeg_enc_opus_data *opus = e->codec_priv;
	struct comp_dev *dev = mod->dev;
	uint32_t enc_ch = e->req_channels ? e->req_channels : cd->out_channels;
	uint32_t enc_rate = e->req_rate ? e->req_rate : cd->out_rate;
	AVDictionary *opts = NULL;
	int ret;

	if (enc_rate != OPUS_ENC_SAMPLE_RATE || cd->out_rate != OPUS_ENC_SAMPLE_RATE) {
		comp_err(dev, "Opus encoder requires 48000 Hz (src %u, req %u)",
			 cd->out_rate, enc_rate);
		return -ENOTSUP;
	}

	/* Validate both source and encoded channel counts (downmix only handles 2ch->1ch). */
	if (enc_ch < 1 || enc_ch > 2 || cd->out_channels < 1 || cd->out_channels > 2) {
		comp_err(dev, "unsupported Opus channel count src %u enc %u",
			 cd->out_channels, enc_ch);
		return -ENOTSUP;
	}

	/* Recreate context on reconfigure since avcodec_open2() cannot re-open an open one. */
	if (avcodec_is_open(opus->avctx)) {
		avcodec_free_context(&opus->avctx);
		opus->avctx = avcodec_alloc_context3(opus->codec);
		if (!opus->avctx) {
			return -ENOMEM;
		}
	}

	opus->enc_channels = enc_ch;
	opus->avctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
	opus->avctx->sample_rate = OPUS_ENC_SAMPLE_RATE;
	if (enc_ch == 1) {
		opus->avctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
	} else {
		opus->avctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
	}

	if (e->req_bit_rate) {
		opus->avctx->bit_rate = (int64_t)e->req_bit_rate;
	} else {
		opus->avctx->bit_rate = enc_ch == 1 ?
			OPUS_ENC_DEFAULT_MONO_BITRATE : OPUS_ENC_DEFAULT_STEREO_BITRATE;
	}
	opus->avctx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
	opus->avctx->thread_count = 1;

	/*
	 * Limit lookahead to 10 ms (4 steps -> CELT_BLOCK_480 frames). Each
	 * step/frame reserves ~35 KiB of CeltFrame + ~8.5 KiB OpusPsyStep
	 * (~235 KiB total alongside DP rings/staging), fitting cleanly in
	 * both built-in DSP SRAM and the 640 KiB LLEXT capture topology heap.
	 */
	av_dict_set(&opts, "opus_delay", "10", 0);
	ret = avcodec_open2(opus->avctx, opus->codec, &opts);
	av_dict_free(&opts);
	if (ret < 0) {
		comp_err(dev, "avcodec_open2 (Opus) failed %d (heap_free=%zu lastfail=%zu)",
			 ret, ffmpeg_dec_heap_free(), ffmpeg_dec_heap_lastfail());
		return -EINVAL;
	}

	e->nb = opus->avctx->frame_size > 0 ? opus->avctx->frame_size : 120;
	opus->page_seq = 0;
	opus->granule_pos = 0;
	opus->header_sent = false;
	return 0;
}

/* Wrap one Opus header or audio packet in an Ogg page and stage for capture output. */
static void opus_stage_ogg_packet(struct processing_module *mod,
				  struct ffmpeg_enc_data *e,
				  struct ffmpeg_enc_opus_data *opus,
				  uint8_t flags, uint64_t granule,
				  const uint8_t *pkt, size_t pkt_len)
{
	int page_bytes;

	page_bytes = ffmpeg_dec_ogg_write_page(opus->page_buf, opus->page_cap,
					       OPUS_ENC_OGG_SERIAL,
					       opus->page_seq, flags, granule,
					       pkt, pkt_len);
	if (page_bytes > 0) {
		opus->page_seq++;
		ffmpeg_enc_stage_packet(mod, e, opus->page_buf, (size_t)page_bytes);
	} else {
		comp_warn(mod->dev, "Ogg page write failed (%d, pkt_len=%zu)",
			  page_bytes, pkt_len);
	}
}

static int ffmpeg_enc_opus_encode_frame(struct processing_module *mod, struct ffmpeg_enc_data *e)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);
	struct ffmpeg_enc_opus_data *opus = e->codec_priv;
	struct comp_dev *dev = mod->dev;
	int ret;

	if (!opus->header_sent && opus->avctx->extradata &&
	    opus->avctx->extradata_size >= 19) {
		/* Emit RFC 7845 OpusHead (BOS) and OpusTags pages before first audio page. */
		opus_stage_ogg_packet(mod, e, opus, 0x02, 0,
				      opus->avctx->extradata,
				      (size_t)opus->avctx->extradata_size);
		opus_stage_ogg_packet(mod, e, opus, 0x00, 0,
				      opus_canon_tags, sizeof(opus_canon_tags));
		opus->granule_pos = 0;
		opus->header_sent = true;
	}

	/* Allocate planar float input frame and convert (or downmix) capture PCM into it. */
	opus->frame->format = AV_SAMPLE_FMT_FLTP;
	opus->frame->nb_samples = e->nb;
	opus->frame->sample_rate = OPUS_ENC_SAMPLE_RATE;
	av_channel_layout_copy(&opus->frame->ch_layout, &opus->avctx->ch_layout);
	if (av_frame_get_buffer(opus->frame, 0) < 0) {
		return -ENOMEM;
	}

	if (cd->out_channels == 2 && opus->enc_channels == 1) {
		ret = opus_pcm_stereo_to_fltp_mono(e->pcm_in,
						   (float *)opus->frame->data[0],
						   e->src_fmt, e->nb);
	} else {
		ret = ffmpeg_dec_pcm_to_frame(e->pcm_in, opus->frame,
					      e->src_fmt, opus->enc_channels, e->nb);
	}
	if (ret < 0) {
		av_frame_unref(opus->frame);
		return ret;
	}

	ret = avcodec_send_frame(opus->avctx, opus->frame);
	av_frame_unref(opus->frame);
	if (ret < 0) {
		comp_err(dev, "avcodec_send_frame (Opus) failed %d", ret);
		return -EIO;
	}

	/* Drain encoded Opus packets and encapsulate each in a timestamped Ogg audio page. */
	while (ret >= 0) {
		ret = avcodec_receive_packet(opus->avctx, opus->pkt);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
			break;
		}
		if (ret < 0) {
			comp_err(dev, "avcodec_receive_packet (Opus) failed %d", ret);
			return -EIO;
		}
		if (opus->pkt->size > 0) {
			uint32_t dur = opus_packet_samples(opus->pkt->data,
							   (size_t)opus->pkt->size,
							   (int)opus->pkt->duration);
			opus->granule_pos += dur;
			opus_stage_ogg_packet(mod, e, opus, 0x00, opus->granule_pos,
					      opus->pkt->data,
					      (size_t)opus->pkt->size);
		}
		av_packet_unref(opus->pkt);
		ret = 0;
	}

	return 0;
}

static void ffmpeg_enc_opus_reset(struct processing_module *mod, struct ffmpeg_enc_data *e)
{
	struct ffmpeg_enc_opus_data *opus = e->codec_priv;

	(void)mod;
	if (!opus) {
		return;
	}

	if (opus->frame) {
		av_frame_unref(opus->frame);
	}
	if (opus->pkt) {
		av_packet_unref(opus->pkt);
	}
	opus->page_seq = 0;
	opus->granule_pos = 0;
	opus->header_sent = false;
}

static void ffmpeg_enc_opus_free(struct processing_module *mod, struct ffmpeg_enc_data *e)
{
	struct ffmpeg_enc_opus_data *opus = e->codec_priv;

	if (!opus) {
		return;
	}

	if (opus->page_buf) {
		mod_free(mod, opus->page_buf);
	}
	if (opus->frame) {
		av_frame_free(&opus->frame);
	}
	if (opus->pkt) {
		av_packet_free(&opus->pkt);
	}
	if (opus->avctx) {
		avcodec_free_context(&opus->avctx);
	}
	mod_free(mod, opus);
	e->codec_priv = NULL;
}

const struct ffmpeg_enc_codec_ops ffmpeg_enc_opus_ops = {
	.id = FFMPEG_DEC_CODEC_OPUS,
	.snd_codec_id = SND_AUDIOCODEC_OPUS_RAW,
	.name = "opus",
	.supports_mono_downmix = true,
	.validate_params = ffmpeg_enc_opus_validate_params,
	.init = ffmpeg_enc_opus_init,
	.configure = ffmpeg_enc_opus_configure,
	.encode_frame = ffmpeg_enc_opus_encode_frame,
	.reset = ffmpeg_enc_opus_reset,
	.free = ffmpeg_enc_opus_free,
};
