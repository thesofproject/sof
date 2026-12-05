/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 */

#ifndef __USER_ULTRASOUND_H__
#define __USER_ULTRASOUND_H__

#include <stdint.h>

#define SOF_ULTRASOUND_ABI_VERSION		1
#define SOF_ULTRASOUND_EVENT_ABI_VERSION	2
#define SOF_ULTRASOUND_MAX_CHANNELS		2

/* Lower 16 bits of event_id (upper 16 bits = SOF_IPC4_NOTIFY_MODULE_EVENTID_GESTURE_MAGIC_VAL) */
#define SOF_US_EVENT_SUBTYPE_GESTURE		1
#define SOF_US_EVENT_SUBTYPE_PRESENCE		2

/* IPC4 LARGE_CONFIG parameter IDs */
#define SOF_US_TX_PARAM_CONFIG			1
#define SOF_US_RX_PARAM_CONFIG			1

/* ALSA switch control IDs */
#define SOF_US_TX_CTL_BYPASS			0
#define SOF_US_TX_CTL_LOW_POWER_DUTY		1
#define SOF_US_RX_CTL_BYPASS			0
#define SOF_US_RX_CTL_DIAG_DUMP			1

/* TX operating modes */
#define SOF_US_TX_MODE_BYPASS			0
#define SOF_US_TX_MODE_ADDITIVE			1
#define SOF_US_TX_MODE_REPLACE			2

/**
 * enum sof_ultrasound_event_type - Detected ultrasonic gesture / presence event
 */
enum sof_ultrasound_event_type {
	SOF_US_EVT_NONE			= 0,
	SOF_US_EVT_PUSH			= 1,
	SOF_US_EVT_PULL			= 2,
	SOF_US_EVT_TAP			= 3,
	SOF_US_EVT_SWIPE_LEFT		= 4,
	SOF_US_EVT_SWIPE_RIGHT		= 5,
	SOF_US_EVT_PRESENCE_DETECTED	= 6,
	SOF_US_EVT_PRESENCE_LOST	= 7,
};

/**
 * struct sof_ultrasound_event - IPC4 notification payload carried in
 * struct sof_ipc4_notify_module_data.event_data[]
 */
struct sof_ultrasound_event {
	uint32_t version;		/* SOF_ULTRASOUND_EVENT_ABI_VERSION */
	uint32_t event_type;		/* enum sof_ultrasound_event_type */
	int32_t doppler_mhz;		/* signed peak Doppler shift in millihertz */
	int32_t velocity_mm_s;		/* radial velocity in mm/s (+approach, -recede) */
	uint32_t confidence;		/* 0..1000 (0.0% .. 100.0%) */
	uint32_t snr_db_q8;		/* peak SNR above noise floor in Q24.8 dB */
	uint32_t carrier_hz;		/* carrier frequency in Hz */
	uint32_t seq;			/* monotonic sequence counter */
	uint64_t dsp_timestamp_us;	/* monotonic DSP stream timestamp in us */
	/* Event ABI v2: gesture duration, integrated travel & coarse position */
	uint32_t duration_ms;		/* active gesture (or presence) duration in ms */
	int32_t displacement_mm;	/* integrated radial travel in mm (+closer, -farther) */
	int16_t pos_x_permille;		/* coarse lateral balance -1000 (L) .. +1000 (R) */
	int16_t zc_lag_ms_q2;		/* stereo (+ -> -) zero-crossing lag (0.25 ms LSB) */
	uint16_t proximity;		/* coarse reflection proximity score 0..1000 (far..near) */
	uint16_t reserved;		/* alignment padding (0) */
} __attribute__((packed, aligned(4)));

/**
 * struct sof_ultrasound_tx_config - Runtime configuration for ultrasound_tx
 */
struct sof_ultrasound_tx_config {
	uint32_t version;
	uint32_t mode;					/* SOF_US_TX_MODE_* */
	uint32_t carrier_hz[SOF_ULTRASOUND_MAX_CHANNELS]; /* Hz per channel (default 20000) */
	int32_t amplitude_q31;				/* Q1.31 amplitude (default -18 dBFS) */
	uint32_t ramp_ms;				/* fade-in/out duration in ms */
	uint32_t duty_period_ms;			/* 0 = continuous, >0 = pulsed period ms */
	uint32_t duty_on_ms;				/* active burst duration per period ms */
	uint32_t auto_boost_on_presence;		/* 1 = force continuous on RX presence */
} __attribute__((packed, aligned(4)));

/* RX configuration flags */
#define SOF_US_RX_FLAG_SWAP_LR			(1U << 0) /* Swap ch0/ch1 for L/R swipe polarity */

/**
 * struct sof_ultrasound_rx_config - Runtime configuration for ultrasound_rx
 */
struct sof_ultrasound_rx_config {
	uint32_t version;
	uint32_t enable;				/* 1 = active, 0 = bypass */
	uint32_t carrier_hz[SOF_ULTRASOUND_MAX_CHANNELS]; /* Hz per channel (default 20000) */
	uint32_t snr_threshold_q8;			/* Q24.8 dB above noise floor (default 13.5 dB) */
	uint32_t min_peak_level;			/* minimum FFT bin magnitude floor */
	uint32_t cooldown_ms;				/* post-gesture debounce in ms */
	uint32_t tap_window_ms;				/* max PUSH->PULL interval for TAP */
	uint32_t swipe_min_lag_ms;			/* min stereo channel lag for swipe */
	uint32_t swipe_max_lag_ms;			/* max stereo channel lag for swipe */
	uint32_t presence_timeout_ms;			/* idle timeout before PRESENCE_LOST */
	uint32_t input_gain_shift;			/* 0..4 extra post-CIC shift bits (default 2) */
	uint32_t flags;					/* SOF_US_RX_FLAG_* bitmask */
} __attribute__((packed, aligned(4)));

#endif /* __USER_ULTRASOUND_H__ */
