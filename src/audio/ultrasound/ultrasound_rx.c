// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Ultrasonic Doppler gesture & presence detector module (RX) for SOF.
// Supports both hostless terminal sink (1-in/0-out) and passthrough (1-in/1-out)
// modes with full 24-bit Q23 dynamic range for Intel PDM DMICs and Approach B
// in-DSP presence feedback to ultrasound_tx.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/math/window.h>
#include <ipc4/header.h>
#include <ipc4/module.h>
#include <ipc4/notification.h>
#include <rtos/init.h>
#include <rtos/string.h>
#include <errno.h>

#include "ultrasound_common.h"
#include "ultrasound_dsp.h"
#include "ultrasound_rx.h"

SOF_DEFINE_REG_UUID(ultrasound_rx);

LOG_MODULE_REGISTER(ultrasound_rx, CONFIG_SOF_LOG_LEVEL);

static void ultrasound_rx_log_diag(struct comp_dev *dev, struct ultrasound_rx_data *cd,
				   const char *tag)
{
	uint32_t dc0, dc1;

	dc0 = us_mag_u32((int32_t)(cd->ch[0].dc_i_q8 >> 8),
			 (int32_t)(cd->ch[0].dc_q_q8 >> 8));
	dc1 = (cd->active_channels > 1) ?
		us_mag_u32((int32_t)(cd->ch[1].dc_i_q8 >> 8),
			   (int32_t)(cd->ch[1].dc_q_q8 >> 8)) : 0;

	comp_info(dev,
		  "ultrasound_rx [%s]: carrier_dc=[%u,%u] nf=[%u,%u] pos=[b%u:%u,b%u:%u] neg=[b-%u:%u,b-%u:%u] present=%d seq=%u frames=%u",
		  tag, dc0, dc1, cd->ch[0].noise_floor,
		  cd->active_channels > 1 ? cd->ch[1].noise_floor : 0,
		  cd->ch[0].last_pos_bin, cd->ch[0].last_pos_mag,
		  cd->active_channels > 1 ? cd->ch[1].last_pos_bin : 0,
		  cd->active_channels > 1 ? cd->ch[1].last_pos_mag : 0,
		  cd->ch[0].last_neg_bin, cd->ch[0].last_neg_mag,
		  cd->active_channels > 1 ? cd->ch[1].last_neg_bin : 0,
		  cd->active_channels > 1 ? cd->ch[1].last_neg_mag : 0,
		  cd->present, cd->event_seq, (uint32_t)cd->total_frames);
}

static void ultrasound_rx_reset_detector(struct ultrasound_rx_data *cd, bool reset_timestamps)
{
	uint32_t ch;

	memset(cd->ch, 0, sizeof(cd->ch));
	cd->decim_count = 0;
	cd->hop_count = 0;
	if (reset_timestamps) {
		cd->total_frames = 0;
		cd->bb_ms = 0;
	}
	cd->warmup_until_ms = cd->bb_ms + US_RX_WARMUP_MS;
	cd->warmup_logged = false;
	cd->present = false;
	cd->presence_consec = 0;
	cd->presence_start_ms = 0;
	cd->last_activity_ms = 0;
	cd->cooldown_until_ms = 0;
	cd->tail_suppress_dir = 0;
	cd->tail_quiet_hops = 0;
	cd->stroke_dir = 0;
	cd->stroke_hops = 0;
	memset(&cd->pending_push, 0, sizeof(cd->pending_push));
	memset(&cd->pending_pull, 0, sizeof(cd->pending_pull));

	ultrasound_set_presence(false);

	if (cd->sample_rate >= US_BASEBAND_RATE_HZ) {
		cd->decim_factor = cd->sample_rate / US_BASEBAND_RATE_HZ;
		for (ch = 0; ch < SOF_ULTRASOUND_MAX_CHANNELS; ch++)
			cd->ch[ch].phase_inc = us_phase_inc(cd->cfg.carrier_hz[ch],
							    cd->sample_rate);
	}
}

static void ultrasound_rx_reset_state(struct ultrasound_rx_data *cd)
{
	ultrasound_rx_reset_detector(cd, true);
}

struct us_rx_evt_meta {
	uint32_t duration_ms;
	int32_t displacement_mm;
	int16_t pos_x_permille;
	int16_t zc_lag_ms_q2;
	uint32_t peak_mag;
};

static inline int32_t ultrasound_rx_doppler_to_vel_mm_s(int32_t doppler_mhz, uint32_t carrier_hz)
{
	if (!carrier_hz)
		return 0;

	return (int32_t)(((int64_t)doppler_mhz * SPEED_OF_SOUND) /
			 (2LL * (int64_t)carrier_hz));
}

static int16_t ultrasound_rx_calc_pos_x(const struct ultrasound_rx_data *cd,
					uint64_t w0, uint64_t w1)
{
	int64_t sum, diff, val;

	if (cd->active_channels < 2)
		return 0;

	sum = (int64_t)w0 + (int64_t)w1;
	if (sum <= 0)
		return 0;

	diff = (int64_t)w1 - (int64_t)w0;
	if (cd->cfg.flags & SOF_US_RX_FLAG_SWAP_LR)
		diff = -diff;

	val = (diff * 1000LL) / sum;
	if (val > 1000)
		val = 1000;
	else if (val < -1000)
		val = -1000;

	return (int16_t)val;
}

static uint16_t ultrasound_rx_calc_proximity(const struct ultrasound_rx_data *cd,
					     uint32_t peak_mag)
{
	uint32_t db_q8, base;

	if (!peak_mag)
		return 0;

	base = MAX(cd->cfg.min_peak_level, 1U);
	if (peak_mag <= base)
		return 0;

	db_q8 = us_snr_db_q8(peak_mag, base);
	return (uint16_t)MIN(1000U, (db_q8 * 1000U) / (55U << 8));
}

static void ultrasound_rx_emit_event(struct processing_module *mod,
				     struct ultrasound_rx_data *cd,
				     enum sof_ultrasound_event_type evt_type,
				     int32_t doppler_mhz,
				     uint32_t snr_db_q8,
				     uint32_t carrier_hz,
				     const struct us_rx_evt_meta *meta)
{
	struct sof_ultrasound_event ev;
	uint32_t subtype;
	uint32_t event_id;
	uint32_t conf;
	int32_t vel_mm_s = ultrasound_rx_doppler_to_vel_mm_s(doppler_mhz, carrier_hz);
	uint16_t prox = meta ? ultrasound_rx_calc_proximity(cd, meta->peak_mag) : 0;

	/* Map SNR margin above threshold (0..20 dB) into 500..1000 confidence */
	if (snr_db_q8 >= cd->cfg.snr_threshold_q8) {
		uint32_t margin = snr_db_q8 - cd->cfg.snr_threshold_q8;

		conf = 500U + MIN(500U, (margin * 500U) / (20U << 8));
	} else {
		conf = (snr_db_q8 * 500U) / MAX(1U, cd->cfg.snr_threshold_q8);
	}

	ev.version = SOF_ULTRASOUND_EVENT_ABI_VERSION;
	ev.event_type = evt_type;
	ev.doppler_mhz = doppler_mhz;
	ev.velocity_mm_s = vel_mm_s;
	ev.confidence = conf;
	ev.snr_db_q8 = snr_db_q8;
	ev.carrier_hz = carrier_hz;
	ev.seq = ++cd->event_seq;
	ev.dsp_timestamp_us = cd->sample_rate ?
		(cd->total_frames * 1000000ULL) / cd->sample_rate : 0;
	ev.duration_ms = meta ? meta->duration_ms : 0;
	ev.displacement_mm = meta ? meta->displacement_mm : 0;
	ev.pos_x_permille = meta ? meta->pos_x_permille : 0;
	ev.zc_lag_ms_q2 = meta ? meta->zc_lag_ms_q2 : 0;
	ev.proximity = prox;
	ev.reserved = 0;

	subtype = (evt_type == SOF_US_EVT_PRESENCE_DETECTED ||
		   evt_type == SOF_US_EVT_PRESENCE_LOST) ?
		  SOF_US_EVENT_SUBTYPE_PRESENCE : SOF_US_EVENT_SUBTYPE_GESTURE;

	comp_info(mod->dev,
		  "ultrasound evt=%u (%s) seq=%u doppler=%d mHz vel=%d mm/s snr=%u.%02u dB conf=%u dur=%u ms disp=%d mm pos_x=%d prox=%u",
		  evt_type, ultrasound_event_type_str(evt_type), ev.seq, doppler_mhz, vel_mm_s,
		  snr_db_q8 >> 8, ((snr_db_q8 & 0xFFU) * 100U) >> 8, conf,
		  ev.duration_ms, ev.displacement_mm, ev.pos_x_permille, ev.proximity);

	ultrasound_notify_event(&ev);

#if IS_ENABLED(CONFIG_COMP_BASEFW_IPC4)
	event_id = SOF_IPC4_NOTIFY_MODULE_EVENTID_GESTURE_MAGIC_VAL | subtype;
	if (!send_module_notif_msg(cd->module_id, cd->instance_id, event_id,
				   &ev, sizeof(ev)))
		comp_warn(mod->dev, "ultrasound_rx: failed to send IPC4 notification");
#else
	ARG_UNUSED(subtype);
	ARG_UNUSED(event_id);
#endif
}

static void ultrasound_rx_analyze_channel(struct ultrasound_rx_data *cd, uint32_t ch_idx)
{
	struct us_rx_channel *c = &cd->ch[ch_idx];
	uint32_t mag[US_FFT_SIZE];
	uint64_t nf_pos_sum = 0, nf_neg_sum = 0;
	uint32_t nf_pos_cnt = 0, nf_neg_cnt = 0;
	uint32_t cur_nf_pos, cur_nf_neg, eff_nf_pos, eff_nf_neg;
	uint32_t pos_mag = 0, neg_mag = 0;
	uint32_t pos_snr = 0, neg_snr = 0;
	uint32_t max_abs = 0;
	int pos_bin = 0, neg_bin = 0;
	int k;

	/* Window oldest-to-newest 64 baseband samples with SOF Hann window */
	for (k = 0; k < US_FFT_SIZE; k++) {
		uint32_t idx = (c->ring_pos + (uint32_t)k) & (US_FFT_SIZE - 1);
		int32_t w = cd->hann_win[k];
		int32_t r = (int32_t)(((int64_t)c->ring_i[idx] * w) >> 15);
		int32_t im = (int32_t)(((int64_t)c->ring_q[idx] * w) >> 15);
		uint32_t ar = (r < 0) ? (uint32_t)(-(int64_t)r) : (uint32_t)r;
		uint32_t ai = (im < 0) ? (uint32_t)(-(int64_t)im) : (uint32_t)im;

		cd->fft_in[k].real = r;
		cd->fft_in[k].imag = im;
		if (ar > max_abs)
			max_abs = ar;
		if (ai > max_abs)
			max_abs = ai;
	}

	if (!max_abs) {
		memset(mag, 0, sizeof(mag));
	} else {
		/*
		 * Block-normalize into Q1.31 before SOF's 32-bit FFT (which scales
		 * input by 1/N internally) and undo net_shift = bshift - log2(N) to
		 * recover unscaled DFT magnitudes for min_peak_level comparison.
		 */
		int bshift = (max_abs >= 0x40000000U) ? 0 : norm_int32((int32_t)max_abs);
		int net_shift = bshift - US_FFT_LOG2;

		if (bshift > 0) {
			for (k = 0; k < US_FFT_SIZE; k++) {
				struct icomplex32 *in = &cd->fft_in[k];

				in->real = (int32_t)((uint32_t)in->real << bshift);
				in->imag = (int32_t)((uint32_t)in->imag << bshift);
			}
		}

		fft_execute_32(cd->fft_plan, false);

		for (k = 0; k < US_FFT_SIZE; k++) {
			uint32_t m = us_mag_u32(cd->fft_out[k].real, cd->fft_out[k].imag);

			if (net_shift > 0) {
				mag[k] = (uint32_t)(((uint64_t)m +
						     (1ULL << (net_shift - 1))) >> net_shift);
			} else if (net_shift < 0) {
				uint64_t scaled = (uint64_t)m << (-net_shift);

				mag[k] = (scaled > UINT32_MAX) ? UINT32_MAX : (uint32_t)scaled;
			} else {
				mag[k] = m;
			}
		}
	}

	/*
	 * Positive Doppler band: bins 2..16 (+31.25 Hz .. +250 Hz).
	 * Score each bin by excess ratio above both broadband floor and slow per-bin
	 * stationary background so steady narrowband clutter (cooling fans, board AM
	 * spurs) cannot mask transient hand reflections or trigger false gestures.
	 */
	uint64_t best_pos_ratio = 0;
	uint64_t best_neg_ratio = 0;

	for (k = 2; k <= 16; k++) {
		uint32_t floor_k = MAX(MAX(c->noise_floor_pos, c->bin_bg_q8[k] >> 8), 1U);
		uint64_t ratio_q16 = ((uint64_t)mag[k] << 16) / floor_k;

		if (ratio_q16 > best_pos_ratio) {
			best_pos_ratio = ratio_q16;
			pos_mag = mag[k];
			pos_bin = k;
		}
	}

	/* Negative Doppler band: bins 48..62 (-250 Hz .. -31.25 Hz) */
	for (k = 48; k <= 62; k++) {
		uint32_t floor_k = MAX(MAX(c->noise_floor_neg, c->bin_bg_q8[k] >> 8), 1U);
		uint64_t ratio_q16 = ((uint64_t)mag[k] << 16) / floor_k;

		if (ratio_q16 > best_neg_ratio) {
			best_neg_ratio = ratio_q16;
			neg_mag = mag[k];
			neg_bin = k;
		}
	}

	/*
	 * Per-sideband local in-band noise floor (excluding +/-2 bins around each peak).
	 * Measuring noise right inside each Doppler band cancels both 2nd-order CIC
	 * passband droop (-5 dB at outer bins) and Intel PDM DMIC passband rolloff
	 * tilt above 20 kHz, preventing colored-noise PULL bias and false SNR inflation.
	 */
	for (k = 2; k <= 19; k++) {
		if (pos_bin > 0 && k >= pos_bin - 2 && k <= pos_bin + 2)
			continue;
		nf_pos_sum += mag[k];
		nf_pos_cnt++;
	}
	for (k = 45; k <= 62; k++) {
		if (neg_bin > 0 && k >= neg_bin - 2 && k <= neg_bin + 2)
			continue;
		nf_neg_sum += mag[k];
		nf_neg_cnt++;
	}

	cur_nf_pos = nf_pos_cnt ? (uint32_t)(nf_pos_sum / nf_pos_cnt) : 1U;
	cur_nf_neg = nf_neg_cnt ? (uint32_t)(nf_neg_sum / nf_neg_cnt) : 1U;

	/*
	 * Track steady-state per-sideband noise floor with slew-limited upward growth
	 * so wide-band Doppler smear from strong hand gestures cannot inflate one
	 * sideband's steady floor above the other or blind subsequent hops, while
	 * eff_nf = MAX(steady_nf, cur_nf) still provides instant broadband clap gating.
	 */
	if (c->noise_floor_pos == 0 || cd->bb_ms < cd->warmup_until_ms) {
		c->noise_floor_pos = c->noise_floor_pos ?
			((3U * c->noise_floor_pos) + cur_nf_pos) >> 2 : cur_nf_pos;
		c->noise_floor_neg = c->noise_floor_neg ?
			((3U * c->noise_floor_neg) + cur_nf_neg) >> 2 : cur_nf_neg;
	} else {
		if (cur_nf_pos <= c->noise_floor_pos) {
			c->noise_floor_pos -= (c->noise_floor_pos - cur_nf_pos) >> 4;
		} else {
			uint32_t step = (cur_nf_pos - c->noise_floor_pos) >> 4;
			uint32_t cap = MAX(c->noise_floor_pos >> 5, 4U);

			c->noise_floor_pos += MIN(step, cap);
		}
		if (cur_nf_neg <= c->noise_floor_neg) {
			c->noise_floor_neg -= (c->noise_floor_neg - cur_nf_neg) >> 4;
		} else {
			uint32_t step = (cur_nf_neg - c->noise_floor_neg) >> 4;
			uint32_t cap = MAX(c->noise_floor_neg >> 5, 4U);

			c->noise_floor_neg += MIN(step, cap);
		}
	}
	c->noise_floor = (c->noise_floor_pos + c->noise_floor_neg) >> 1;

	/* Instantaneous floor guard rejects sudden broadband impulses & DMIC ramp jumps */
	eff_nf_pos = MAX(MAX(c->noise_floor_pos, cur_nf_pos), 1U);
	eff_nf_neg = MAX(MAX(c->noise_floor_neg, cur_nf_neg), 1U);

	c->last_pos_bin = (uint32_t)pos_bin;
	c->last_pos_mag = pos_mag;
	c->last_neg_bin = neg_bin ? (uint32_t)(US_FFT_SIZE - neg_bin) : 0U;
	c->last_neg_mag = neg_mag;

	uint32_t pos_bg = (pos_bin > 0) ? (c->bin_bg_q8[pos_bin] >> 8) : 1U;
	uint32_t neg_bg = (neg_bin > 0) ? (c->bin_bg_q8[neg_bin] >> 8) : 1U;
	uint32_t pos_floor = MAX(eff_nf_pos, pos_bg);
	uint32_t neg_floor = MAX(eff_nf_neg, neg_bg);
	uint32_t pos_rel_floor = MAX(MAX(c->noise_floor_pos, pos_bg), 1U);
	uint32_t neg_rel_floor = MAX(MAX(c->noise_floor_neg, neg_bg), 1U);
	uint32_t pos_rel_snr = 0, neg_rel_snr = 0;

	if (pos_bin > 0) {
		pos_snr = us_snr_db_q8(pos_mag, pos_floor);
		pos_rel_snr = us_snr_db_q8(pos_mag, pos_rel_floor);
	}
	if (neg_bin > 0) {
		neg_snr = us_snr_db_q8(neg_mag, neg_floor);
		neg_rel_snr = us_snr_db_q8(neg_mag, neg_rel_floor);
	}

	{
		uint32_t pe = (pos_mag > pos_floor) ? (pos_mag - pos_floor) : 0U;
		uint32_t ne = (neg_mag > neg_floor) ? (neg_mag - neg_floor) : 0U;

		c->hop_excess_mag = MAX(pe, ne);
	}

	/*
	 * Update per-bin stationary background tracker after scoring the current hop:
	 * - Warmup: fast convergence (~128 ms tau) to learn steady fans/board spurs.
	 * - Steady state: fast downward recovery (~0.5 s tau) and strictly slew-limited
	 *   upward tracking (~steady_nf/32 per hop) so strong transient hand gestures
	 *   never inflate bin_bg and blind subsequent gestures, while continuous
	 *   narrowband fans/spurs are still notched out cleanly.
	 */
	{
		bool in_warmup = (cd->bb_ms < cd->warmup_until_ms);
		uint32_t max_up_pos_q8 = MAX(c->noise_floor_pos << 3, 1024U);
		uint32_t max_up_neg_q8 = MAX(c->noise_floor_neg << 3, 1024U);

		for (k = 2; k <= 16; k++) {
			uint64_t m_q8 = (uint64_t)mag[k] << 8;
			uint32_t clamped = (m_q8 > UINT32_MAX) ? UINT32_MAX : (uint32_t)m_q8;
			uint32_t cur = c->bin_bg_q8[k];

			if (cur == 0) {
				c->bin_bg_q8[k] = clamped;
			} else if (in_warmup) {
				c->bin_bg_q8[k] = (uint32_t)((int64_t)cur +
							     (((int64_t)clamped - (int64_t)cur) >> 3));
			} else if (clamped <= cur) {
				c->bin_bg_q8[k] = cur - ((cur - clamped) >> 5);
			} else {
				uint32_t step = (clamped - cur) >> 7;

				if (step > max_up_pos_q8)
					step = max_up_pos_q8;
				c->bin_bg_q8[k] = (cur > UINT32_MAX - step) ?
						  UINT32_MAX : (cur + step);
			}
		}
		for (k = 48; k <= 62; k++) {
			uint64_t m_q8 = (uint64_t)mag[k] << 8;
			uint32_t clamped = (m_q8 > UINT32_MAX) ? UINT32_MAX : (uint32_t)m_q8;
			uint32_t cur = c->bin_bg_q8[k];

			if (cur == 0) {
				c->bin_bg_q8[k] = clamped;
			} else if (in_warmup) {
				c->bin_bg_q8[k] = (uint32_t)((int64_t)cur +
							     (((int64_t)clamped - (int64_t)cur) >> 3));
			} else if (clamped <= cur) {
				c->bin_bg_q8[k] = cur - ((cur - clamped) >> 5);
			} else {
				uint32_t step = (clamped - cur) >> 7;

				if (step > max_up_neg_q8)
					step = max_up_neg_q8;
				c->bin_bg_q8[k] = (cur > UINT32_MAX - step) ?
						  UINT32_MAX : (cur + step);
			}
		}
	}

	c->hop_dir = 0;
	c->hop_doppler_mhz = 0;
	c->hop_snr_db_q8 = 0;
	c->hop_peak_mag = 0;

	/*
	 * Compare sidebands using steady-floor normalized SNR (pos_rel_snr vs neg_rel_snr)
	 * so wide-band Doppler spread on the active sideband cannot let a weak opposite-side
	 * artifact invert hop_dir, while still requiring >= snr_threshold_q8 against the
	 * instantaneous broadband floor (eff_nf) and >= 3.0 dB sideband asymmetry.
	 */
	if (pos_rel_snr >= neg_rel_snr && pos_bin > 0) {
		if (pos_mag >= cd->cfg.min_peak_level &&
		    pos_snr >= cd->cfg.snr_threshold_q8 &&
		    pos_rel_snr >= neg_rel_snr + (3U << 8)) {
			int64_t m_prev = mag[(pos_bin - 1) & (US_FFT_SIZE - 1)];
			int64_t m_cur = mag[pos_bin];
			int64_t m_next = mag[(pos_bin + 1) & (US_FFT_SIZE - 1)];
			int64_t denom = 2LL * (m_prev - 2LL * m_cur + m_next);
			int64_t delta_q10 = 0;

			if (denom < 0) {
				delta_q10 = ((m_prev - m_next) << 10) / denom;
				if (delta_q10 > 512)
					delta_q10 = 512;
				else if (delta_q10 < -512)
					delta_q10 = -512;
			}

			c->hop_dir = 1;
			c->hop_snr_db_q8 = pos_snr;
			c->hop_peak_mag = pos_mag;
			c->hop_doppler_mhz = (int32_t)((((int64_t)pos_bin << 10) + delta_q10) *
						       US_BASEBAND_RATE_HZ * 1000LL /
						       (US_FFT_SIZE * 1024LL));
		}
	} else if (neg_rel_snr > pos_rel_snr && neg_bin > 0) {
		if (neg_mag >= cd->cfg.min_peak_level &&
		    neg_snr >= cd->cfg.snr_threshold_q8 &&
		    neg_rel_snr >= pos_rel_snr + (3U << 8)) {
			int64_t m_prev = mag[(neg_bin - 1) & (US_FFT_SIZE - 1)];
			int64_t m_cur = mag[neg_bin];
			int64_t m_next = mag[(neg_bin + 1) & (US_FFT_SIZE - 1)];
			int64_t denom = 2LL * (m_prev - 2LL * m_cur + m_next);
			int64_t delta_q10 = 0;
			int64_t signed_bin = (int64_t)neg_bin - US_FFT_SIZE;

			if (denom < 0) {
				delta_q10 = ((m_prev - m_next) << 10) / denom;
				if (delta_q10 > 512)
					delta_q10 = 512;
				else if (delta_q10 < -512)
					delta_q10 = -512;
			}

			c->hop_dir = -1;
			c->hop_snr_db_q8 = neg_snr;
			c->hop_peak_mag = neg_mag;
			c->hop_doppler_mhz = (int32_t)(((signed_bin << 10) + delta_q10) *
						       US_BASEBAND_RATE_HZ * 1000LL /
						       (US_FFT_SIZE * 1024LL));
		}
	}
}

static void ultrasound_rx_clear_gestures(struct ultrasound_rx_data *cd)
{
	uint32_t ch;

	cd->stroke_dir = 0;
	cd->stroke_hops = 0;
	cd->pending_push.active = false;
	cd->pending_pull.active = false;

	for (ch = 0; ch < SOF_ULTRASOUND_MAX_CHANNELS; ch++) {
		cd->ch[ch].pos_hops = 0;
		cd->ch[ch].neg_hops = 0;
		cd->ch[ch].had_pos = false;
		cd->ch[ch].zc_valid = false;
	}
}

static inline bool ultrasound_rx_push_qualified(const struct ultrasound_rx_data *cd)
{
	return cd->pending_push.active &&
	       cd->pending_push.active_hops >= 6U &&
	       cd->pending_push.peak_doppler_mhz >= 25000 &&
	       (cd->active_channels < 2 || cd->pending_push.both_ch_hops >= 3U);
}

static void ultrasound_rx_emit_pending_push(struct processing_module *mod,
					    struct ultrasound_rx_data *cd,
					    uint64_t now_ms,
					    int8_t tail_dir)
{
	struct us_rx_evt_meta meta = {
		.duration_ms = (uint32_t)(cd->pending_push.last_active_ms -
			cd->pending_push.start_ms + US_RX_HOP_SAMPLES),
		.displacement_mm = (int32_t)(cd->pending_push.disp_um / 1000LL),
		.pos_x_permille = ultrasound_rx_calc_pos_x(
			cd, cd->pending_push.ch_ex_sum[0],
			cd->pending_push.ch_ex_sum[1]),
		.peak_mag = cd->pending_push.peak_mag,
	};

	ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PUSH,
				 cd->pending_push.peak_doppler_mhz,
				 cd->pending_push.peak_snr_db_q8,
				 cd->pending_push.carrier_hz, &meta);
	ultrasound_rx_clear_gestures(cd);
	cd->cooldown_until_ms = now_ms + cd->cfg.cooldown_ms;
	cd->tail_suppress_dir = tail_dir;
	cd->tail_quiet_hops = 0;
}

static void ultrasound_rx_run_hop(struct processing_module *mod, struct ultrasound_rx_data *cd)
{
	uint64_t now_ms = cd->bb_ms;
	int8_t best_dir = 0;
	int32_t best_doppler = 0;
	uint32_t best_snr = 0;
	uint32_t best_peak_mag = 0;
	uint32_t best_carrier = cd->cfg.carrier_hz[0];
	bool any_activity = false;
	bool coherent_activity = false;
	bool zc_pending = false;
	uint32_t push_quiet_ms;
	uint32_t ch;

	for (ch = 0; ch < cd->active_channels; ch++) {
		ultrasound_rx_analyze_channel(cd, ch);
		if (cd->ch[ch].hop_dir != 0) {
			any_activity = true;
			if (cd->ch[ch].hop_snr_db_q8 > best_snr) {
				best_snr = cd->ch[ch].hop_snr_db_q8;
				best_dir = cd->ch[ch].hop_dir;
				best_doppler = cd->ch[ch].hop_doppler_mhz;
				best_peak_mag = cd->ch[ch].hop_peak_mag;
				best_carrier = cd->cfg.carrier_hz[ch];
			}
		}
	}

	/* Allow CIC + DC blocker + noise floor to settle at stream startup or re-enable */
	if (now_ms < cd->warmup_until_ms)
		return;

	if (!cd->warmup_logged) {
		cd->warmup_logged = true;
		ultrasound_rx_log_diag(mod->dev, cd, "warmup");
	}

	if (cd->trace_hops && any_activity) {
		comp_info(mod->dev,
			  "HOP t=%u c0(d=%d f=%d snr=%u pk=%u ex=%u) c1(d=%d f=%d snr=%u pk=%u ex=%u)",
			  (uint32_t)now_ms,
			  cd->ch[0].hop_dir, cd->ch[0].hop_doppler_mhz / 1000,
			  cd->ch[0].hop_snr_db_q8 >> 8, cd->ch[0].hop_peak_mag,
			  cd->ch[0].hop_excess_mag,
			  cd->active_channels > 1 ? cd->ch[1].hop_dir : 0,
			  cd->active_channels > 1 ? cd->ch[1].hop_doppler_mhz / 1000 : 0,
			  cd->active_channels > 1 ? (cd->ch[1].hop_snr_db_q8 >> 8) : 0,
			  cd->active_channels > 1 ? cd->ch[1].hop_peak_mag : 0,
			  cd->active_channels > 1 ? cd->ch[1].hop_excess_mag : 0);
	}

	/* 1. Presence tracking + Approach B TX auto-boost feedback (require coherent hops) */
	if (any_activity) {
		int32_t df = best_doppler - cd->prev_best_doppler_mhz;

		if (df < 0)
			df = -df;
		if (cd->presence_consec == 0 || df <= US_RX_MAX_HOP_FREQ_JUMP_MHZ)
			cd->presence_consec++;
		else
			cd->presence_consec = 1;
		cd->prev_best_doppler_mhz = best_doppler;

		if (cd->presence_consec >= 2) {
			coherent_activity = true;
			cd->last_activity_ms = now_ms;
		}

		if (!cd->present && cd->presence_consec >= 3) {
			struct us_rx_evt_meta meta = {
				.pos_x_permille = ultrasound_rx_calc_pos_x(
					cd, cd->ch[0].hop_excess_mag,
					cd->active_channels > 1 ? cd->ch[1].hop_excess_mag : 0),
				.peak_mag = best_peak_mag,
			};

			cd->present = true;
			cd->presence_start_ms = now_ms;
			ultrasound_set_presence(true);
			ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PRESENCE_DETECTED,
						 best_doppler, best_snr, best_carrier, &meta);
		}
	} else {
		cd->presence_consec = 0;
	}

	if (cd->present && !coherent_activity &&
	    (now_ms - cd->last_activity_ms) >= cd->cfg.presence_timeout_ms) {
		struct us_rx_evt_meta meta = {
			.duration_ms = (cd->presence_start_ms && now_ms >= cd->presence_start_ms) ?
				       (uint32_t)(now_ms - cd->presence_start_ms) : 0U,
		};

		cd->present = false;
		cd->presence_start_ms = 0;
		ultrasound_set_presence(false);
		ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PRESENCE_LOST,
					 0, 0, cd->cfg.carrier_hz[0], &meta);
	}

	/*
	 * Track continuous trailing motion after emitting a gesture so a single long
	 * pull or swipe exit tail cannot re-fire duplicate PULL events once cooldown
	 * elapses; re-arms after 4 hops (64 ms) without that trailing direction.
	 */
	if (cd->tail_suppress_dir != 0) {
		if (best_dir == cd->tail_suppress_dir) {
			cd->tail_quiet_hops = 0;
		} else {
			cd->tail_quiet_hops++;
			if (cd->tail_quiet_hops >= 4) {
				cd->tail_suppress_dir = 0;
				cd->tail_quiet_hops = 0;
			}
		}
	}

	/* 2. Cooldown guard & continuous-stroke tail suppression */
	if (now_ms < cd->cooldown_until_ms ||
	    (cd->tail_suppress_dir != 0 && best_dir == cd->tail_suppress_dir)) {
		ultrasound_rx_clear_gestures(cd);
		return;
	}

	/*
	 * 3. Stereo (+ -> -) Doppler zero-crossing swipe & tap classifier.
	 * As a hand swipes laterally past mic 0 then mic 1, the ellipsoidal path length
	 * (tx -> hand -> mic_i) reaches its minimum (Doppler crosses + -> -) at mic 0
	 * before mic 1 (zc_lag = t_zc1 - t_zc0 > 0 for L->R, < 0 for R->L), whereas a
	 * radial Tap crosses simultaneously on both mics (|zc_lag| <= 6 ms).
	 * Unlike onset/envelope lag, Doppler zero-crossing time is invariant to acoustic
	 * standing-wave amplitude fringes and never misfires on pure Push/Pull strokes.
	 */
	if (cd->active_channels == 2) {
		for (ch = 0; ch < 2; ch++) {
			struct us_rx_channel *c = &cd->ch[ch];

			if (c->hop_dir > 0) {
				int64_t hop_disp = (int64_t)ultrasound_rx_doppler_to_vel_mm_s(
					c->hop_doppler_mhz, cd->cfg.carrier_hz[ch]) *
					US_RX_HOP_SAMPLES;

				c->pos_hops++;
				c->neg_hops = 0;
				if (c->pos_hops >= 2 || (c->had_pos && !c->zc_valid)) {
					if (!c->had_pos || c->zc_valid) {
						c->first_pos_ms = (now_ms >= US_RX_HOP_SAMPLES) ?
								  (now_ms - US_RX_HOP_SAMPLES) : 0;
						c->last_pos_snr = c->hop_snr_db_q8;
						c->peak_pos_mhz = c->hop_doppler_mhz;
						c->pos_peak_mag = c->hop_peak_mag;
						c->pos_ex_sum = c->hop_excess_mag;
						c->pos_disp_um = 2LL * hop_disp;
					} else {
						c->last_pos_snr = MAX(c->last_pos_snr,
								      c->hop_snr_db_q8);
						if (c->hop_doppler_mhz > c->peak_pos_mhz)
							c->peak_pos_mhz = c->hop_doppler_mhz;
						if (c->hop_peak_mag > c->pos_peak_mag)
							c->pos_peak_mag = c->hop_peak_mag;
						c->pos_ex_sum += c->hop_excess_mag;
						c->pos_disp_um += hop_disp;
					}
					c->had_pos = true;
					c->last_pos_ms = now_ms;
					c->last_pos_mhz = c->hop_doppler_mhz;
					c->zc_valid = false;
				}
			} else if (c->hop_dir < 0) {
				int32_t neg_abs = -c->hop_doppler_mhz;

				c->pos_hops = 0;
				c->neg_hops++;
				if (c->neg_hops == 1) {
					c->first_neg_ms = now_ms;
					c->first_neg_mhz = c->hop_doppler_mhz;
					c->peak_neg_mhz = neg_abs;
				} else if (neg_abs > c->peak_neg_mhz) {
					c->peak_neg_mhz = neg_abs;
				}
				if (c->had_pos && !c->zc_valid && c->neg_hops >= 2) {
					uint64_t gap = c->first_neg_ms - c->last_pos_ms;
					uint32_t max_gap = MIN(cd->cfg.tap_window_ms, 160U);

					if (gap > 0 && gap <= max_gap) {
						uint64_t fp = (uint64_t)MAX(c->last_pos_mhz, 1);
						uint64_t fn = (uint64_t)MAX(-c->first_neg_mhz, 1);

						c->zc_ms_q2 = (c->last_pos_ms << 2) +
							      ((gap << 2) * fp) / (fp + fn);
						c->zc_valid = true;
						c->zc_confirm_ms = now_ms;
						c->zc_gap_ms = (uint32_t)gap;
						c->zc_snr_db_q8 = MAX(c->last_pos_snr,
								      c->hop_snr_db_q8);
						c->zc_peak_mag = MAX(c->pos_peak_mag,
								     c->hop_peak_mag);
					}
				}
			} else {
				c->pos_hops = 0;
				c->neg_hops = 0;
			}

			if (c->had_pos && !c->zc_valid &&
			    (now_ms - c->last_pos_ms) > cd->cfg.tap_window_ms)
				c->had_pos = false;
		}

		if (cd->ch[0].zc_valid && cd->ch[1].zc_valid) {
			int64_t lag_q2 = (int64_t)cd->ch[1].zc_ms_q2 - (int64_t)cd->ch[0].zc_ms_q2;
			int64_t abs_lag_q2 = (lag_q2 < 0) ? -lag_q2 : lag_q2;
			int64_t min_lag_q2 = (int64_t)cd->cfg.swipe_min_lag_ms << 2;
			int64_t max_lag_q2 = (int64_t)cd->cfg.swipe_max_lag_ms << 2;
			int64_t tap_max_lag_q2 = (int64_t)MIN(cd->cfg.swipe_min_lag_ms, 6U) << 2;
			int32_t avg_doppler = (cd->ch[0].peak_pos_mhz +
					       cd->ch[1].peak_pos_mhz) / 2;
			uint32_t max_snr = MAX(cd->ch[0].zc_snr_db_q8, cd->ch[1].zc_snr_db_q8);
			uint32_t min_snr = MIN(cd->ch[0].zc_snr_db_q8, cd->ch[1].zc_snr_db_q8);
			uint64_t start_ms = MIN(cd->ch[0].first_pos_ms, cd->ch[1].first_pos_ms);
			enum sof_ultrasound_event_type evt = SOF_US_EVT_NONE;
			uint32_t carrier = best_carrier;

			if (cd->cfg.flags & SOF_US_RX_FLAG_SWAP_LR)
				lag_q2 = -lag_q2;

			if (lag_q2 >= min_lag_q2 && lag_q2 <= max_lag_q2) {
				evt = SOF_US_EVT_SWIPE_RIGHT;
				carrier = cd->cfg.carrier_hz[0];
			} else if (-lag_q2 >= min_lag_q2 && -lag_q2 <= max_lag_q2) {
				evt = SOF_US_EVT_SWIPE_LEFT;
				carrier = cd->cfg.carrier_hz[1];
			} else if (abs_lag_q2 <= tap_max_lag_q2 &&
				   cd->ch[0].peak_pos_mhz >= 40000 &&
				   cd->ch[1].peak_pos_mhz >= 40000 &&
				   cd->ch[0].peak_neg_mhz >= 35000 &&
				   cd->ch[1].peak_neg_mhz >= 35000 &&
				   min_snr >= cd->cfg.snr_threshold_q8 + (4U << 8) &&
				   (!cd->pending_push.active ||
				    cd->pending_push.active_hops <= 10U)) {
				/*
				 * Deliberate radial TAP: brief in-and-back jab (<= 160 ms
				 * approach), simultaneous crossing on both mics (<= 6 ms lag),
				 * brisk velocity (>= 40/35 Hz), and +4 dB SNR margin.
				 */
				evt = SOF_US_EVT_TAP;
			}

			if (cd->trace_hops) {
				comp_info(mod->dev,
					  "STEREO_ZC evt=%s lag=%d.%02d ms pos=[%d,%d] neg=[%d,%d] snr=[%u,%u]",
					  ultrasound_event_type_str(evt),
					  (int)(lag_q2 / 4),
					  (int)((lag_q2 < 0 ? -lag_q2 : lag_q2) % 4) * 25,
					  cd->ch[0].peak_pos_mhz / 1000,
					  cd->ch[1].peak_pos_mhz / 1000,
					  cd->ch[0].peak_neg_mhz / 1000,
					  cd->ch[1].peak_neg_mhz / 1000,
					  cd->ch[0].zc_snr_db_q8 >> 8,
					  cd->ch[1].zc_snr_db_q8 >> 8);
			}

			if (evt != SOF_US_EVT_NONE) {
				int64_t clamped_lag = lag_q2;

				if (clamped_lag > INT16_MAX)
					clamped_lag = INT16_MAX;
				else if (clamped_lag < INT16_MIN)
					clamped_lag = INT16_MIN;

				struct us_rx_evt_meta meta = {
					.duration_ms = (now_ms >= start_ms) ?
						(uint32_t)(now_ms - start_ms + US_RX_HOP_SAMPLES) :
						US_RX_HOP_SAMPLES,
					.displacement_mm = (int32_t)(((cd->ch[0].pos_disp_um +
								       cd->ch[1].pos_disp_um) / 2LL) /
								     1000LL),
					.pos_x_permille = ultrasound_rx_calc_pos_x(
						cd, cd->ch[0].pos_ex_sum, cd->ch[1].pos_ex_sum),
					.zc_lag_ms_q2 = (int16_t)clamped_lag,
					.peak_mag = MAX(cd->ch[0].zc_peak_mag,
							cd->ch[1].zc_peak_mag),
				};

				ultrasound_rx_emit_event(mod, cd, evt, avg_doppler, max_snr,
							 carrier, &meta);
				ultrasound_rx_clear_gestures(cd);
				cd->cooldown_until_ms = now_ms + cd->cfg.cooldown_ms;
				cd->tail_suppress_dir = -1;
				cd->tail_quiet_hops = 0;
				return;
			}

			/*
			 * Radial deceleration/recoil after a sustained PUSH (|lag| < swipe_min_lag,
			 * not a brisk TAP): emit PUSH and suppress trailing withdrawal rather than
			 * discarding the completed push stroke.
			 */
			if (abs_lag_q2 < min_lag_q2 && ultrasound_rx_push_qualified(cd)) {
				ultrasound_rx_emit_pending_push(mod, cd, now_ms, -1);
				return;
			}

			/* Ambiguous or sluggish crossing: suppress without firing false TAP */
			ultrasound_rx_clear_gestures(cd);
			return;
		}

		if (cd->ch[0].zc_valid != cd->ch[1].zc_valid) {
			struct us_rx_channel *c_done = cd->ch[0].zc_valid ?
						       &cd->ch[0] : &cd->ch[1];
			struct us_rx_channel *c_wait = cd->ch[0].zc_valid ?
						       &cd->ch[1] : &cd->ch[0];
			uint32_t wait_limit = c_wait->had_pos ? cd->cfg.swipe_max_lag_ms : 128U;

			if ((now_ms - c_done->zc_confirm_ms) < wait_limit) {
				zc_pending = true;
			} else {
				/*
				 * A 1-channel (+ -> -) wobble after a sustained 2-channel PUSH
				 * should still emit the completed PUSH rather than dropping it.
				 */
				if (ultrasound_rx_push_qualified(cd)) {
					ultrasound_rx_emit_pending_push(mod, cd, now_ms, -1);
					return;
				}
				c_done->zc_valid = false;
				c_done->had_pos = false;
				cd->pending_push.active = false;
			}
		}
	}

	/* 4. Push / Pull / Mono-Tap stroke classification (require coherent frequency trajectory) */
	if (best_dir != 0 && best_dir == cd->stroke_dir && cd->presence_consec >= 2) {
		cd->stroke_hops++;
	} else if (best_dir != 0) {
		cd->stroke_dir = best_dir;
		cd->stroke_hops = 1;
	} else {
		cd->stroke_dir = 0;
		cd->stroke_hops = 0;
	}

	if (cd->stroke_hops >= 3) {
		bool stereo_agree = (cd->active_channels < 2) ||
				    (cd->ch[0].hop_dir == cd->stroke_dir &&
				     cd->ch[1].hop_dir == cd->stroke_dir);
		int64_t hop_disp = (int64_t)ultrasound_rx_doppler_to_vel_mm_s(
			best_doppler, best_carrier) * US_RX_HOP_SAMPLES;
		uint64_t ex0 = cd->ch[0].hop_excess_mag;
		uint64_t ex1 = (cd->active_channels > 1) ? cd->ch[1].hop_excess_mag : 0;

		if (cd->stroke_dir > 0) {
			if (!cd->pending_push.active) {
				/*
				 * If a deliberate PULL already qualified and the user reverses
				 * forward before the 64 ms quiet timeout expires, emit the PULL
				 * immediately instead of dropping it.
				 */
				if (cd->pending_pull.active && !zc_pending &&
				    cd->pending_pull.active_hops >= 8U &&
				    cd->pending_pull.peak_doppler_mhz <= -30000 &&
				    (cd->active_channels < 2 || cd->pending_pull.both_ch_hops >= 4U)) {
					struct us_rx_evt_meta meta = {
						.duration_ms = (uint32_t)(cd->pending_pull.last_active_ms -
							cd->pending_pull.start_ms + US_RX_HOP_SAMPLES),
						.displacement_mm = (int32_t)(cd->pending_pull.disp_um / 1000LL),
						.pos_x_permille = ultrasound_rx_calc_pos_x(
							cd, cd->pending_pull.ch_ex_sum[0],
							cd->pending_pull.ch_ex_sum[1]),
						.peak_mag = cd->pending_pull.peak_mag,
					};

					ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PULL,
								 cd->pending_pull.peak_doppler_mhz,
								 cd->pending_pull.peak_snr_db_q8,
								 cd->pending_pull.carrier_hz, &meta);
					ultrasound_rx_clear_gestures(cd);
					cd->cooldown_until_ms = now_ms + cd->cfg.cooldown_ms;
					cd->tail_suppress_dir = -1;
					cd->tail_quiet_hops = 0;
					return;
				}

				uint64_t back = (uint64_t)(cd->stroke_hops - 1U) *
						US_RX_HOP_SAMPLES;

				cd->pending_push.active = true;
				cd->pending_push.start_ms = (now_ms >= back) ? (now_ms - back) : 0;
				cd->pending_push.last_active_ms = now_ms;
				cd->pending_push.active_hops = cd->stroke_hops;
				cd->pending_push.both_ch_hops = stereo_agree ? cd->stroke_hops : 0;
				cd->pending_push.peak_doppler_mhz = best_doppler;
				cd->pending_push.peak_snr_db_q8 = best_snr;
				cd->pending_push.peak_mag = best_peak_mag;
				cd->pending_push.carrier_hz = best_carrier;
				cd->pending_push.disp_um = (int64_t)cd->stroke_hops * hop_disp;
				cd->pending_push.ch_ex_sum[0] = ex0;
				cd->pending_push.ch_ex_sum[1] = ex1;
				cd->pending_pull.active = false;
			} else {
				cd->pending_push.last_active_ms = now_ms;
				cd->pending_push.active_hops++;
				if (stereo_agree)
					cd->pending_push.both_ch_hops++;
				if (best_doppler > cd->pending_push.peak_doppler_mhz)
					cd->pending_push.peak_doppler_mhz = best_doppler;
				if (best_snr > cd->pending_push.peak_snr_db_q8) {
					cd->pending_push.peak_snr_db_q8 = best_snr;
					cd->pending_push.carrier_hz = best_carrier;
				}
				if (best_peak_mag > cd->pending_push.peak_mag)
					cd->pending_push.peak_mag = best_peak_mag;
				cd->pending_push.disp_um += hop_disp;
				cd->pending_push.ch_ex_sum[0] += ex0;
				cd->pending_push.ch_ex_sum[1] += ex1;
			}
		} else {
			if (cd->active_channels == 1 && cd->pending_push.active &&
			    (now_ms - cd->pending_push.last_active_ms) <=
			    MIN(cd->cfg.tap_window_ms, 160U) &&
			    cd->pending_push.peak_doppler_mhz >= 40000 &&
			    -best_doppler >= 35000) {
				int32_t peak_d = cd->pending_push.peak_doppler_mhz;
				uint32_t peak_s = MAX(cd->pending_push.peak_snr_db_q8, best_snr);
				struct us_rx_evt_meta meta = {
					.duration_ms = (uint32_t)(now_ms -
						cd->pending_push.start_ms + US_RX_HOP_SAMPLES),
					.displacement_mm = (int32_t)(cd->pending_push.disp_um /
								     1000LL),
					.peak_mag = MAX(cd->pending_push.peak_mag, best_peak_mag),
				};

				ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_TAP,
							 peak_d, peak_s, best_carrier, &meta);
				ultrasound_rx_clear_gestures(cd);
				cd->cooldown_until_ms = now_ms + cd->cfg.cooldown_ms;
				cd->tail_suppress_dir = -1;
				cd->tail_quiet_hops = 0;
				return;
			}

			if (!cd->pending_pull.active && !cd->pending_push.active) {
				uint64_t back = (uint64_t)(cd->stroke_hops - 1U) *
						US_RX_HOP_SAMPLES;

				cd->pending_pull.active = true;
				cd->pending_pull.start_ms = (now_ms >= back) ? (now_ms - back) : 0;
				cd->pending_pull.last_active_ms = now_ms;
				cd->pending_pull.active_hops = cd->stroke_hops;
				cd->pending_pull.both_ch_hops = stereo_agree ? cd->stroke_hops : 0;
				cd->pending_pull.peak_doppler_mhz = best_doppler;
				cd->pending_pull.peak_snr_db_q8 = best_snr;
				cd->pending_pull.peak_mag = best_peak_mag;
				cd->pending_pull.carrier_hz = best_carrier;
				cd->pending_pull.disp_um = (int64_t)cd->stroke_hops * hop_disp;
				cd->pending_pull.ch_ex_sum[0] = ex0;
				cd->pending_pull.ch_ex_sum[1] = ex1;
			} else if (cd->pending_pull.active) {
				cd->pending_pull.last_active_ms = now_ms;
				cd->pending_pull.active_hops++;
				if (stereo_agree)
					cd->pending_pull.both_ch_hops++;
				if (best_doppler < cd->pending_pull.peak_doppler_mhz)
					cd->pending_pull.peak_doppler_mhz = best_doppler;
				if (best_snr > cd->pending_pull.peak_snr_db_q8) {
					cd->pending_pull.peak_snr_db_q8 = best_snr;
					cd->pending_pull.carrier_hz = best_carrier;
				}
				if (best_peak_mag > cd->pending_pull.peak_mag)
					cd->pending_pull.peak_mag = best_peak_mag;
				cd->pending_pull.disp_um += hop_disp;
				cd->pending_pull.ch_ex_sum[0] += ex0;
				cd->pending_pull.ch_ex_sum[1] += ex1;
			}
		}
	}

	/*
	 * Deferred PUSH emission: wait briefly (~96..100 ms) after approach pauses without
	 * reversing (avoids firing PUSH mid-swipe during a slow approach lead-in) and require
	 * >= 6 active hops (~96 ms, accounting for far-to-near 1/R^4 onset), peak >= 25 Hz,
	 * and stereo agreement >= 3 hops.
	 */
	push_quiet_ms = MIN(MAX(cd->cfg.tap_window_ms / 3U, 80U), 128U);
	if (cd->pending_push.active && !zc_pending &&
	    ((now_ms - cd->pending_push.last_active_ms) >= push_quiet_ms ||
	     (now_ms - cd->pending_push.start_ms) >= 1200U)) {
		if (ultrasound_rx_push_qualified(cd)) {
			ultrasound_rx_emit_pending_push(mod, cd, now_ms, 1);
			return;
		}
		cd->pending_push.active = false;
	}

	/*
	 * Deliberate PULL emission: wait until recede pauses (64 ms) or hits 1200 ms cap
	 * so full pull duration and integrated radial displacement are captured, requiring
	 * >= 8 active hops (~128 ms), peak <= -30 Hz, and stereo agreement >= 4 hops.
	 */
	if (cd->pending_pull.active && !zc_pending &&
	    ((now_ms - cd->pending_pull.last_active_ms) >= 64U ||
	     (now_ms - cd->pending_pull.start_ms) >= 1200U)) {
		if (cd->pending_pull.active_hops >= 8U &&
		    cd->pending_pull.peak_doppler_mhz <= -30000 &&
		    (cd->active_channels < 2 || cd->pending_pull.both_ch_hops >= 4U)) {
			struct us_rx_evt_meta meta = {
				.duration_ms = (uint32_t)(cd->pending_pull.last_active_ms -
					cd->pending_pull.start_ms + US_RX_HOP_SAMPLES),
				.displacement_mm = (int32_t)(cd->pending_pull.disp_um / 1000LL),
				.pos_x_permille = ultrasound_rx_calc_pos_x(
					cd, cd->pending_pull.ch_ex_sum[0],
					cd->pending_pull.ch_ex_sum[1]),
				.peak_mag = cd->pending_pull.peak_mag,
			};

			ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PULL,
						 cd->pending_pull.peak_doppler_mhz,
						 cd->pending_pull.peak_snr_db_q8,
						 cd->pending_pull.carrier_hz, &meta);
			ultrasound_rx_clear_gestures(cd);
			cd->cooldown_until_ms = now_ms + cd->cfg.cooldown_ms;
			cd->tail_suppress_dir = -1;
			cd->tail_quiet_hops = 0;
			return;
		}
		cd->pending_pull.active = false;
	}
}

/* Full 24-bit Q23 complex mixer to preserve low-level acoustic reflections without speech clipping */
static inline void ultrasound_rx_feed_sample_q23(struct ultrasound_rx_data *cd,
						 uint32_t ch_idx, int32_t s_q23)
{
	struct us_rx_channel *c = &cd->ch[ch_idx];
	int32_t cos_v = us_cos_q15(c->phase);
	int32_t sin_v = us_sin_q15(c->phase);
	int64_t mix_i = ((int64_t)s_q23 * cos_v) >> 15;
	int64_t mix_q = -((int64_t)s_q23 * sin_v) >> 15;

	c->phase += c->phase_inc;

	/* 2nd-order CIC integrators at input sample rate (modular uint64_t avoids signed UB) */
	c->int1_i += (uint64_t)mix_i;
	c->int2_i += c->int1_i;
	c->int1_q += (uint64_t)mix_q;
	c->int2_q += c->int1_q;
}

static void ultrasound_rx_finish_frame(struct processing_module *mod,
				       struct ultrasound_rx_data *cd)
{
	uint32_t shift_right;

	cd->total_frames++;
	cd->decim_count++;

	if (cd->decim_count < cd->decim_factor)
		return;

	cd->decim_count = 0;
	cd->bb_ms++;

	/*
	 * 2nd-order CIC combs at 1000 Hz baseband.
	 * s_q23 -> /d2 gives Q23; shift right by (4 - gain_shift) maps:
	 *   gain_shift=0 -> Q19 (same scale as legacy Q15<<4)
	 *   gain_shift=2 -> Q21 (default: 4x extra sensitivity, 63x FFT headroom)
	 *   gain_shift=4 -> Q23 (max sensitivity, 4x FFT headroom)
	 */
	shift_right = (cd->cfg.input_gain_shift >= 4) ? 0 : (4U - cd->cfg.input_gain_shift);

	int64_t d2 = (int64_t)cd->decim_factor * (int64_t)cd->decim_factor;

	for (uint32_t ch = 0; ch < cd->active_channels; ch++) {
		struct us_rx_channel *c = &cd->ch[ch];
		uint64_t c1_i = c->int2_i - c->comb1_i;
		uint64_t c2_i = c1_i - c->comb2_i;
		uint64_t c1_q = c->int2_q - c->comb1_q;
		uint64_t c2_q = c1_q - c->comb2_q;
		int32_t raw_i, raw_q, bb_i, bb_q;

		c->comb1_i = c->int2_i;
		c->comb2_i = c1_i;
		c->comb1_q = c->int2_q;
		c->comb2_q = c1_q;

		raw_i = (int32_t)(((int64_t)c2_i / d2) >> shift_right);
		raw_q = (int32_t)(((int64_t)c2_q / d2) >> shift_right);

		if (!c->dc_initialized) {
			c->dc_i_q8 = (int64_t)raw_i << 8;
			c->dc_q_q8 = (int64_t)raw_q << 8;
			c->dc_initialized = true;
		} else {
			c->dc_i_q8 += (((int64_t)raw_i << 8) - c->dc_i_q8) >> 4;
			c->dc_q_q8 += (((int64_t)raw_q << 8) - c->dc_q_q8) >> 4;
		}

		bb_i = raw_i - (int32_t)(c->dc_i_q8 >> 8);
		bb_q = raw_q - (int32_t)(c->dc_q_q8 >> 8);

		c->ring_i[c->ring_pos] = bb_i;
		c->ring_q[c->ring_pos] = bb_q;
		c->ring_pos = (c->ring_pos + 1U) & (US_FFT_SIZE - 1);
	}

	cd->hop_count++;
	if (cd->hop_count >= US_RX_HOP_SAMPLES) {
		cd->hop_count = 0;
		ultrasound_rx_run_hop(mod, cd);
	}
}

static int ultrasound_rx_process_s16(struct processing_module *mod,
				     struct ultrasound_rx_data *cd,
				     struct sof_source *source,
				     struct sof_sink *sink,
				     uint32_t frames)
{
	const int16_t *x, *x_start, *x_end;
	int16_t *y = NULL, *y_start = NULL, *y_end = NULL;
	size_t x_size, y_size = 0;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int ret;

	ret = source_get_data_s16(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	if (sink) {
		ret = sink_get_buffer_s16(sink, bytes, &y, &y_start, &y_size);
		if (ret) {
			source_release_data(source, 0);
			return ret;
		}
		y_end = y_start + y_size;
	}

	x_end = x_start + x_size;

	while (remaining) {
		uint32_t n = (uint32_t)(x_end - x);

		if (sink)
			n = MIN(n, (uint32_t)(y_end - y));
		n = MIN(n, remaining);

		for (uint32_t i = 0; i < n; i++) {
			int16_t sample = *x++;

			if (sink)
				*y++ = sample;
			if (ch < cd->active_channels)
				ultrasound_rx_feed_sample_q23(cd, ch, (int32_t)sample << 8);
			ch++;
			if (ch == cd->channels) {
				ch = 0;
				ultrasound_rx_finish_frame(mod, cd);
			}
		}

		if (x >= x_end)
			x -= x_size;
		if (sink && y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	source_release_data(source, bytes);
	if (sink)
		sink_commit_buffer(sink, bytes);
	return 0;
}

static int ultrasound_rx_process_s32(struct processing_module *mod,
				     struct ultrasound_rx_data *cd,
				     struct sof_source *source,
				     struct sof_sink *sink,
				     uint32_t frames,
				     bool is_s24)
{
	const int32_t *x, *x_start, *x_end;
	int32_t *y = NULL, *y_start = NULL, *y_end = NULL;
	size_t x_size, y_size = 0;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int ret;

	ret = source_get_data_s32(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	if (sink) {
		ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
		if (ret) {
			source_release_data(source, 0);
			return ret;
		}
		y_end = y_start + y_size;
	}

	x_end = x_start + x_size;

	while (remaining) {
		uint32_t n = (uint32_t)(x_end - x);

		if (sink)
			n = MIN(n, (uint32_t)(y_end - y));
		n = MIN(n, remaining);

		for (uint32_t i = 0; i < n; i++) {
			int32_t sample = *x++;

			if (sink)
				*y++ = sample;
			if (ch < cd->active_channels) {
				int32_t s_q23 = is_s24 ? sign_extend_s24(sample) : (sample >> 8);

				ultrasound_rx_feed_sample_q23(cd, ch, s_q23);
			}
			ch++;
			if (ch == cd->channels) {
				ch = 0;
				ultrasound_rx_finish_frame(mod, cd);
			}
		}

		if (x >= x_end)
			x -= x_size;
		if (sink && y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	source_release_data(source, bytes);
	if (sink)
		sink_commit_buffer(sink, bytes);
	return 0;
}

__cold static int ultrasound_rx_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct ultrasound_rx_data *cd;

	comp_info(dev, "ultrasound_rx_init (in_pins=%u out_pins=%u)",
		  mod->priv.cfg.nb_input_pins, mod->priv.cfg.nb_output_pins);

	cd = mod_alloc_align(mod, sizeof(*cd), 8);
	if (!cd)
		return -ENOMEM;
	memset(cd, 0, sizeof(*cd));

	win_hann_16b(cd->hann_win, US_FFT_SIZE);
	cd->fft_plan = mod_fft_plan_new(mod, cd->fft_in, cd->fft_out, US_FFT_SIZE, 32);
	if (!cd->fft_plan) {
		mod_free(mod, cd);
		return -ENOMEM;
	}

	cd->cfg.version = SOF_ULTRASOUND_ABI_VERSION;
	cd->cfg.enable = 1;
	cd->cfg.carrier_hz[0] = US_RX_DEFAULT_CARRIER_HZ;
	cd->cfg.carrier_hz[1] = US_RX_DEFAULT_CARRIER_HZ;
	cd->cfg.snr_threshold_q8 = US_RX_DEFAULT_SNR_THRESH_Q8;
	cd->cfg.min_peak_level = US_RX_DEFAULT_MIN_PEAK;
	cd->cfg.cooldown_ms = US_RX_DEFAULT_COOLDOWN_MS;
	cd->cfg.tap_window_ms = US_RX_DEFAULT_TAP_WINDOW_MS;
	cd->cfg.swipe_min_lag_ms = US_RX_DEFAULT_SWIPE_MIN_LAG_MS;
	cd->cfg.swipe_max_lag_ms = US_RX_DEFAULT_SWIPE_MAX_LAG_MS;
	cd->cfg.presence_timeout_ms = US_RX_DEFAULT_PRESENCE_TO_MS;
	cd->cfg.input_gain_shift = US_RX_DEFAULT_GAIN_SHIFT;

	cd->module_id = IPC4_MOD_ID(dev->ipc_config.id);
	cd->instance_id = IPC4_INST_ID(dev->ipc_config.id);
	if (mod->priv.cfg.nb_output_pins == 0) {
		dev->direction = SOF_IPC_STREAM_CAPTURE;
		dev->direction_set = true;
		cd->is_sink_only = true;
	}

	md->private = cd;
	return 0;
}

static int ultrasound_rx_prepare(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	if (num_of_sources != 1 || (num_of_sinks != 0 && num_of_sinks != 1))
		return -EINVAL;

	cd->is_sink_only = (num_of_sinks == 0);
	cd->sample_rate = source_get_rate(sources[0]);
	cd->channels = source_get_channels(sources[0]);
	cd->active_channels = MIN(cd->channels, (uint32_t)SOF_ULTRASOUND_MAX_CHANNELS);
	cd->frame_bytes = source_get_frame_bytes(sources[0]);
	cd->format = source_get_frm_fmt(sources[0]);

	if (cd->sample_rate < 44100 || (cd->sample_rate % US_BASEBAND_RATE_HZ) != 0) {
		comp_err(dev, "Unsupported sample rate %u (need >=44.1k, multiple of 1kHz)",
			 cd->sample_rate);
		return -EINVAL;
	}

	if (cd->format != SOF_IPC_FRAME_S16_LE &&
	    cd->format != SOF_IPC_FRAME_S24_4LE &&
	    cd->format != SOF_IPC_FRAME_S32_LE) {
		comp_err(dev, "Unsupported format %d", cd->format);
		return -EINVAL;
	}

	ultrasound_rx_reset_state(cd);

	comp_info(dev,
		  "ultrasound_rx prepare: sink_only=%d rate=%u ch=%u(act=%u) fmt=%d decim=%u f0=%u f1=%u mod=%u inst=%u",
		  cd->is_sink_only, cd->sample_rate, cd->channels, cd->active_channels,
		  cd->format, cd->decim_factor, cd->cfg.carrier_hz[0], cd->cfg.carrier_hz[1],
		  cd->module_id, cd->instance_id);
	return 0;
}

static int ultrasound_rx_process(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);
	struct sof_source *source = sources[0];
	struct sof_sink *sink = (num_of_sinks > 0) ? sinks[0] : NULL;
	uint32_t frames = source_get_data_frames_available(source);

	if (sink)
		frames = MIN(frames, sink_get_free_frames(sink));
	frames = MIN(frames, mod->dev->frames);
	if (!frames)
		return 0;

	if (!cd->cfg.enable) {
		if (sink)
			return source_to_sink_copy(source, sink, true, frames * cd->frame_bytes);
		return source_drop_data(source, frames * cd->frame_bytes);
	}

	switch (cd->format) {
	case SOF_IPC_FRAME_S16_LE:
		return ultrasound_rx_process_s16(mod, cd, source, sink, frames);
	case SOF_IPC_FRAME_S24_4LE:
		return ultrasound_rx_process_s32(mod, cd, source, sink, frames, true);
	case SOF_IPC_FRAME_S32_LE:
		return ultrasound_rx_process_s32(mod, cd, source, sink, frames, false);
	default:
		return -EINVAL;
	}
}

static void ultrasound_rx_handle_bypass(struct processing_module *mod,
					struct ultrasound_rx_data *cd)
{
	if (cd->present) {
		struct us_rx_evt_meta meta = {
			.duration_ms = (cd->presence_start_ms && cd->bb_ms >= cd->presence_start_ms) ?
				       (uint32_t)(cd->bb_ms - cd->presence_start_ms) : 0U,
		};

		cd->present = false;
		cd->presence_start_ms = 0;
		ultrasound_set_presence(false);
		ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PRESENCE_LOST,
					 0, 0, cd->cfg.carrier_hz[0], &meta);
	}
	ultrasound_rx_reset_detector(cd, false);
}

__cold static int ultrasound_rx_set_config(struct processing_module *mod,
					   uint32_t param_id,
					   enum module_cfg_fragment_position pos,
					   uint32_t data_offset_size,
					   const uint8_t *fragment,
					   size_t fragment_size,
					   uint8_t *response,
					   size_t response_size)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	assert_can_be_cold();

	if (param_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		const struct sof_ipc4_control_msg_payload *ctl =
			(const struct sof_ipc4_control_msg_payload *)fragment;
		uint32_t new_enable;

		if (fragment_size < sizeof(*ctl) + sizeof(struct sof_ipc4_ctrl_value_chan))
			return -EINVAL;

		if (ctl->id == SOF_US_RX_CTL_DIAG_DUMP) {
			if (ctl->chanv[0].value == 2)
				cd->trace_hops = true;
			else if (ctl->chanv[0].value == 0)
				cd->trace_hops = false;
			else
				ultrasound_rx_log_diag(dev, cd, "diag");
			return 0;
		}

		new_enable = ctl->chanv[0].value ? 0 : 1;
		cd->cfg.enable = new_enable;
		if (!new_enable)
			ultrasound_rx_handle_bypass(mod, cd);
		comp_info(dev, "ultrasound_rx bypass=%u enable=%u",
			  ctl->chanv[0].value, cd->cfg.enable);
		return 0;
	}

	if (param_id == SOF_US_RX_PARAM_CONFIG) {
		const struct sof_ultrasound_rx_config *new_cfg =
			(const struct sof_ultrasound_rx_config *)fragment;

		if (pos != MODULE_CFG_FRAGMENT_SINGLE || fragment_size != sizeof(cd->cfg))
			return -EINVAL;
		if (new_cfg->version != SOF_ULTRASOUND_ABI_VERSION ||
		    new_cfg->input_gain_shift > 4)
			return -EINVAL;

		if (cd->present) {
			struct us_rx_evt_meta meta = {
				.duration_ms = (cd->presence_start_ms &&
						cd->bb_ms >= cd->presence_start_ms) ?
					       (uint32_t)(cd->bb_ms - cd->presence_start_ms) : 0U,
			};

			cd->present = false;
			cd->presence_start_ms = 0;
			ultrasound_set_presence(false);
			ultrasound_rx_emit_event(mod, cd, SOF_US_EVT_PRESENCE_LOST,
						 0, 0, cd->cfg.carrier_hz[0], &meta);
		}
		memcpy_s(&cd->cfg, sizeof(cd->cfg), fragment, fragment_size);
		ultrasound_rx_reset_detector(cd, false);
		comp_info(dev, "ultrasound_rx cfg updated: en=%u f0=%u f1=%u snr_q8=%u pk=%u shift=%u flags=%#x",
			  cd->cfg.enable, cd->cfg.carrier_hz[0], cd->cfg.carrier_hz[1],
			  cd->cfg.snr_threshold_q8, cd->cfg.min_peak_level,
			  cd->cfg.input_gain_shift, cd->cfg.flags);
		return 0;
	}

	return -EINVAL;
}

__cold static int ultrasound_rx_get_config(struct processing_module *mod,
					   uint32_t param_id,
					   uint32_t *data_offset_size,
					   uint8_t *fragment,
					   size_t fragment_size)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);
	size_t max_len = (data_offset_size && *data_offset_size) ?
			 *data_offset_size : fragment_size;

	assert_can_be_cold();

	if (param_id == SOF_US_RX_PARAM_CONFIG) {
		if (max_len < sizeof(cd->cfg))
			return -EINVAL;
		memcpy_s(fragment, max_len, &cd->cfg, sizeof(cd->cfg));
		*data_offset_size = sizeof(cd->cfg);
		return 0;
	}

	return -EINVAL;
}

static int ultrasound_rx_reset(struct processing_module *mod)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);

	ultrasound_rx_reset_state(cd);
	return 0;
}

__cold static int ultrasound_rx_free(struct processing_module *mod)
{
	struct ultrasound_rx_data *cd = module_get_private_data(mod);

	assert_can_be_cold();
	ultrasound_set_presence(false);
	if (cd) {
		mod_fft_plan_free(mod, cd->fft_plan);
		mod_free(mod, cd);
	}
	return 0;
}

static const struct module_interface ultrasound_rx_interface = {
	.init = ultrasound_rx_init,
	.prepare = ultrasound_rx_prepare,
	.process = ultrasound_rx_process,
	.set_configuration = ultrasound_rx_set_config,
	.get_configuration = ultrasound_rx_get_config,
	.reset = ultrasound_rx_reset,
	.free = ultrasound_rx_free,
};

#if CONFIG_COMP_ULTRASOUND_RX_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("USND_RX", &ultrasound_rx_interface, 1,
				  SOF_REG_UUID(ultrasound_rx), 8);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_TR_CTX(ultrasound_rx_tr, SOF_UUID(ultrasound_rx_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(ultrasound_rx_interface, ultrasound_rx_uuid, ultrasound_rx_tr);
SOF_MODULE_INIT(ultrasound_rx, sys_comp_module_ultrasound_rx_interface_init);

#if IS_ENABLED(CONFIG_STATIC_PIPELINE)
#include <sof/audio/pipeline/static_pipeline.h>

static int ultrasound_rx_static_apply_switch(struct comp_dev *dev, uint32_t channels, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);
	struct ultrasound_rx_data *cd = mod ? module_get_private_data(mod) : NULL;

	if (!cd)
		return -EINVAL;

	cd->cfg.enable = val ? 1 : 0;
	if (!cd->cfg.enable)
		ultrasound_rx_handle_bypass(mod, cd);
	comp_info(dev, "ultrasound_rx static enable=%u", cd->cfg.enable);
	return 0;
}

static int ultrasound_rx_static_apply_enum(struct comp_dev *dev, uint32_t channel, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);
	struct ultrasound_rx_data *cd = mod ? module_get_private_data(mod) : NULL;

	if (!cd)
		return -EINVAL;

	if (val == 2) {
		cd->trace_hops = true;
		comp_info(dev, "ultrasound_rx static trace=ON");
	} else if (val == 0) {
		cd->trace_hops = false;
		comp_info(dev, "ultrasound_rx static trace=OFF");
	} else if (val == 1) {
		ultrasound_rx_log_diag(dev, cd, "diag");
	}
	return 0;
}

static struct sof_static_module_ops ultrasound_rx_static_ops = {
	.uuid = &ultrasound_rx_uuid,
	.apply_switch = ultrasound_rx_static_apply_switch,
	.apply_enum = ultrasound_rx_static_apply_enum,
};

DECLARE_STATIC_MODULE_OPS(ultrasound_rx, &ultrasound_rx_static_ops);
#endif /* CONFIG_STATIC_PIPELINE */

#endif
