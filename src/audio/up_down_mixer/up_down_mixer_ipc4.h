// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Bartosz Kokoszko <bartoszx.kokoszko@intel.com>

#ifndef __SOF_IPC4_UP_DOWN_MIXER_H__
#define __SOF_IPC4_UP_DOWN_MIXER_H__

#include <ipc4/base-config.h>

/**
 *  \brief bits field map which helps to describe each channel location a the data stream buffer
 */
typedef uint32_t channel_map;

enum up_down_mix_coeff_select {
	/**< module will use default coeffs */
	DEFAULT_COEFFICIENTS = 0,
	/**< custom coeffs are required */
	CUSTOM_COEFFICIENTS,
	/**< module will use default coeffs and channel_map as the output channel map */
	DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP,
	/**< custom coeffs are required, channel_map is the output channel map */
	CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP
};

#define UP_DOWN_MIX_COEFFS_LENGTH       8
#define IPC4_UP_DOWN_MIXER_MODULE_OUTPUT_PINS_COUNT	1

struct ipc4_up_down_mixer_module_cfg {
	struct ipc4_base_module_cfg base_cfg;

	/*
	 * Output Channel Configuration: mono, stereo, 5.1 or 7.1.
	 * Together with base_cfg.audio_fmt.ch_cfg it determines the conversion.
	 */
	enum ipc4_channel_config out_channel_config;

	/**< Selects which coeffs are going to be used by UpDownMixer. */
	enum up_down_mix_coeff_select coefficients_select;

	/*
	 * Used when coefficients_select is CUSTOM_COEFFICIENTS or
	 * CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP: Q1.31 downmix weights for the
	 * mono and stereo outputs, indexed by enum ipc4_channel_index:
	 * 0 Left, 1 Center, 2 Right, 3 Left Surround (Center Surround for 4.0),
	 * 4 Right Surround, 5 Left Side, 6 Right Side, 7 Low Frequency Effects.
	 * For a stereo output each left channel goes to the left output, each
	 * right channel to the right output, and the center, the 4.0 center
	 * surround and the LFE go to both outputs with the same weight. For a
	 * mono output all channels are summed with their weights. A 5.0 or 5.1
	 * input whose channel map names the side pair instead of the surround
	 * pair uses weights 5 and 6 for it. Any Q1.31
	 * value is accepted; outputs whose weights sum above 1.0 saturate.
	 * Custom coefficients are rejected for 5.1 and 7.1 outputs, and they
	 * are not used to copy mono, dual mono and stereo to stereo, or mono
	 * to mono.
	 */
	int32_t coefficients[UP_DOWN_MIX_COEFFS_LENGTH];

	/*
	 * Used when coefficients_select is DEFAULT_COEFFICIENTS_WITH_CHANNEL_MAP
	 * or CUSTOM_COEFFICIENTS_WITH_CHANNEL_MAP: the output channel map,
	 * which must contain every channel of out_channel_config. Otherwise
	 * the default map of out_channel_config is used. The input channel map
	 * is base_cfg.audio_fmt.ch_map.
	 */
	channel_map channel_map;
} __packed __aligned(8);

#endif /* __SOF_IPC4_UP_DOWN_MIXER_H__ */
