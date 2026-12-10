// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Shared incremental Ogg page/packet demuxer and Ogg page muxer for ffmpeg_dec.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/source_api.h>
#include <rtos/string.h>
#include <errno.h>
#include "ffmpeg_dec.h"
#include "ffmpeg_dec-ogg.h"

LOG_MODULE_DECLARE(ffmpeg_dec, CONFIG_SOF_LOG_LEVEL);

/* Allocate Ogg demuxer state and packet reassembly buffer from the module heap. */
struct ffmpeg_dec_ogg_demux *ffmpeg_dec_ogg_create(struct processing_module *mod)
{
	struct ffmpeg_dec_ogg_demux *ogg;

	ogg = mod_zalloc(mod, sizeof(*ogg));
	if (!ogg) {
		return NULL;
	}

	ogg->pkt_buf = mod_alloc(mod, FFMPEG_OGG_MAX_PKT);
	if (!ogg->pkt_buf) {
		mod_free(mod, ogg);
		return NULL;
	}
	ogg->pkt_cap = FFMPEG_OGG_MAX_PKT;

	return ogg;
}

/* Reset parser/reassembly fields for stream restart without freeing pkt_buf. */
void ffmpeg_dec_ogg_reset(struct ffmpeg_dec_ogg_demux *ogg)
{
	if (!ogg) {
		return;
	}

	ogg->active = false;
	ogg->headers_done = false;
	ogg->hdr_pkts_seen = 0;
	ogg->state = OGG_STATE_PAGE_HDR;
	ogg->hdr_pos = 0;
	ogg->nsegs = 0;
	ogg->lacing_pos = 0;
	ogg->seg_idx = 0;
	ogg->seg_rem = 0;
	ogg->seg_active = false;
	ogg->cont_drop = false;
	ogg->pkt_len = 0;
	ogg->pkt_total_len = 0;
	ogg->pkt_ready = false;
}

/* Release demuxer packet buffer and state structure. */
void ffmpeg_dec_ogg_free(struct processing_module *mod,
			 struct ffmpeg_dec_ogg_demux *ogg)
{
	if (!ogg) {
		return;
	}

	if (ogg->pkt_buf) {
		mod_free(mod, ogg->pkt_buf);
	}
	mod_free(mod, ogg);
}

/* Per-codec reset hook registered on Vorbis/Opus ffmpeg_dec_codec_ops. */
void ffmpeg_dec_ogg_codec_reset(struct processing_module *mod)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);

	ffmpeg_dec_ogg_reset(cd->ogg);
}

/* Per-codec teardown hook registered on Vorbis/Opus ffmpeg_dec_codec_ops. */
void ffmpeg_dec_ogg_codec_free(struct processing_module *mod)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);

	ffmpeg_dec_ogg_free(mod, cd->ogg);
	cd->ogg = NULL;
}

/*
 * Codec-ops extract_packet() adapter: returns -EAGAIN when the active stream
 * is unframed so the backend falls back to raw parsing, 0 when more bytes are
 * needed, or 1 after copying one complete Ogg packet into pkt_out.
 */
int ffmpeg_dec_ogg_extract_packet(struct processing_module *mod,
				  const uint8_t *in, size_t in_size,
				  size_t *consumed,
				  uint8_t *pkt_out, size_t pkt_cap,
				  size_t *pkt_len)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);
	const uint8_t *pkt = NULL;
	size_t plen = 0, total_len = 0;
	int ret;

	if (!cd->ogg || !cd->ogg->active) {
		return -EAGAIN;
	}

	if (!in || !in_size) {
		return 0;
	}

	ret = ffmpeg_dec_ogg_demux_packet(cd->ogg, in, in_size, consumed,
					  &pkt, &plen, &total_len);
	if (ret <= 0) {
		return ret;
	}

	if (total_len > plen || plen > pkt_cap) {
		comp_err(mod->dev, "Ogg packet too large (%zu bytes, cap %zu)",
			 total_len, pkt_cap);
		return -EIO;
	}

	memcpy_s(pkt_out, pkt_cap, pkt, plen);
	*pkt_len = plen;
	return 1;
}

/* Incremental Ogg page/segment parser: yields one complete packet per call. */
int ffmpeg_dec_ogg_demux_packet(struct ffmpeg_dec_ogg_demux *ogg,
				const uint8_t *in, size_t in_size,
				size_t *consumed,
				const uint8_t **pkt_out, size_t *pkt_len,
				size_t *pkt_total_len)
{
	size_t pos = 0;

	*consumed = 0;
	if (pkt_out) {
		*pkt_out = NULL;
	}
	if (pkt_len) {
		*pkt_len = 0;
	}
	if (pkt_total_len) {
		*pkt_total_len = 0;
	}

	if (!ogg || !ogg->pkt_buf) {
		return -EINVAL;
	}

	/* Clear the previously returned packet before accumulating the next one. */
	if (ogg->pkt_ready) {
		ogg->pkt_len = 0;
		ogg->pkt_total_len = 0;
		ogg->pkt_ready = false;
	}

	if (!in || !in_size) {
		return 0;
	}

	while (pos < in_size) {
		switch (ogg->state) {
		case OGG_STATE_PAGE_HDR:
			/* Gather the 27-byte fixed OggS page header across chunk boundaries. */
			while (pos < in_size && ogg->hdr_pos < FFMPEG_OGG_HDR_FIXED) {
				ogg->hdr[ogg->hdr_pos++] = in[pos++];
			}

			if (ogg->hdr_pos < FFMPEG_OGG_HDR_FIXED) {
				*consumed = pos;
				return 0;
			}

			if (memcmp(ogg->hdr, "OggS", 4) != 0 || ogg->hdr[4] != 0) {
				/* Shift 1 byte to resync on next "OggS" page boundary. */
				memmove(ogg->hdr, ogg->hdr + 1, FFMPEG_OGG_HDR_FIXED - 1);
				ogg->hdr_pos = FFMPEG_OGG_HDR_FIXED - 1;
				ogg->pkt_len = 0;
				ogg->pkt_total_len = 0;
				ogg->cont_drop = false;
				continue;
			}

			/*
			 * Check header_type_flag continued_packet bit (bit 0):
			 * - Fresh page (!(hdr[5] & 0x01)): discard any stale partial packet
			 *   left over from a truncated prior page so it does not concatenate.
			 * - Continuation page (hdr[5] & 0x01) with no active packet buffered
			 *   (e.g. after stream resync): drop its broken tail until lace < 255.
			 */
			if (!(ogg->hdr[5] & 0x01)) {
				if (ogg->pkt_total_len > 0) {
					ogg->pkt_len = 0;
					ogg->pkt_total_len = 0;
				}
				ogg->cont_drop = false;
			} else if (ogg->pkt_total_len == 0) {
				ogg->cont_drop = true;
			}

			ogg->nsegs = ogg->hdr[26];
			ogg->lacing_pos = 0;
			ogg->seg_idx = 0;
			ogg->seg_rem = 0;
			ogg->seg_active = false;
			if (ogg->nsegs == 0) {
				ogg->hdr_pos = 0;
				ogg->state = OGG_STATE_PAGE_HDR;
				break;
			}
			ogg->state = OGG_STATE_SEG_TABLE;
			break;

		case OGG_STATE_SEG_TABLE:
			/* Read nsegs lacing entries specifying per-segment payload lengths. */
			while (pos < in_size && ogg->lacing_pos < ogg->nsegs) {
				ogg->lacing[ogg->lacing_pos++] = in[pos++];
			}

			if (ogg->lacing_pos < ogg->nsegs) {
				*consumed = pos;
				return 0;
			}

			ogg->seg_idx = 0;
			ogg->seg_rem = 0;
			ogg->seg_active = false;
			ogg->state = OGG_STATE_PAYLOAD;
			break;

		case OGG_STATE_PAYLOAD:
			/* Copy segments into pkt_buf; lace < 255 marks end of current packet. */
			while (ogg->seg_idx < ogg->nsegs) {
				uint8_t lace = ogg->lacing[ogg->seg_idx];

				if (!ogg->seg_active) {
					ogg->seg_rem = lace;
					ogg->seg_active = true;
				}

				if (ogg->seg_rem > 0) {
					size_t avail = in_size - pos;
					size_t chunk;

					if (!avail) {
						*consumed = pos;
						return 0;
					}
					chunk = avail < ogg->seg_rem ? avail : ogg->seg_rem;
					if (!ogg->cont_drop && ogg->pkt_len < ogg->pkt_cap) {
						size_t room = ogg->pkt_cap - ogg->pkt_len;
						size_t copy = chunk < room ? chunk : room;

						memcpy_s(ogg->pkt_buf + ogg->pkt_len, room,
							 in + pos, copy);
						ogg->pkt_len += copy;
					}
					if (!ogg->cont_drop) {
						ogg->pkt_total_len += chunk;
					}
					pos += chunk;
					ogg->seg_rem -= (uint16_t)chunk;
					if (ogg->seg_rem > 0) {
						*consumed = pos;
						return 0;
					}
				}

				ogg->seg_idx++;
				ogg->seg_active = false;
				if (ogg->seg_idx == ogg->nsegs) {
					ogg->state = OGG_STATE_PAGE_HDR;
					ogg->hdr_pos = 0;
				}

				if (lace < 255) {
					if (ogg->cont_drop) {
						/* Finished orphan continuation; start fresh. */
						ogg->cont_drop = false;
						ogg->pkt_len = 0;
						ogg->pkt_total_len = 0;
						continue;
					}
					ogg->pkt_ready = true;
					*consumed = pos;
					if (pkt_out) {
						*pkt_out = ogg->pkt_buf;
					}
					if (pkt_len) {
						*pkt_len = ogg->pkt_len;
					}
					if (pkt_total_len) {
						*pkt_total_len = ogg->pkt_total_len;
					}
					return 1;
				}
			}
			break;
		}
	}

	*consumed = pos;
	return 0;
}

/*
 * Pull compressed blocks from circular sof_source until one full Ogg header or
 * payload packet is reassembled, releasing only the exact consumed byte count.
 */
int ffmpeg_dec_ogg_read_src_packet(struct processing_module *mod,
				   struct ffmpeg_dec_ogg_demux *ogg,
				   struct sof_source *src,
				   const uint8_t **pkt_out, size_t *pkt_len,
				   size_t *pkt_total_len)
{
	struct ffmpeg_dec_comp_data *cd = module_get_private_data(mod);

	while (1) {
		size_t avail = source_get_data_available(src);
		size_t req, consumed = 0, sbytes = 0;
		const void *sp, *sstart;
		int ret;

		if (!avail) {
			return -ENODATA;
		}

		req = avail < cd->in_buf_size ? avail : cd->in_buf_size;
		ret = source_get_data(src, req, &sp, &sstart, &sbytes);
		if (ret < 0) {
			return ret;
		}

		ffmpeg_dec_copy_from_circular(cd->in_buf, sp, sstart, sbytes, req);
		ret = ffmpeg_dec_ogg_demux_packet(ogg, cd->in_buf, req, &consumed,
						  pkt_out, pkt_len, pkt_total_len);
		source_release_data(src, consumed);
		if (ret != 0) {
			return ret;
		}
	}
}

/* Ogg uses unreflected CRC-32 with polynomial 0x04c11db7 and init/xorout 0. */
static uint32_t ogg_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i] << 24;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
		}
	}

	return crc;
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xffffffffU));
	put_le32(p + 4, (uint32_t)(v >> 32));
}

/*
 * Format one complete Ogg page (27-byte header, Xiph-laced segment table,
 * payload copy, and CRC-32 checksum over the whole page with CRC field zeroed).
 */
int ffmpeg_dec_ogg_write_page(uint8_t *dst, size_t dst_cap,
			      uint32_t serial, uint32_t seq, uint8_t flags,
			      uint64_t granule,
			      const uint8_t *pkt, size_t pkt_len)
{
	size_t nsegs, hdr_len, total;
	uint32_t crc;

	if (!dst || (!pkt && pkt_len)) {
		return -EINVAL;
	}

	/* Max single-page payload is 254 full 255-byte segments + 254 = 65024 bytes. */
	if (pkt_len >= 255U * 255U) {
		return -EMSGSIZE;
	}

	nsegs = (pkt_len / 255) + 1;
	hdr_len = FFMPEG_OGG_HDR_FIXED + nsegs;
	total = hdr_len + pkt_len;
	if (total > dst_cap) {
		return -ENOSPC;
	}

	/* Populate the 27-byte OggS fixed header with checksum field zeroed. */
	dst[0] = 'O';
	dst[1] = 'g';
	dst[2] = 'g';
	dst[3] = 'S';
	dst[4] = 0;
	dst[5] = flags;
	put_le64(dst + 6, granule);
	put_le32(dst + 14, serial);
	put_le32(dst + 18, seq);
	put_le32(dst + 22, 0);
	dst[26] = (uint8_t)nsegs;

	/* Emit Xiph lacing values (255 per full segment plus trailing remainder). */
	for (size_t i = 0; i < nsegs - 1; i++) {
		dst[FFMPEG_OGG_HDR_FIXED + i] = 255;
	}
	dst[FFMPEG_OGG_HDR_FIXED + nsegs - 1] = (uint8_t)(pkt_len % 255);

	if (pkt_len) {
		memcpy_s(dst + hdr_len, dst_cap - hdr_len, pkt, pkt_len);
	}

	crc = ogg_crc32_update(0, dst, total);
	put_le32(dst + 22, crc);

	return (int)total;
}
