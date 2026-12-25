// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Vorbis per-codec Ogg container header parsing, packet framing, and frame sizing.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/source_api.h>
#include <ipc/compress_params.h>
#include <rtos/string.h>
#include <errno.h>
#include "ffmpeg_dec.h"
#include "ffmpeg_dec-ogg.h"

LOG_MODULE_DECLARE(ffmpeg_dec, CONFIG_SOF_LOG_LEVEL);

#define VORBIS_ID_HEADER_SIZE		30
/* Default long block before id header is parsed (standard <=48 kHz Vorbis uses <=2048). */
#define VORBIS_INIT_FRAME_SAMPLES	2048
#define VORBIS_CANON_COMMENT_SIZE	16
#define VORBIS_SETUP_OFFSET		(3 + VORBIS_ID_HEADER_SIZE + VORBIS_CANON_COMMENT_SIZE)

/* Minimal valid VorbisComment header packet: type 3 + "vorbis" + vendor 0 + 0 comments + framing */
static const uint8_t vorbis_canon_comment[VORBIS_CANON_COMMENT_SIZE] = {
	0x03, 'v', 'o', 'r', 'b', 'i', 's',
	0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00,
	0x01,
};

static uint32_t ffmpeg_dec_vorbis_max_frame_samples(const struct ffmpeg_dec_comp_data *cd)
{
	/*
	 * Vorbis identification header may be packed using Xiph lacing
	 * ([2][len0][len1][pkt0...]) or 16-bit big-endian sizes ([0][30][pkt0...]).
	 * Byte 28 holds (blocksize_1_exp << 4) | blocksize_0_exp with exponents in [6..13].
	 */
	const uint8_t *id_hdr = NULL;

	if (cd->extradata_size >= 3 + VORBIS_ID_HEADER_SIZE && cd->extradata[0] == 2) {
		size_t hdr_off = 3;

		/* Walk multi-byte Xiph lacing sizes when header 0 or 1 exceeds 254 bytes. */
		if (cd->extradata[1] == 0xff || cd->extradata[2] == 0xff) {
			hdr_off = 1;
			for (int i = 0; i < 2; i++) {
				while (hdr_off < cd->extradata_size &&
				       cd->extradata[hdr_off] == 0xff) {
					hdr_off++;
				}
				hdr_off++;
			}
		}
		if (hdr_off + VORBIS_ID_HEADER_SIZE <= cd->extradata_size) {
			id_hdr = cd->extradata + hdr_off;
		}
	} else if (cd->extradata_size >= 2 + VORBIS_ID_HEADER_SIZE &&
		   cd->extradata[0] == 0 && cd->extradata[1] == VORBIS_ID_HEADER_SIZE) {
		id_hdr = cd->extradata + 2;
	}

	if (id_hdr && memcmp(id_hdr, "\x01vorbis", 7) == 0) {
		uint8_t bs1_exp = (id_hdr[28] >> 4) & 0x0f;

		if (bs1_exp >= 6 && bs1_exp <= 13) {
			return 1U << bs1_exp;
		}
	}

	return VORBIS_INIT_FRAME_SAMPLES;
}

static int ffmpeg_dec_vorbis_skip_container(struct processing_module *mod,
					    struct sof_source *src)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	uint8_t magic[4];
	const void *sp, *sstart;
	size_t sbytes, avail;
	int ret;

	/*
	 * Probe the first 4 bytes to distinguish Ogg Vorbis ("OggS") from raw
	 * Vorbis packets backed by preloaded extradata. Check !cd->ogg->active as
	 * well as !cd->ogg so restarts after reset() re-probe and reuse cd->ogg.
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

		if (memcmp(magic, "OggS", 4) != 0) {
			if (cd->extradata_size > 0) {
				return 0;	/* raw Vorbis packets with preloaded extradata */
			}
			comp_err(dev, "expected OggS header for Vorbis stream");
			return -EINVAL;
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
	 * Vorbis streams carry three mandatory Ogg setup packets packed into
	 * libavcodec Xiph-laced extradata ([2][30][16][id][canon_comment][setup]):
	 *   Packet 0: \x01vorbis identification header (30 bytes)
	 *   Packet 1: \x03vorbis comment header (substituted cleanly)
	 *   Packet 2: \x05vorbis codebook/floor/residue setup header
	 * extradata_size is kept 0 until Packet 2 succeeds so partial failures do
	 * not leave truncated headers behind.
	 */
	while (cd->ogg->hdr_pkts_seen < 3) {
		const uint8_t *pkt = NULL;
		size_t pkt_len = 0, total_len = 0;

		ret = ffmpeg_dec_ogg_read_src_packet(mod, cd->ogg, src,
						     &pkt, &pkt_len, &total_len);
		if (ret < 0) {
			return ret;
		}

		if (cd->ogg->hdr_pkts_seen == 0) {
			if (total_len != VORBIS_ID_HEADER_SIZE ||
			    pkt_len < VORBIS_ID_HEADER_SIZE ||
			    memcmp(pkt, "\x01vorbis", 7) != 0) {
				comp_err(dev, "invalid Vorbis identification header (%zu bytes)",
					 total_len);
				return -EINVAL;
			}
			/* Clear size until packet 2 completes so partial state is never exposed. */
			cd->extradata_size = 0;
			cd->extradata[0] = 2;
			cd->extradata[1] = VORBIS_ID_HEADER_SIZE;
			cd->extradata[2] = VORBIS_CANON_COMMENT_SIZE;
			memcpy_s(cd->extradata + 3, sizeof(cd->extradata) - 3,
				 pkt, VORBIS_ID_HEADER_SIZE);
			memcpy_s(cd->extradata + 3 + VORBIS_ID_HEADER_SIZE,
				 sizeof(cd->extradata) - 3 - VORBIS_ID_HEADER_SIZE,
				 vorbis_canon_comment, VORBIS_CANON_COMMENT_SIZE);
			cd->ogg->hdr_pkts_seen = 1;
		} else if (cd->ogg->hdr_pkts_seen == 1) {
			/*
			 * ff_vorbis_decoder ignores all comment fields; substituting the
			 * canonical 16-byte comment header protects extradata against
			 * oversized embedded album artwork in METADATA_BLOCK_PICTURE.
			 */
			if (pkt_len < 7 || memcmp(pkt, "\x03vorbis", 7) != 0) {
				comp_err(dev, "invalid Vorbis comment header");
				return -EINVAL;
			}
			cd->ogg->hdr_pkts_seen = 2;
		} else {
			if (pkt_len < 7 || memcmp(pkt, "\x05vorbis", 7) != 0) {
				comp_err(dev, "invalid Vorbis setup header");
				return -EINVAL;
			}
			if (total_len != pkt_len ||
			    VORBIS_SETUP_OFFSET + total_len > sizeof(cd->extradata)) {
				comp_err(dev, "Vorbis setup header too large (%zu bytes, cap %zu)",
					 total_len, sizeof(cd->extradata) - VORBIS_SETUP_OFFSET);
				return -ENOMEM;
			}
			memcpy_s(cd->extradata + VORBIS_SETUP_OFFSET,
				 sizeof(cd->extradata) - VORBIS_SETUP_OFFSET,
				 pkt, pkt_len);
			cd->extradata_size = VORBIS_SETUP_OFFSET + pkt_len;
			cd->ogg->hdr_pkts_seen = 3;
			cd->ogg->headers_done = true;
			/* Force backend reconfigure so ff_vorbis_decoder loads new codebooks. */
			cd->configured = false;
			comp_info(dev, "Vorbis Ogg headers parsed: extradata %zu bytes",
				  cd->extradata_size);
		}
	}

	return 0;
}

const struct ffmpeg_dec_codec_ops ffmpeg_dec_vorbis_ops = {
	.id = FFMPEG_DEC_CODEC_VORBIS,
	.snd_codec_id = SND_AUDIOCODEC_VORBIS,
	.name = "vorbis",
	.max_frame_samples = ffmpeg_dec_vorbis_max_frame_samples,
	.skip_container = ffmpeg_dec_vorbis_skip_container,
	.extract_packet = ffmpeg_dec_ogg_extract_packet,
	.reset = ffmpeg_dec_ogg_codec_reset,
	.free = ffmpeg_dec_ogg_codec_free,
};
