/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2026 Sound Open Firmware (SOF) Project
 */

#ifndef __PLATFORM_WAVESHARE_CODEC_H__
#define __PLATFORM_WAVESHARE_CODEC_H__

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Initialize onboard CH32V003 IO expander, ES8311 DAC, and ES7210 ADC.
 *
 * Requires I2S0 MCLK (256 * sample_rate) to already be running on GPIO 10.
 *
 * @param sample_rate Audio sample rate in Hz (e.g. 48000).
 * @return 0 on success, negative errno on failure.
 */
int waveshare_codec_init(uint32_t sample_rate);

/**
 * @brief Reconfigure ES8311 and ES7210 clocks for a new sample rate.
 *
 * @param sample_rate Audio sample rate in Hz (e.g. 48000, 44100, 32000, 24000, 16000, 8000).
 * @return 0 on success, negative errno on failure.
 */
int waveshare_codec_set_rate(uint32_t sample_rate);

/**
 * @brief Enable or disable the onboard NS4150B speaker power amplifier via CH32V003 EXIO4.
 *
 * @param enable True to enable speaker amplifier, false to mute/disable.
 * @return 0 on success, negative errno on failure.
 */
int waveshare_pa_enable(bool enable);

#endif /* __PLATFORM_WAVESHARE_CODEC_H__ */
