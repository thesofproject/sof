// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Ultrasonic carrier generator module (hostless standalone source & additive TX)
// with Approach B click-free duty-cycled bursting and automatic presence boost.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <ipc4/base-config.h>
#include <ipc4/header.h>
#include <ipc4/notification.h>
#include <rtos/init.h>
#include <rtos/string.h>
#include <errno.h>

#include "ultrasound_common.h"
#include "ultrasound_dsp.h"
#include "ultrasound_tx.h"

SOF_DEFINE_REG_UUID(ultrasound_tx);

LOG_MODULE_REGISTER(ultrasound_tx, CONFIG_SOF_LOG_LEVEL);

static void ultrasound_tx_update_params(struct ultrasound_tx_data *cd)
{
	uint32_t ramp_samples;
	int ch;

	if (!cd->sample_rate)
		return;

	for (ch = 0; ch < SOF_ULTRASOUND_MAX_CHANNELS; ch++) {
		uint32_t freq = cd->cfg.carrier_hz[ch];

		/* Clamp safely below Nyquist */
		if (freq >= (cd->sample_rate >> 1))
			freq = (cd->sample_rate >> 1) - 1000;
		cd->phase_inc[ch] = us_phase_inc(freq, cd->sample_rate);
	}

	cd->target_env_q31 = (cd->cfg.mode == SOF_US_TX_MODE_BYPASS) ? 0 : cd->cfg.amplitude_q31;
	ramp_samples = (cd->cfg.ramp_ms * cd->sample_rate) / 1000;
	if (ramp_samples < 1)
		ramp_samples = 1;
	cd->ramp_step_q31 = MAX(cd->cfg.amplitude_q31, cd->env_q31) / (int32_t)ramp_samples;
	if (cd->ramp_step_q31 < 1)
		cd->ramp_step_q31 = 1;

	if (cd->cfg.duty_period_ms > 0) {
		uint32_t on_ms = cd->cfg.duty_on_ms;

		if (on_ms == 0 || on_ms > cd->cfg.duty_period_ms)
			on_ms = cd->cfg.duty_period_ms;
		cd->duty_period_samples = (cd->cfg.duty_period_ms * cd->sample_rate) / 1000;
		cd->duty_on_samples = (on_ms * cd->sample_rate) / 1000;
		if (cd->duty_sample_pos >= cd->duty_period_samples)
			cd->duty_sample_pos = 0;
	} else {
		cd->duty_period_samples = 0;
		cd->duty_on_samples = 0;
		cd->duty_sample_pos = 0;
	}
}

static inline int32_t ultrasound_tx_step_env(struct ultrasound_tx_data *cd)
{
	int32_t desired = cd->target_env_q31;

	/* Approach B: click-free duty-cycled bursting with auto-boost on presence */
	if (desired > 0 && cd->duty_period_samples > 0) {
		bool boosted = cd->presence_boost;

		if (boosted) {
			/* Stay continuously ON during active user/hand presence */
			cd->duty_sample_pos = 0;
		} else {
			if (cd->duty_sample_pos == 0)
				cd->duty_bursts++;
			if (cd->duty_sample_pos >= cd->duty_on_samples)
				desired = 0;
			cd->duty_sample_pos++;
			if (cd->duty_sample_pos >= cd->duty_period_samples)
				cd->duty_sample_pos = 0;
		}
		if (boosted != cd->last_boosted) {
			cd->last_boosted = boosted;
			cd->boost_logged = true;
		}
	}
	cd->frames_generated++;

	if (cd->env_q31 < desired) {
		int64_t next = (int64_t)cd->env_q31 + cd->ramp_step_q31;

		cd->env_q31 = (next >= desired) ? desired : (int32_t)next;
	} else if (cd->env_q31 > desired) {
		int64_t next = (int64_t)cd->env_q31 - cd->ramp_step_q31;

		cd->env_q31 = (next <= desired) ? desired : (int32_t)next;
	}
	return cd->env_q31;
}

static int ultrasound_tx_generate_s16(struct ultrasound_tx_data *cd,
				      struct sof_sink *sink,
				      uint32_t frames)
{
	int16_t *y, *y_start, *y_end;
	size_t y_size;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int32_t env = cd->env_q31;
	int ret;

	ret = sink_get_buffer_s16(sink, bytes, &y, &y_start, &y_size);
	if (ret)
		return ret;

	y_end = y_start + y_size;

	while (remaining) {
		uint32_t n = MIN((uint32_t)(y_end - y), remaining);

		for (uint32_t i = 0; i < n; i++) {
			if (ch == 0)
				env = ultrasound_tx_step_env(cd);

			if (ch < SOF_ULTRASOUND_MAX_CHANNELS && env > 0) {
				int32_t s_q15 = us_sin_q15(cd->phase[ch]);
				int32_t tone = (int32_t)(((int64_t)s_q15 * env) >> 31);

				cd->phase[ch] += cd->phase_inc[ch];
				*y = sat_int16(tone);
			} else {
				*y = 0;
			}

			y++;
			ch++;
			if (ch == cd->channels)
				ch = 0;
		}

		if (y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	sink_commit_buffer(sink, bytes);
	return 0;
}

static int ultrasound_tx_generate_s32(struct ultrasound_tx_data *cd,
				      struct sof_sink *sink,
				      uint32_t frames,
				      bool is_s24)
{
	int32_t *y, *y_start, *y_end;
	size_t y_size;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int32_t env = cd->env_q31;
	int ret;

	ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
	if (ret)
		return ret;

	y_end = y_start + y_size;

	while (remaining) {
		uint32_t n = MIN((uint32_t)(y_end - y), remaining);

		for (uint32_t i = 0; i < n; i++) {
			if (ch == 0)
				env = ultrasound_tx_step_env(cd);

			if (ch < SOF_ULTRASOUND_MAX_CHANNELS && env > 0) {
				int32_t s_q15 = us_sin_q15(cd->phase[ch]);
				int64_t tone31 = ((int64_t)s_q15 * env) >> 15;

				cd->phase[ch] += cd->phase_inc[ch];
				*y = is_s24 ? sat_int24((int32_t)(tone31 >> 8)) : sat_int32(tone31);
			} else {
				*y = 0;
			}

			y++;
			ch++;
			if (ch == cd->channels)
				ch = 0;
		}

		if (y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	sink_commit_buffer(sink, bytes);
	return 0;
}

/*
 * 4th-order Butterworth ultrasonic-guard LPF (fc = 14 kHz @ 48 kHz, Q28):
 * Flat (<0.5 dB) through 12 kHz while attenuating 19.25..20.5 kHz playback
 * audio content by >30..38 dB so bright music/speech cannot mask Doppler shifts.
 */
static inline int32_t ultrasound_tx_biquad_q28(int32_t x, int32_t z[2],
					       int32_t b0, int32_t b1, int32_t b2,
					       int32_t a1, int32_t a2)
{
	int64_t y64 = (((int64_t)b0 * x) >> 28) + z[0];
	int32_t y = (int32_t)CLAMP(y64, (int64_t)INT32_MIN / 2, (int64_t)INT32_MAX / 2);

	z[0] = (int32_t)CLAMP((((int64_t)b1 * x - (int64_t)a1 * y) >> 28) + z[1],
			      (int64_t)INT32_MIN / 2, (int64_t)INT32_MAX / 2);
	z[1] = (int32_t)CLAMP(((int64_t)b2 * x - (int64_t)a2 * y) >> 28,
			      (int64_t)INT32_MIN / 2, (int64_t)INT32_MAX / 2);
	return y;
}

static inline int32_t ultrasound_tx_guard_lpf_q27(struct ultrasound_tx_data *cd,
						  uint32_t ch, int32_t x_q27)
{
	/* Section 0: Q = 0.5412 */
	int32_t s = ultrasound_tx_biquad_q28(x_q27, cd->lpf_z[ch][0],
					     89281290, 178562579, 89281290,
					     73426592, 15263110);

	/* Section 1: Q = 1.3066 */
	return ultrasound_tx_biquad_q28(s, cd->lpf_z[ch][1],
					123357497, 246714994, 123357497,
					101451498, 123543033);
}

static inline int32_t ultrasound_tx_guard_lpf_s16(struct ultrasound_tx_data *cd,
						  uint32_t ch, int32_t x_s16)
{
	if (cd->sample_rate != 48000 || ch >= SOF_ULTRASOUND_MAX_CHANNELS)
		return x_s16;

	/* Process at 28-bit Q12 working precision for clean low-noise biquad states */
	int32_t s = ultrasound_tx_guard_lpf_q27(cd, ch, x_s16 << 12);

	return (s + (1 << 11)) >> 12;
}

static inline int32_t ultrasound_tx_guard_lpf_s24(struct ultrasound_tx_data *cd,
						  uint32_t ch, int32_t x_s24)
{
	if (cd->sample_rate != 48000 || ch >= SOF_ULTRASOUND_MAX_CHANNELS)
		return x_s24;

	int32_t s = ultrasound_tx_guard_lpf_q27(cd, ch, x_s24 << 4);

	return (s + (1 << 3)) >> 4;
}

static inline int32_t ultrasound_tx_guard_lpf_s32(struct ultrasound_tx_data *cd,
						  uint32_t ch, int32_t x_s32)
{
	if (cd->sample_rate != 48000 || ch >= SOF_ULTRASOUND_MAX_CHANNELS)
		return x_s32;

	int32_t s = ultrasound_tx_guard_lpf_q27(cd, ch, x_s32 >> 4);

	return sat_int32((int64_t)s << 4);
}

static int ultrasound_tx_process_s16(struct ultrasound_tx_data *cd,
				     struct sof_source *source,
				     struct sof_sink *sink,
				     uint32_t frames)
{
	const int16_t *x, *x_start, *x_end;
	int16_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int32_t env = cd->env_q31;
	int ret;

	ret = source_get_data_s16(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	ret = sink_get_buffer_s16(sink, bytes, &y, &y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	while (remaining) {
		uint32_t n = MIN((uint32_t)(x_end - x), (uint32_t)(y_end - y));

		n = MIN(n, remaining);
		for (uint32_t i = 0; i < n; i++) {
			if (ch == 0)
				env = ultrasound_tx_step_env(cd);

			if (ch < SOF_ULTRASOUND_MAX_CHANNELS && env > 0) {
				int32_t s_q15 = us_sin_q15(cd->phase[ch]);
				int32_t tone = (int32_t)(((int64_t)s_q15 * env) >> 31);

				cd->phase[ch] += cd->phase_inc[ch];
				if (cd->cfg.mode == SOF_US_TX_MODE_REPLACE) {
					*y = sat_int16(tone);
				} else {
					int32_t aud = ultrasound_tx_guard_lpf_s16(cd, ch, *x);

					*y = sat_int16(aud + tone);
				}
			} else if (ch < SOF_ULTRASOUND_MAX_CHANNELS &&
				   cd->cfg.mode == SOF_US_TX_MODE_REPLACE) {
				*y = 0;
			} else {
				*y = *x;
			}

			x++;
			y++;
			ch++;
			if (ch == cd->channels)
				ch = 0;
		}

		if (x >= x_end)
			x -= x_size;
		if (y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}

static int ultrasound_tx_process_s32(struct ultrasound_tx_data *cd,
				     struct sof_source *source,
				     struct sof_sink *sink,
				     uint32_t frames,
				     bool is_s24)
{
	const int32_t *x, *x_start, *x_end;
	int32_t *y, *y_start, *y_end;
	size_t x_size, y_size;
	uint32_t bytes = frames * cd->frame_bytes;
	uint32_t remaining = frames * cd->channels;
	uint32_t ch = 0;
	int32_t env = cd->env_q31;
	int ret;

	ret = source_get_data_s32(source, bytes, &x, &x_start, &x_size);
	if (ret)
		return ret;

	ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	x_end = x_start + x_size;
	y_end = y_start + y_size;

	while (remaining) {
		uint32_t n = MIN((uint32_t)(x_end - x), (uint32_t)(y_end - y));

		n = MIN(n, remaining);
		for (uint32_t i = 0; i < n; i++) {
			if (ch == 0)
				env = ultrasound_tx_step_env(cd);

			if (ch < SOF_ULTRASOUND_MAX_CHANNELS && env > 0) {
				int32_t s_q15 = us_sin_q15(cd->phase[ch]);
				int64_t tone31 = ((int64_t)s_q15 * env) >> 15;

				cd->phase[ch] += cd->phase_inc[ch];
				if (is_s24) {
					int32_t in24 = sign_extend_s24(*x);
					int32_t tone24 = (int32_t)(tone31 >> 8);

					if (cd->cfg.mode == SOF_US_TX_MODE_REPLACE) {
						*y = sat_int24(tone24);
					} else {
						int32_t aud24 = ultrasound_tx_guard_lpf_s24(cd, ch, in24);

						*y = sat_int24(aud24 + tone24);
					}
				} else {
					if (cd->cfg.mode == SOF_US_TX_MODE_REPLACE) {
						*y = sat_int32(tone31);
					} else {
						int32_t aud32 = ultrasound_tx_guard_lpf_s32(cd, ch, *x);

						*y = sat_int32((int64_t)aud32 + tone31);
					}
				}
			} else if (ch < SOF_ULTRASOUND_MAX_CHANNELS &&
				   cd->cfg.mode == SOF_US_TX_MODE_REPLACE) {
				*y = 0;
			} else {
				*y = *x;
			}

			x++;
			y++;
			ch++;
			if (ch == cd->channels)
				ch = 0;
		}

		if (x >= x_end)
			x -= x_size;
		if (y >= y_end)
			y -= y_size;
		remaining -= n;
	}

	source_release_data(source, bytes);
	sink_commit_buffer(sink, bytes);
	return 0;
}

__cold static int ultrasound_tx_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct ultrasound_tx_data *cd;

	comp_info(dev, "ultrasound_tx_init (in_pins=%u out_pins=%u)",
		  mod->priv.cfg.nb_input_pins, mod->priv.cfg.nb_output_pins);

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	cd->cfg.version = SOF_ULTRASOUND_ABI_VERSION;
	cd->cfg.mode = SOF_US_TX_MODE_ADDITIVE;
	cd->cfg.carrier_hz[0] = US_TX_DEFAULT_CARRIER_HZ;
	cd->cfg.carrier_hz[1] = US_TX_DEFAULT_CARRIER_HZ;
	cd->cfg.amplitude_q31 = US_TX_DEFAULT_AMPLITUDE_Q31;
	cd->cfg.ramp_ms = US_TX_DEFAULT_RAMP_MS;
	cd->cfg.duty_period_ms = 0;		/* Approach A: continuous by default */
	cd->cfg.duty_on_ms = US_TX_LP_DUTY_ON_MS;
	cd->cfg.auto_boost_on_presence = 1;

	if (mod->priv.cfg.nb_input_pins == 0) {
		dev->direction = SOF_IPC_STREAM_PLAYBACK;
		dev->direction_set = true;
		cd->is_standalone = true;
	}

	md->private = cd;
	return 0;
}

static int ultrasound_tx_prepare(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	if ((num_of_sources != 0 && num_of_sources != 1) || num_of_sinks != 1)
		return -EINVAL;

	cd->is_standalone = (num_of_sources == 0);

	if (cd->is_standalone) {
		ipc4_update_sink_format(sinks[0], &mod->priv.cfg.base_cfg.audio_fmt);
		cd->sample_rate = sink_get_rate(sinks[0]);
		cd->channels = sink_get_channels(sinks[0]);
		cd->frame_bytes = sink_get_frame_bytes(sinks[0]);
		cd->format = sink_get_frm_fmt(sinks[0]);
	} else {
		cd->sample_rate = source_get_rate(sources[0]);
		cd->channels = source_get_channels(sources[0]);
		cd->frame_bytes = source_get_frame_bytes(sources[0]);
		cd->format = source_get_frm_fmt(sources[0]);
	}

	if (cd->format != SOF_IPC_FRAME_S16_LE &&
	    cd->format != SOF_IPC_FRAME_S24_4LE &&
	    cd->format != SOF_IPC_FRAME_S32_LE) {
		comp_err(dev, "Unsupported format %d", cd->format);
		return -EINVAL;
	}

	cd->phase[0] = 0;
	cd->phase[1] = 0;
	cd->env_q31 = 0;
	memset(cd->lpf_z, 0, sizeof(cd->lpf_z));
	cd->duty_sample_pos = 0;
	cd->presence_boost = false;
	cd->last_boosted = false;
	ultrasound_tx_update_params(cd);

	comp_info(dev, "ultrasound_tx prepare: standalone=%d rate=%u ch=%u fmt=%d mode=%u f0=%u f1=%u duty=%u/%u ms",
		  cd->is_standalone, cd->sample_rate, cd->channels, cd->format, cd->cfg.mode,
		  cd->cfg.carrier_hz[0], cd->cfg.carrier_hz[1],
		  cd->cfg.duty_on_ms, cd->cfg.duty_period_ms);
	return 0;
}

static int ultrasound_tx_process(struct processing_module *mod,
				 struct sof_source **sources, int num_of_sources,
				 struct sof_sink **sinks, int num_of_sinks)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);
	struct sof_sink *sink = sinks[0];
	uint32_t frames;

	if (num_of_sources == 0) {
		int ret;

		frames = MIN(sink_get_free_frames(sink), mod->dev->frames);
		if (!frames)
			return 0;

		/* Cache presence state once per audio block to avoid per-frame syscalls */
		cd->presence_boost = (cd->target_env_q31 > 0 && cd->duty_period_samples > 0 &&
				      cd->cfg.auto_boost_on_presence) ?
				     ultrasound_get_presence() : false;

		switch (cd->format) {
		case SOF_IPC_FRAME_S16_LE:
			ret = ultrasound_tx_generate_s16(cd, sink, frames);
			break;
		case SOF_IPC_FRAME_S24_4LE:
			ret = ultrasound_tx_generate_s32(cd, sink, frames, true);
			break;
		case SOF_IPC_FRAME_S32_LE:
			ret = ultrasound_tx_generate_s32(cd, sink, frames, false);
			break;
		default:
			return -EINVAL;
		}

		if (cd->boost_logged) {
			cd->boost_logged = false;
			comp_info(mod->dev,
				  "ultrasound_tx: Approach B auto-boost -> %s (bursts=%u frames=%u)",
				  cd->last_boosted ? "CONTINUOUS (presence=1)" :
						     "PULSED (presence=0)",
				  cd->duty_bursts, (uint32_t)cd->frames_generated);
		}
		return ret;
	}

	struct sof_source *source = sources[0];

	frames = MIN(source_get_data_frames_available(source),
		     sink_get_free_frames(sink));
	frames = MIN(frames, mod->dev->frames);
	if (!frames)
		return 0;

	/* Pure fast-path copy when fully ramped down to bypass */
	if (cd->cfg.mode == SOF_US_TX_MODE_BYPASS && cd->env_q31 == 0) {
		source_to_sink_copy(source, sink, true, frames * cd->frame_bytes);
		return 0;
	}

	/* Cache presence state once per audio block to avoid per-frame syscalls */
	cd->presence_boost = (cd->target_env_q31 > 0 && cd->duty_period_samples > 0 &&
			      cd->cfg.auto_boost_on_presence) ?
			     ultrasound_get_presence() : false;

	switch (cd->format) {
	case SOF_IPC_FRAME_S16_LE:
		return ultrasound_tx_process_s16(cd, source, sink, frames);
	case SOF_IPC_FRAME_S24_4LE:
		return ultrasound_tx_process_s32(cd, source, sink, frames, true);
	case SOF_IPC_FRAME_S32_LE:
		return ultrasound_tx_process_s32(cd, source, sink, frames, false);
	default:
		return -EINVAL;
	}
}

__cold static int ultrasound_tx_set_config(struct processing_module *mod,
					   uint32_t param_id,
					   enum module_cfg_fragment_position pos,
					   uint32_t data_offset_size,
					   const uint8_t *fragment,
					   size_t fragment_size,
					   uint8_t *response,
					   size_t response_size)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	assert_can_be_cold();

	if (param_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		const struct sof_ipc4_control_msg_payload *ctl =
			(const struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(*ctl) + sizeof(struct sof_ipc4_ctrl_value_chan))
			return -EINVAL;

		if (ctl->id == SOF_US_TX_CTL_LOW_POWER_DUTY) {
			if (ctl->chanv[0].value) {
				cd->cfg.duty_period_ms = US_TX_LP_DUTY_PERIOD_MS;
				cd->cfg.duty_on_ms = US_TX_LP_DUTY_ON_MS;
				cd->cfg.auto_boost_on_presence = 1;
			} else {
				cd->cfg.duty_period_ms = 0;
			}
			ultrasound_tx_update_params(cd);
			comp_info(dev, "ultrasound_tx low_power_duty=%u (%u/%u ms, auto_boost=%u)",
				  ctl->chanv[0].value, cd->cfg.duty_on_ms,
				  cd->cfg.duty_period_ms, cd->cfg.auto_boost_on_presence);
			return 0;
		}

		cd->cfg.mode = ctl->chanv[0].value ? SOF_US_TX_MODE_BYPASS :
						     SOF_US_TX_MODE_ADDITIVE;
		ultrasound_tx_update_params(cd);
		comp_info(dev, "ultrasound_tx bypass=%u mode=%u",
			  ctl->chanv[0].value, cd->cfg.mode);
		return 0;
	}

	if (param_id == SOF_US_TX_PARAM_CONFIG) {
		const struct sof_ultrasound_tx_config *new_cfg =
			(const struct sof_ultrasound_tx_config *)fragment;

		if (pos != MODULE_CFG_FRAGMENT_SINGLE || fragment_size != sizeof(cd->cfg))
			return -EINVAL;
		if (new_cfg->version != SOF_ULTRASOUND_ABI_VERSION ||
		    new_cfg->mode > SOF_US_TX_MODE_REPLACE ||
		    new_cfg->amplitude_q31 < 0)
			return -EINVAL;

		memcpy_s(&cd->cfg, sizeof(cd->cfg), fragment, fragment_size);
		ultrasound_tx_update_params(cd);
		comp_info(dev, "ultrasound_tx cfg updated: mode=%u f0=%u f1=%u amp=%d duty=%u/%u",
			  cd->cfg.mode, cd->cfg.carrier_hz[0], cd->cfg.carrier_hz[1],
			  cd->cfg.amplitude_q31, cd->cfg.duty_on_ms, cd->cfg.duty_period_ms);
		return 0;
	}

	return -EINVAL;
}

__cold static int ultrasound_tx_get_config(struct processing_module *mod,
					   uint32_t param_id,
					   uint32_t *data_offset_size,
					   uint8_t *fragment,
					   size_t fragment_size)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);
	size_t max_len = (data_offset_size && *data_offset_size) ?
			 *data_offset_size : fragment_size;

	assert_can_be_cold();

	if (param_id == SOF_US_TX_PARAM_CONFIG) {
		if (max_len < sizeof(cd->cfg))
			return -EINVAL;
		memcpy_s(fragment, max_len, &cd->cfg, sizeof(cd->cfg));
		*data_offset_size = sizeof(cd->cfg);
		return 0;
	}

	return -EINVAL;
}

static int ultrasound_tx_reset(struct processing_module *mod)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);

	cd->phase[0] = 0;
	cd->phase[1] = 0;
	cd->env_q31 = 0;
	memset(cd->lpf_z, 0, sizeof(cd->lpf_z));
	cd->duty_sample_pos = 0;
	cd->presence_boost = false;
	cd->last_boosted = false;
	return 0;
}

__cold static int ultrasound_tx_free(struct processing_module *mod)
{
	struct ultrasound_tx_data *cd = module_get_private_data(mod);

	assert_can_be_cold();
	mod_free(mod, cd);
	return 0;
}

static const struct module_interface ultrasound_tx_interface = {
	.init = ultrasound_tx_init,
	.prepare = ultrasound_tx_prepare,
	.process = ultrasound_tx_process,
	.set_configuration = ultrasound_tx_set_config,
	.get_configuration = ultrasound_tx_get_config,
	.reset = ultrasound_tx_reset,
	.free = ultrasound_tx_free,
};

#if CONFIG_COMP_ULTRASOUND_TX_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("USND_TX", &ultrasound_tx_interface, 1,
				  SOF_REG_UUID(ultrasound_tx), 8);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_TR_CTX(ultrasound_tx_tr, SOF_UUID(ultrasound_tx_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(ultrasound_tx_interface, ultrasound_tx_uuid, ultrasound_tx_tr);
SOF_MODULE_INIT(ultrasound_tx, sys_comp_module_ultrasound_tx_interface_init);

#if IS_ENABLED(CONFIG_STATIC_PIPELINE)
#include <sof/audio/pipeline/static_pipeline.h>

static int ultrasound_tx_static_apply_switch(struct comp_dev *dev, uint32_t channels, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);
	struct ultrasound_tx_data *cd = mod ? module_get_private_data(mod) : NULL;

	if (!cd)
		return -EINVAL;

	cd->cfg.mode = val ? SOF_US_TX_MODE_ADDITIVE : SOF_US_TX_MODE_BYPASS;
	ultrasound_tx_update_params(cd);
	comp_info(dev, "ultrasound_tx static enable=%d mode=%u", val, cd->cfg.mode);
	return 0;
}

static int ultrasound_tx_static_apply_enum(struct comp_dev *dev, uint32_t channel, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);
	struct ultrasound_tx_data *cd = mod ? module_get_private_data(mod) : NULL;

	if (!cd)
		return -EINVAL;

	if (val) {
		cd->cfg.duty_period_ms = US_TX_LP_DUTY_PERIOD_MS;
		cd->cfg.duty_on_ms = US_TX_LP_DUTY_ON_MS;
		cd->cfg.auto_boost_on_presence = 1;
	} else {
		cd->cfg.duty_period_ms = 0;
	}
	ultrasound_tx_update_params(cd);
	comp_info(dev, "ultrasound_tx static low_power=%d (%u/%u ms)",
		  val, cd->cfg.duty_on_ms, cd->cfg.duty_period_ms);
	return 0;
}

static int ultrasound_tx_static_apply_volume(struct comp_dev *dev, uint32_t channels, int32_t val)
{
	struct processing_module *mod = comp_mod(dev);
	struct ultrasound_tx_data *cd = mod ? module_get_private_data(mod) : NULL;

	if (!cd)
		return -EINVAL;

	if (val < 0)
		val = 0;
	cd->cfg.amplitude_q31 = val;
	ultrasound_tx_update_params(cd);
	comp_info(dev, "ultrasound_tx static amplitude_q31=%d", val);
	return 0;
}

static struct sof_static_module_ops ultrasound_tx_static_ops = {
	.uuid = &ultrasound_tx_uuid,
	.apply_switch = ultrasound_tx_static_apply_switch,
	.apply_enum = ultrasound_tx_static_apply_enum,
	.apply_volume = ultrasound_tx_static_apply_volume,
};

DECLARE_STATIC_MODULE_OPS(ultrasound_tx, &ultrasound_tx_static_ops);
#endif /* CONFIG_STATIC_PIPELINE */

#endif
