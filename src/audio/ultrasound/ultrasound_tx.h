/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __SOF_AUDIO_ULTRASOUND_TX_H__
#define __SOF_AUDIO_ULTRASOUND_TX_H__

#include <stdbool.h>
#include <stdint.h>
#include <sof/audio/format.h>
#include <user/ultrasound.h>

/* Default -18 dBFS in Q1.31: round(10^(-18/20) * 2^31) — inaudible at 20 kHz, strong DMIC SNR */
#define US_TX_DEFAULT_AMPLITUDE_Q31	270349788
#define US_TX_DEFAULT_CARRIER_HZ	20000
#define US_TX_DEFAULT_RAMP_MS		10

/* Approach B default low-power duty-cycling window (96 ms burst every 250 ms = 38.4% duty) */
#define US_TX_LP_DUTY_PERIOD_MS		250
#define US_TX_LP_DUTY_ON_MS		96

struct ultrasound_tx_data {
	struct sof_ultrasound_tx_config cfg;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t frame_bytes;
	enum sof_ipc_frame format;
	bool is_standalone;

	uint32_t phase[SOF_ULTRASOUND_MAX_CHANNELS];
	uint32_t phase_inc[SOF_ULTRASOUND_MAX_CHANNELS];
	int32_t env_q31;
	int32_t target_env_q31;
	int32_t ramp_step_q31;

	/* 4th-order (2-biquad) 14 kHz ultrasonic-guard LPF state per channel (Q27) */
	int32_t lpf_z[SOF_ULTRASOUND_MAX_CHANNELS][2][2];

	/* Approach B click-free duty-cycle burst generator */
	uint32_t duty_period_samples;
	uint32_t duty_on_samples;
	uint32_t duty_sample_pos;
	uint32_t duty_bursts;
	uint64_t frames_generated;
	bool presence_boost;
	bool last_boosted;
	bool boost_logged;
};

void sys_comp_module_ultrasound_tx_interface_init(void);

#endif /* __SOF_AUDIO_ULTRASOUND_TX_H__ */
