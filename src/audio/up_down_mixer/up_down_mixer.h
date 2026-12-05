// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>
// Author: Adrian Bonislawski <adrian.bonislawski@intel.com>

#ifndef __SOF_AUDIO_UP_DOWN_MIXER_H__
#define __SOF_AUDIO_UP_DOWN_MIXER_H__

#include <sof/common.h>
#include <ipc4/base-config.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "up_down_mixer_ipc4.h"

/** Largest number of input or output channels. */
#define UP_DOWN_MIXER_MAX_CHANNELS	8

/**
 * \brief One output channel of the mix matrix.
 *
 * The output sample is the sum of num_terms input samples, each multiplied by
 * a Q1.31 coefficient. The products are accumulated with 64-bit saturation
 * and the sum is rounded to 32 bits, half away from zero, with saturation.
 * When copy is set, the row has a single term with coefficient 1.0 and the
 * input sample is copied, because 1.0 is not exact in Q1.31. A row without
 * terms outputs silence.
 */
struct up_down_mixer_row {
	uint8_t num_terms;
	uint8_t copy;
	uint8_t in_slot[UP_DOWN_MIXER_MAX_CHANNELS];	/**< input slot of each term */
	int32_t coef[UP_DOWN_MIXER_MAX_CHANNELS];	/**< Q1.31 coefficient of each term */
};

/** \brief Mix matrix, built at init from the channel configurations and maps. */
struct up_down_mixer_matrix {
	uint32_t in_channels;
	uint32_t out_channels;
	/** One row per output slot. */
	struct up_down_mixer_row rows[UP_DOWN_MIXER_MAX_CHANNELS];
};

/** \brief up_down_mixer component private data. */
struct up_down_mixer_data {
	struct up_down_mixer_matrix matrix;
	/** Output format, published to the sink in prepare(). */
	struct ipc4_audio_format out_fmt;
	uint32_t in_frame_bytes;
	uint32_t out_frame_bytes;
	/**
	 * Input valid bits: 16 (16-bit container), 24 (LSB-aligned in a 32-bit
	 * container) or 32. The output is always 32-bit Q1.31.
	 */
	enum ipc4_bit_depth in_valid_bits;
};

/**
 * Simple 'macro-style' method to create proper channel map from a valid
 * channel configuration.
 */
static inline channel_map create_channel_map(enum ipc4_channel_config channel_config)
{
	switch (channel_config) {
	case IPC4_CHANNEL_CONFIG_MONO:
		return (0xFFFFFFF0 | CHANNEL_CENTER);
	case IPC4_CHANNEL_CONFIG_STEREO:
		return (0xFFFFFF00 | CHANNEL_LEFT | (CHANNEL_RIGHT << 4));
	case IPC4_CHANNEL_CONFIG_2_POINT_1:
		return (0xFFFFF000 | CHANNEL_LEFT | (CHANNEL_RIGHT << 4) | (CHANNEL_LFE << 8));
	case IPC4_CHANNEL_CONFIG_3_POINT_0:
		return (0xFFFFF000 | CHANNEL_LEFT | (CHANNEL_CENTER << 4) | (CHANNEL_RIGHT << 8));
	case IPC4_CHANNEL_CONFIG_3_POINT_1:
		return (0xFFFF0000 | CHANNEL_LEFT | (CHANNEL_CENTER << 4) | (CHANNEL_RIGHT << 8)
				   | (CHANNEL_LFE << 12));
	case IPC4_CHANNEL_CONFIG_QUATRO:
		return (0xFFFF0000 | CHANNEL_LEFT | (CHANNEL_RIGHT << 4)
				   | (CHANNEL_LEFT_SURROUND << 8) | (CHANNEL_RIGHT_SURROUND << 12));
	case IPC4_CHANNEL_CONFIG_4_POINT_0:
		return (0xFFFF0000 | CHANNEL_LEFT | (CHANNEL_CENTER << 4) | (CHANNEL_RIGHT << 8)
				   | (CHANNEL_CENTER_SURROUND << 12));
	case IPC4_CHANNEL_CONFIG_5_POINT_0:
		return (0xFFF00000 | CHANNEL_LEFT | (CHANNEL_CENTER << 4) | (CHANNEL_RIGHT << 8)
				   | (CHANNEL_LEFT_SURROUND << 12)
				   | (CHANNEL_RIGHT_SURROUND << 16));
	case IPC4_CHANNEL_CONFIG_5_POINT_1:
		return (0xFF000000 | CHANNEL_LEFT
				   | (CHANNEL_CENTER << 4)
				   | (CHANNEL_RIGHT << 8)
				   | (CHANNEL_LEFT_SURROUND << 12)
				   | (CHANNEL_RIGHT_SURROUND << 16)
				   | (CHANNEL_LFE << 20));
	case IPC4_CHANNEL_CONFIG_7_POINT_1:
		return (CHANNEL_LEFT | (CHANNEL_CENTER << 4)
				     | (CHANNEL_RIGHT << 8)
				     | (CHANNEL_LEFT_SURROUND << 12)
				     | (CHANNEL_RIGHT_SURROUND << 16)
				     | (CHANNEL_LFE << 20)
				     | (CHANNEL_LEFT_SIDE << 24)
				     | (CHANNEL_RIGHT_SIDE << 28));
	case IPC4_CHANNEL_CONFIG_DUAL_MONO:
		return (0xFFFFFF00 | CHANNEL_LEFT | (CHANNEL_LEFT << 4));
	case IPC4_CHANNEL_CONFIG_I2S_DUAL_STEREO_0:
		return (0xFFFFFF00 | CHANNEL_LEFT | (CHANNEL_RIGHT << 4));
	case IPC4_CHANNEL_CONFIG_I2S_DUAL_STEREO_1:
		return (0xFFFF00FF | (CHANNEL_LEFT << 8) | (CHANNEL_RIGHT << 12));
	default:
		return 0xFFFFFFFF;
	}
}

/** \brief Slot of a channel in a channel map, or CHANNEL_INVALID if it is absent. */
static inline uint8_t get_channel_location(const channel_map map,
					   const enum ipc4_channel_index channel)
{
	uint8_t i;

	/* Search through all 4 bits of each byte in the integer for the channel. */
	for (i = 0; i < 8; i++) {
		if (((map >> (i * 4)) & 0xF) == (uint8_t)channel) {
			return i;
		}
	}

	return CHANNEL_INVALID;
}

/**
 * \brief Build the mix matrix of a conversion.
 * \param[out] m Matrix.
 * \param[in] in_fmt Input format: channel configuration, channel count, map, depth,
 *		     valid bits and sample type.
 * \param[in] out_cfg Output channel configuration: mono, stereo, 5.1 or 7.1.
 * \param[in] out_map Output channel map.
 * \param[in] coefs NULL for the default downmix, or 8 custom Q1.31 coefficients
 *		    indexed by enum ipc4_channel_index (stereo and mono outputs only).
 * \return 0, or -EINVAL for an unsupported conversion or sample format, a channel map
 *	   that does not match its channel configuration, or custom coefficients for a
 *	   5.1/7.1 output.
 */
int up_down_mixer_build_matrix(struct up_down_mixer_matrix *m,
			       const struct ipc4_audio_format *in_fmt,
			       enum ipc4_channel_config out_cfg, channel_map out_map,
			       const int32_t *coefs);

/**
 * \brief Mix 32-bit interleaved input frames to 32-bit interleaved output frames.
 * \param[in] m Matrix.
 * \param[in] in Input frames, m->in_channels samples each.
 * \param[out] out Output frames, m->out_channels samples each; must not overlap in.
 * \param[in] frames Number of frames.
 */
void up_down_mixer_mix_s32(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames);

/**
 * \brief Mix 24-bit interleaved input frames to 32-bit interleaved output frames.
 *
 * Each input sample is LSB-aligned in a 32-bit container and is widened to
 * Q1.31 (x << 8) before the matrix; the top byte of the container is ignored.
 * \param[in] m Matrix.
 * \param[in] in Input frames, m->in_channels samples each.
 * \param[out] out Output frames, m->out_channels samples each; must not overlap in.
 * \param[in] frames Number of frames.
 */
void up_down_mixer_mix_s24(const struct up_down_mixer_matrix *m, const int32_t *in,
			   int32_t *out, uint32_t frames);

/**
 * \brief Mix 16-bit interleaved input frames to 32-bit interleaved output frames.
 *
 * Each input sample is widened to Q1.31 (x << 16) before the matrix.
 * \param[in] m Matrix.
 * \param[in] in Input frames, m->in_channels samples each.
 * \param[out] out Output frames, m->out_channels samples each.
 * \param[in] frames Number of frames.
 */
void up_down_mixer_mix_s16(const struct up_down_mixer_matrix *m, const int16_t *in,
			   int32_t *out, uint32_t frames);

#endif /* __SOF_AUDIO_UP_DOWN_MIXER_H__ */
