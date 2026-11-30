// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Opus per-codec extradata validation and frame sizing for ffmpeg_dec.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/source_api.h>
#include <ipc/compress_params.h>
#include <rtos/string.h>
#include <errno.h>
#include "ffmpeg_dec.h"
#include "ffmpeg_dec-ogg.h"

LOG_MODULE_DECLARE(ffmpeg_dec, CONFIG_SOF_LOG_LEVEL);

static uint32_t ffmpeg_dec_opus_max_frame_samples(const struct ffmpeg_dec_comp_data *cd)
{
	(void)cd;
	return 5760;	/* 120 ms @ 48 kHz */
}

static int ffmpeg_dec_opus_skip_container(struct processing_module *mod,
					  struct sof_source *src)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	uint8_t magic[4];
	const void *sp, *sstart;
	size_t sbytes, avail;
	int ret;

	/*
	 * Probe the initial 4 bytes to distinguish Ogg Opus ("OggS") from raw
	 * Opus packets. Check !cd->ogg->active as well as !cd->ogg so restarts
	 * after reset() re-probe cleanly and reuse the existing Ogg allocation.
	 */
	if (!cd->ogg || !cd->ogg->active) {
		avail = source_get_data_available(src);
		if (avail < sizeof(magic)) {
			return -ENODATA;
		}

		ret = source_get_data(src, sizeof(magic), &sp, &sstart, &sbytes);
		if (ret < 0) {
			return ret;
		}
		ffmpeg_dec_copy_from_circular(magic, sp, sstart, sbytes, sizeof(magic));
		source_release_data(src, 0);

		/* Non-Ogg stream (raw or MPEG-TS Opus): hand straight to parser. */
		if (memcmp(magic, "OggS", 4) != 0) {
			return 0;
		}

		if (!cd->ogg) {
			cd->ogg = ffmpeg_dec_ogg_create(mod);
			if (!cd->ogg) {
				return -ENOMEM;
			}
		}
		cd->ogg->active = true;
	}

	/*
	 * RFC 7845 requires two mandatory Ogg header packets before audio data:
	 *   Packet 0: OpusHead (>= 19 bytes) -> stored as libavcodec extradata
	 *   Packet 1: OpusTags (>= 8 bytes)  -> validated and discarded
	 */
	while (cd->ogg->hdr_pkts_seen < 2) {
		const uint8_t *pkt = NULL;
		size_t pkt_len = 0, total_len = 0;

		ret = ffmpeg_dec_ogg_read_src_packet(mod, cd->ogg, src,
						     &pkt, &pkt_len, &total_len);
		if (ret < 0) {
			return ret;
		}

		if (cd->ogg->hdr_pkts_seen == 0) {
			if (pkt_len < 19 || total_len != pkt_len ||
			    memcmp(pkt, "OpusHead", 8) != 0) {
				comp_err(dev, "invalid OpusHead packet (%zu bytes)", total_len);
				return -EINVAL;
			}
			ret = ffmpeg_dec_store_extradata(mod, pkt, pkt_len);
			if (ret < 0) {
				return ret;
			}
			cd->ogg->hdr_pkts_seen = 1;
		} else {
			if (pkt_len < 8 || memcmp(pkt, "OpusTags", 8) != 0) {
				comp_err(dev, "invalid OpusTags packet");
				return -EINVAL;
			}
			cd->ogg->hdr_pkts_seen = 2;
			cd->ogg->headers_done = true;
			/* Force backend reconfigure so a new stream's OpusHead takes effect. */
			cd->configured = false;
			comp_info(dev, "Opus Ogg headers parsed: OpusHead %zu bytes",
				  cd->extradata_size);
		}
	}

	return 0;
}

static void ffmpeg_dec_opus_prepare_extradata(struct processing_module *mod)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);

	/*
	 * Opus needs an "OpusHead" (RFC 7845) header or empty extradata
	 * (which falls back to the built-in stereo default). If the topology
	 * carries a non-Opus header, ignore it so Opus uses its default.
	 */
	if (cd->extradata_size &&
	    (cd->extradata_size < 8 || memcmp(cd->extradata, "OpusHead", 8) != 0)) {
		comp_info(mod->dev, "ignoring non-Opus extradata from topology");
		cd->extradata_size = 0;
	}
}

const struct ffmpeg_dec_codec_ops ffmpeg_dec_opus_ops = {
	.id = FFMPEG_DEC_CODEC_OPUS,
	.snd_codec_id = SND_AUDIOCODEC_OPUS_RAW,
	.name = "opus",
	.max_frame_samples = ffmpeg_dec_opus_max_frame_samples,
	.skip_container = ffmpeg_dec_opus_skip_container,
	.prepare_extradata = ffmpeg_dec_opus_prepare_extradata,
	.extract_packet = ffmpeg_dec_ogg_extract_packet,
	.reset = ffmpeg_dec_ogg_codec_reset,
	.free = ffmpeg_dec_ogg_codec_free,
};
