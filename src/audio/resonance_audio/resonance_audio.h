/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Google Resonance Audio spatializer module for SOF (IPC4).
 *
 * Phase 1: Virtual surround (Mono, Stereo, 5.1, 7.1) and 1st-order HOA
 * (4-ch AmbiX) to 2-channel binaural stereo output, controlled via
 * ALSA switch and bytes kcontrols (IPC4 LARGE_CONFIG_SET).
 */
#ifndef __SOF_AUDIO_RESONANCE_AUDIO_H__
#define __SOF_AUDIO_RESONANCE_AUDIO_H__

#include <sof/audio/module_adapter/module/generic.h>
#include <stdbool.h>
#include <stdint.h>

#define RESONANCE_CHANNELS_MAX		8
#define RESONANCE_OUT_CHANNELS		2
#define RESONANCE_BLOCK_FRAMES_48K	48
#define RESONANCE_BLOCK_FRAMES_DEFAULT	64
#define RESONANCE_FIFO_FRAMES		(512)

/* IPC4 switch control IDs matching resonance-audio.conf mixer controls. */
#define RESONANCE_CTL_ID_ENABLE		0
#define RESONANCE_CTL_ID_SPEAKER_MODE	1
#define RESONANCE_CTL_ID_ROOM_ENABLE	2
#define RESONANCE_CTL_NUM_ELEMS		1

/* IPC4 bytes control ID / config magic ("RESN"). */
#define RESONANCE_POSE_CFG_MAGIC	0x4E534552U
#define RESONANCE_POSE_CFG_VERSION	1U
#define RESONANCE_DMA_PACKET_BYTES	128U
#define RESONANCE_INPUT_MODE_MAX	4U
#define RESONANCE_INPUT_MODE_AUTO	0xFFU

/**
 * struct sof_resonance_pose_cfg - Runtime spatial pose & mode configuration
 * sent via SOF_IPC4_BYTES_CONTROL_PARAM_ID kcontrol.
 */
struct sof_resonance_pose_cfg {
	uint32_t magic;
	uint32_t version;
	float head_pos[3];	/* x, y, z (meters) */
	float head_quat[4];	/* x, y, z, w */
	float master_volume;	/* linear gain, <=0 keeps current */
	uint32_t input_mode;	/* enum resonance_input_mode or 0xff = auto from channels */
	uint32_t flags;		/* bit0: speaker_mode, bit1: room_reverb, bit2: enabled */
} __packed;

/**
 * struct sof_resonance_pose_dma_frame - Fixed 128-byte spatial metadata packet
 * streamed via compressed mmap DMA ring into Pin 1 of resonance_audio.
 */
struct sof_resonance_pose_dma_frame {
	struct sof_resonance_pose_cfg cfg; /* 48B @ 0 */
	uint32_t seq;			   /* non-zero monotonic sequence number @ 48 */
	uint32_t reserved0;		   /* reserved (0) @ 52 */
	uint64_t timestamp_us;		   /* monotonic host timestamp (us) @ 56 */
	uint32_t checksum;		   /* FNV-1a over [0..63] or 0 to skip @ 64 */
	uint8_t reserved[60];		   /* zero-padded to 128B HDA burst @ 68..127 */
} __packed;

static inline uint32_t resonance_pose_dma_checksum(const struct sof_resonance_pose_dma_frame *f)
{
	const uint8_t *p = (const uint8_t *)f;
	uint32_t h = 2166136261U;
	size_t i;

	for (i = 0; i < 64; i++) {
		h ^= p[i];
		h *= 16777619U;
	}
	return h ? h : 1U;
}

struct resonance_backend {
	const char *name;
	int (*init)(struct processing_module *mod);
	int (*configure)(struct processing_module *mod, int sample_rate_hz,
			 int block_frames, int in_channels, uint32_t mode_override,
			 bool speaker_mode, bool room_enable, float master_volume);
	int (*process)(struct processing_module *mod, const float *in_interleaved,
		       int in_channels, float *out_interleaved, int num_frames);
	void (*set_pose)(struct processing_module *mod, const float pos[3],
			 const float quat[4]);
	void (*set_speaker_mode)(struct processing_module *mod, bool enabled);
	void (*set_room_enable)(struct processing_module *mod, bool enabled);
	void (*set_volume)(struct processing_module *mod, float volume);
	int (*reset)(struct processing_module *mod);
	void (*free)(struct processing_module *mod);
};

struct resonance_comp_data {
	const struct resonance_backend *backend;
	void *backend_ctx;

	int sample_rate;
	int in_channels;
	int out_channels;
	int block_frames;

	bool configured;
	bool enabled;
	bool speaker_mode;
	bool room_enable;
	bool pose_dirty;
	bool speaker_dirty;
	bool room_dirty;
	bool volume_dirty;
	bool in_identity_map;

	uint32_t mode_override;
	uint8_t in_perm[RESONANCE_CHANNELS_MAX];
	float head_pos[3];
	float head_quat[4];
	float master_volume;

	int buffered_in_frames;
	int buffered_out_frames;
	float in_buf[RESONANCE_FIFO_FRAMES * RESONANCE_CHANNELS_MAX];
	float out_fifo[RESONANCE_FIFO_FRAMES * RESONANCE_OUT_CHANNELS];
	float tmp_out[RESONANCE_FIFO_FRAMES * RESONANCE_OUT_CHANNELS];

	/* Phase 2: Pin 1 compressed mmap DMA metadata tracking & framing buffer */
	uint32_t dma_last_seq;
	uint64_t dma_pkt_count;
	uint64_t dma_last_ts_us;
	size_t meta_buf_len;
	uint8_t meta_buf[RESONANCE_DMA_PACKET_BYTES];
};

extern const struct resonance_backend resonance_backend;

void resonance_audio_set_active_mod(struct processing_module *mod);
struct processing_module *resonance_audio_get_active_mod(void);
void resonance_audio_backend_enter(struct processing_module *mod);
void resonance_audio_backend_exit(struct processing_module *mod);

#endif /* __SOF_AUDIO_RESONANCE_AUDIO_H__ */
