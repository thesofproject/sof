/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __SOF_AUDIO_ULTRASOUND_RX_H__
#define __SOF_AUDIO_ULTRASOUND_RX_H__

#include <stdbool.h>
#include <stdint.h>
#include <sof/audio/format.h>
#include <sof/math/fft.h>
#include <user/ultrasound.h>
#include "ultrasound_dsp.h"

#define US_RX_HOP_SAMPLES		16	/* 16 ms hop at 1000 Hz baseband */
#define US_RX_WARMUP_MS			600	/* Clear DMIC unmute ramp + in-band NF settle */
#define US_RX_DEFAULT_CARRIER_HZ	20000
#define US_RX_DEFAULT_SNR_THRESH_Q8	(13U << 8)	/* 13.0 dB above local in-band noise floor */
#define US_RX_DEFAULT_MIN_PEAK		800		/* Above live Intel DMIC ambient noise floor */
#define US_RX_MAX_HOP_FREQ_JUMP_MHZ	65000		/* Max 65 Hz Doppler jump per 16 ms hop */
#define US_RX_DEFAULT_COOLDOWN_MS	350
#define US_RX_DEFAULT_TAP_WINDOW_MS	360
#define US_RX_DEFAULT_SWIPE_MIN_LAG_MS	20
#define US_RX_DEFAULT_SWIPE_MAX_LAG_MS	320
#define US_RX_DEFAULT_PRESENCE_TO_MS	3000
#define US_RX_DEFAULT_GAIN_SHIFT	2		/* Q21 baseband scale (full 24-bit dynamic range) */

struct us_rx_channel {
	/* Carrier NCO */
	uint32_t phase;
	uint32_t phase_inc;

	/* 2nd-order CIC decimator (Fs -> 1000 Hz complex baseband, unsigned wrap-safe) */
	uint64_t int1_i;
	uint64_t int2_i;
	uint64_t int1_q;
	uint64_t int2_q;
	uint64_t comb1_i;
	uint64_t comb2_i;
	uint64_t comb1_q;
	uint64_t comb2_q;

	/* 1-pole complex DC blocker (removes static carrier coupling) */
	int64_t dc_i_q8;
	int64_t dc_q_q8;
	bool dc_initialized;

	/* Baseband 64-sample ring buffer */
	int32_t ring_i[US_FFT_SIZE];
	int32_t ring_q[US_FFT_SIZE];
	uint32_t ring_pos;

	/* Adaptive per-sideband in-band noise floors (cancels CIC2 droop & DMIC rolloff tilt) */
	uint32_t noise_floor;
	uint32_t noise_floor_pos;
	uint32_t noise_floor_neg;

	/* Slow per-bin stationary background tracker (Q24.8, notches out steady fans/spurs) */
	uint32_t bin_bg_q8[US_FFT_SIZE];

	/* Per-hop instantaneous detection */
	int8_t hop_dir;		/* +1 approach, -1 recede, 0 none */
	int32_t hop_doppler_mhz;
	int32_t prev_hop_doppler_mhz;
	int8_t prev_hop_dir;
	uint32_t hop_snr_db_q8;
	uint32_t hop_peak_mag;
	uint32_t hop_excess_mag;
	uint32_t last_pos_bin;
	uint32_t last_pos_mag;
	uint32_t last_neg_bin;
	uint32_t last_neg_mag;

	/* Per-channel + -> - Doppler zero-crossing tracker (stereo swipe & tap disambiguation) */
	uint32_t pos_hops;
	uint32_t neg_hops;
	bool had_pos;
	uint64_t first_pos_ms;
	uint64_t last_pos_ms;
	int32_t last_pos_mhz;
	int32_t peak_pos_mhz;
	uint32_t last_pos_snr;
	uint32_t pos_peak_mag;
	uint64_t pos_ex_sum;
	int64_t pos_disp_um;
	uint64_t first_neg_ms;
	int32_t first_neg_mhz;
	int32_t peak_neg_mhz;
	bool zc_valid;
	uint64_t zc_ms_q2;	/* Sub-hop linearly interpolated zero-crossing time (0.25 ms LSB) */
	uint64_t zc_confirm_ms;
	uint32_t zc_gap_ms;
	uint32_t zc_snr_db_q8;
	uint32_t zc_peak_mag;
};

struct us_rx_pending_stroke {
	bool active;
	uint64_t start_ms;
	uint64_t last_active_ms;
	uint32_t active_hops;
	uint32_t both_ch_hops;
	int32_t peak_doppler_mhz;
	uint32_t peak_snr_db_q8;
	uint32_t peak_mag;
	uint32_t carrier_hz;
	int64_t disp_um;
	uint64_t ch_ex_sum[SOF_ULTRASOUND_MAX_CHANNELS];
};

struct ultrasound_rx_data {
	struct sof_ultrasound_rx_config cfg;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t active_channels;
	uint32_t frame_bytes;
	enum sof_ipc_frame format;
	bool is_sink_only;

	uint32_t decim_factor;
	uint32_t decim_count;
	uint32_t hop_count;
	uint64_t total_frames;
	uint64_t bb_ms;
	uint64_t warmup_until_ms;
	bool warmup_logged;

	struct us_rx_channel ch[SOF_ULTRASOUND_MAX_CHANNELS];

	/* SOF math FFT library state (8-byte aligned for HiFi3 ae_int32x2 access) */
	struct icomplex32 fft_in[US_FFT_SIZE] __aligned(8);
	struct icomplex32 fft_out[US_FFT_SIZE] __aligned(8);
	int16_t hann_win[US_FFT_SIZE];
	struct fft_plan *fft_plan;

	/* Presence tracking */
	bool present;
	uint32_t presence_consec;
	uint64_t presence_start_ms;
	uint64_t last_activity_ms;

	/* Gesture state machine */
	uint64_t cooldown_until_ms;
	int8_t tail_suppress_dir;
	uint32_t tail_quiet_hops;
	int8_t stroke_dir;
	int32_t prev_best_doppler_mhz;
	uint32_t stroke_hops;
	struct us_rx_pending_stroke pending_push;
	struct us_rx_pending_stroke pending_pull;

	/* IPC4 notification state */
	uint16_t module_id;
	uint16_t instance_id;
	uint32_t event_seq;
	bool trace_hops;
};

void sys_comp_module_ultrasound_rx_interface_init(void);

#endif /* __SOF_AUDIO_ULTRASOUND_RX_H__ */
