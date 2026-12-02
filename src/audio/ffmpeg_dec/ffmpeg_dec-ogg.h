/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 *
 * Shared incremental Ogg page/packet demuxer and Ogg page muxer for ffmpeg_dec.
 */
#ifndef __SOF_AUDIO_FFMPEG_DEC_OGG_H__
#define __SOF_AUDIO_FFMPEG_DEC_OGG_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct processing_module;
struct sof_source;

#define FFMPEG_OGG_MAX_PKT	16384
#define FFMPEG_OGG_HDR_FIXED	27
#define FFMPEG_OGG_MAX_PAGE_HDR	(FFMPEG_OGG_HDR_FIXED + 255)

/* Current position in the incremental Ogg page/packet parser state machine. */
enum ffmpeg_ogg_state {
	OGG_STATE_PAGE_HDR = 0,
	OGG_STATE_SEG_TABLE,
	OGG_STATE_PAYLOAD,
};

/**
 * struct ffmpeg_dec_ogg_demux - Incremental Ogg bitstream demuxer state.
 * @active:        True when processing an Ogg-framed stream.
 * @headers_done:  True once initial container headers have been parsed.
 * @hdr_pkts_seen: Number of Ogg container header packets consumed so far.
 * @state:         Current parser state (fixed header, segment table, payload).
 * @hdr:           Scratch buffer for the 27-byte fixed OggS page header.
 * @hdr_pos:       Valid byte count accumulated in @hdr.
 * @lacing:        Segment lacing table for the current Ogg page.
 * @nsegs:         Total segments declared on the current page.
 * @lacing_pos:    Valid lacing entries accumulated in @lacing.
 * @seg_idx:       Current segment index within @lacing.
 * @seg_rem:       Remaining payload bytes in the current segment.
 * @seg_active:    True when @seg_rem has been loaded for @seg_idx.
 * @cont_drop:     True while discarding an orphan continued_packet tail after sync loss.
 * @pkt_buf:       Reassembly buffer holding the current Ogg packet.
 * @pkt_cap:       Capacity of @pkt_buf in bytes.
 * @pkt_len:       Packet bytes buffered in @pkt_buf (clamped to @pkt_cap).
 * @pkt_total_len: True untruncated packet byte count seen across segments.
 * @pkt_ready:     True after emitting a packet; triggers buffer reset on next call.
 */
struct ffmpeg_dec_ogg_demux {
	bool active;
	bool headers_done;
	uint8_t hdr_pkts_seen;
	enum ffmpeg_ogg_state state;
	uint8_t hdr[FFMPEG_OGG_HDR_FIXED];
	uint8_t hdr_pos;
	uint8_t lacing[255];
	uint8_t nsegs;
	uint8_t lacing_pos;
	uint8_t seg_idx;
	uint16_t seg_rem;
	bool seg_active;
	bool cont_drop;
	uint8_t *pkt_buf;
	size_t pkt_cap;
	size_t pkt_len;
	size_t pkt_total_len;
	bool pkt_ready;
};

struct ffmpeg_dec_ogg_demux *ffmpeg_dec_ogg_create(struct processing_module *mod);
void ffmpeg_dec_ogg_reset(struct ffmpeg_dec_ogg_demux *ogg);
void ffmpeg_dec_ogg_free(struct processing_module *mod,
			 struct ffmpeg_dec_ogg_demux *ogg);
void ffmpeg_dec_ogg_codec_reset(struct processing_module *mod);
void ffmpeg_dec_ogg_codec_free(struct processing_module *mod);
int ffmpeg_dec_ogg_extract_packet(struct processing_module *mod,
				  const uint8_t *in, size_t in_size,
				  size_t *consumed,
				  uint8_t *pkt_out, size_t pkt_cap,
				  size_t *pkt_len);

/**
 * ffmpeg_dec_ogg_demux_packet() - Feed linear bytes and extract one Ogg packet.
 * @ogg:           Incremental Ogg demuxer state.
 * @in:            Input compressed stream bytes.
 * @in_size:       Number of bytes in @in.
 * @consumed:      Output: bytes consumed from @in.
 * @pkt_out:       Optional output: pointer to packet bytes inside @ogg->pkt_buf.
 * @pkt_len:       Optional output: valid buffered bytes in @pkt_out (<= @ogg->pkt_cap).
 * @pkt_total_len: Optional output: true full packet length before cap clamping.
 *
 * Return: 1 when one complete packet is ready, 0 when more input is needed, or
 * negative errno.
 */
int ffmpeg_dec_ogg_demux_packet(struct ffmpeg_dec_ogg_demux *ogg,
				const uint8_t *in, size_t in_size,
				size_t *consumed,
				const uint8_t **pkt_out, size_t *pkt_len,
				size_t *pkt_total_len);

/**
 * ffmpeg_dec_ogg_read_src_packet() - Pull one complete Ogg packet from a SOF source.
 * @mod:           Parent processing module (uses cd->in_buf as linear scratch).
 * @ogg:           Incremental Ogg demuxer state.
 * @src:           Compressed circular source buffer.
 * @pkt_out:       Optional output: pointer to packet bytes inside @ogg->pkt_buf.
 * @pkt_len:       Optional output: valid buffered bytes in @pkt_out.
 * @pkt_total_len: Optional output: true full packet length before cap clamping.
 *
 * Return: 1 when one complete packet is ready, -ENODATA when @src needs more
 * data before completing the packet, or negative errno.
 */
int ffmpeg_dec_ogg_read_src_packet(struct processing_module *mod,
				   struct ffmpeg_dec_ogg_demux *ogg,
				   struct sof_source *src,
				   const uint8_t **pkt_out, size_t *pkt_len,
				   size_t *pkt_total_len);

/**
 * ffmpeg_dec_ogg_write_page() - Serialize one packet into a checksummed Ogg page.
 * @dst:     Destination buffer for the complete Ogg page.
 * @dst_cap: Capacity of @dst in bytes.
 * @serial:  Logical bitstream serial number.
 * @seq:     Page sequence number.
 * @flags:   Ogg header_type_flag (e.g. 0x02 BOS, 0x04 EOS).
 * @granule: Absolute 64-bit granule position for this page.
 * @pkt:     Packet payload bytes.
 * @pkt_len: Length of @pkt (< 65025 bytes so it fits in one page).
 *
 * Return: Total page size in bytes (> 0) on success, or negative errno.
 */
int ffmpeg_dec_ogg_write_page(uint8_t *dst, size_t dst_cap,
			      uint32_t serial, uint32_t seq, uint8_t flags,
			      uint64_t granule,
			      const uint8_t *pkt, size_t pkt_len);

#endif /* __SOF_AUDIO_FFMPEG_DEC_OGG_H__ */
