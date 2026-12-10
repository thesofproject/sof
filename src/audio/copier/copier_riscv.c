// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware Authors. All rights reserved.

#include <ipc4/base-config.h>
#include <sof/audio/component.h>
#include <sof/lib/cold.h>
#include <module/module/base.h>
#include <sof/common.h>
#include <ipc/dai.h>
#include "copier.h"

#if SOF_USE_RISCV_SIMD(COPIER)

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/pipeline.h>
#include <sof/ipc/common.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "copier_gain.h"

#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>
#define COPIER_ESP32P4_PIE 1
#endif

LOG_MODULE_DECLARE(copier, CONFIG_SOF_LOG_LEVEL);

static __always_inline int16_t riscv_sat_s16(int32_t v)
{
	if (__builtin_expect((uint32_t)(v + 32768) <= 65535U, 1))
		return (int16_t)v;
	return v > 32767 ? 32767 : -32768;
}

static __always_inline int32_t riscv_sat_s32(int64_t v)
{
	int32_t lo = (int32_t)v;
	int32_t hi = (int32_t)(v >> 32);

	if (hi != (lo >> 31))
		return (int32_t)(0x7fffffffU ^ (uint32_t)(hi >> 31));
	return lo;
}

static inline bool copier_gains_non_sat(const int16_t *gain, int nch)
{
	for (int j = 0; j < nch; j++) {
		if ((uint32_t)(int32_t)gain[j] > UNITY_GAIN_GENERIC)
			return false;
	}
	return true;
}

static inline void copier_attenuate_s32(int32_t *dst, int n, uint32_t att)
{
	int i = 0;

	if (!att)
		return;

#if defined(COPIER_ESP32P4_PIE)
	while (i < n && (((uintptr_t)(dst + i) & 0xfU) != 0)) {
		dst[i] >>= att;
		i++;
	}

	if (n - i >= 4) {
		int rem = n - i;
		int pairs = rem >> 3;

		ESP_PIE_SET_SAR(att);
		{
			register void *src_a0 asm("a0") = dst + i;
			register void *dst_a1 asm("a1") = dst + i;

			for (int k = 0; k < pairs; k++) {
				ESP_PIE_VLD_128_IP_Q0_A0();
				ESP_PIE_VLD_128_IP_Q1_A0();
				ESP_PIE_VSR_S32_Q0_Q0();
				ESP_PIE_VSR_S32_Q1_Q1();
				ESP_PIE_VST_128_IP_Q0_A1();
				ESP_PIE_VST_128_IP_Q1_A1();
			}
			i += pairs << 3;

			if (n - i >= 4) {
				ESP_PIE_VLD_128_IP_Q0_A0();
				ESP_PIE_VSR_S32_Q0_Q0();
				ESP_PIE_VST_128_IP_Q0_A1();
				i += 4;
			}
		}
	}
#else
	for (; i + 4 <= n; i += 4) {
		dst[i] >>= att;
		dst[i + 1] >>= att;
		dst[i + 2] >>= att;
		dst[i + 3] >>= att;
	}
#endif
	for (; i < n; i++)
		dst[i] >>= att;
}

int apply_attenuation(struct comp_dev *dev, struct copier_data *cd,
		      struct comp_buffer *sink, int frame)
{
	int n;
	int nmax;
	int remaining_samples = frame * audio_stream_get_channels(&sink->stream);
	uint32_t bytes = frame * audio_stream_frame_bytes(&sink->stream);
	int32_t *dst = audio_stream_rewind_wptr_by_bytes(&sink->stream, bytes);

	/* only support attenuation in format of 32bit */
	switch (audio_stream_get_frm_fmt(&sink->stream)) {
	case SOF_IPC_FRAME_S16_LE:
		comp_err(dev, "16bit sample isn't supported by attenuation");
		return -EINVAL;
	case SOF_IPC_FRAME_S24_4LE:
	case SOF_IPC_FRAME_S32_LE:
		while (remaining_samples) {
			nmax = audio_stream_samples_without_wrap_s32(&sink->stream, dst);
			n = MIN(remaining_samples, nmax);
			copier_attenuate_s32(dst, n, cd->attenuation);
			remaining_samples -= n;
			dst = audio_stream_wrap(&sink->stream, dst + n);
		}
		return 0;
	default:
		comp_err(dev, "unsupported format %d for attenuation",
			 audio_stream_get_frm_fmt(&sink->stream));
		return -EINVAL;
	}
}

__cold void copier_gain_set_basic_params(struct comp_dev *dev,
					 struct copier_gain_params *gain_params,
					 struct ipc4_base_module_cfg *ipc4_cfg)
{
	assert_can_be_cold();

	gain_params->channels_count = ipc4_cfg->audio_fmt.channels_count;

	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++)
		gain_params->gain_coeffs[i] = UNITY_GAIN_GENERIC;
}

__cold int copier_gain_set_fade_params(struct comp_dev *dev,
				       struct copier_gain_params *gain_params,
				       struct ipc4_base_module_cfg *ipc4_cfg,
				       uint32_t fade_period, uint32_t frames)
{
	uint16_t step_i64_to_i16;

	assert_can_be_cold();

	if (fade_period == GAIN_ZERO_TRANS_MS) {
		gain_params->fade_sg_length = 0;
		return 0;
	}

	if (fade_period == GAIN_DEFAULT_FADE_PERIOD) {
		if (ipc4_cfg->audio_fmt.sampling_frequency > IPC4_FS_16000HZ)
			gain_params->fade_sg_length = frames * GAIN_DEFAULT_HQ_TRANS_MS;
		else
			gain_params->fade_sg_length = frames * GAIN_DEFAULT_LQ_TRANS_MS;
	} else {
		gain_params->fade_sg_length = frames * fade_period;
	}

	if (!gain_params->fade_sg_length)
		return 0;

	gain_params->step_i64 = INT64_MAX / gain_params->fade_sg_length;
	step_i64_to_i16 = gain_params->step_i64 >> I64_TO_I16_SHIFT;

	gain_params->step_f16 = (MAX_GAIN_COEFFS_CNT / gain_params->channels_count) *
				step_i64_to_i16;

	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++) {
		gain_params->init_gain[i] = (i / gain_params->channels_count) *
					    step_i64_to_i16;
	}

	return 0;
}

static void copier_scale16_chunk(int16_t *dst, int nmax, const int16_t *gain, int nch)
{
	bool non_sat = copier_gains_non_sat(gain, nch);
	int i = 0;

	if (nch == 1) {
		int32_t g0 = gain[0];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int16_t)((dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int16_t)((dst[i + 3] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s16((dst[i + 1] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s16((dst[i + 2] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s16((dst[i + 3] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		}
	} else if (nch == 2) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int16_t)((dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int16_t)((dst[i + 3] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s16((dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s16((dst[i + 2] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s16((dst[i + 3] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s16((dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
		}
	} else if (nch == 4) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
		int32_t g2 = gain[2];
		int32_t g3 = gain[3];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int16_t)((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int16_t)((dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int16_t)((dst[i + 2] * g2 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int16_t)((dst[i + 3] * g3 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = (int16_t)((dst[i] * gain[k] + 512) >> GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s16((dst[i] * g0 + 512) >> GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s16((dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s16((dst[i + 2] * g2 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s16((dst[i + 3] * g3 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = riscv_sat_s16((dst[i] * gain[k] + 512) >>
						       GAIN_Q10_INT_SHIFT);
		}
	} else {
		for (int j = 0; j < nch; j++) {
			int32_t g = gain[j];

			if ((uint32_t)g <= UNITY_GAIN_GENERIC) {
				for (i = j; i < nmax; i += nch)
					dst[i] = (int16_t)((dst[i] * g + 512) >>
							   GAIN_Q10_INT_SHIFT);
			} else {
				for (i = j; i < nmax; i += nch)
					dst[i] = riscv_sat_s16((dst[i] * g + 512) >>
							       GAIN_Q10_INT_SHIFT);
			}
		}
	}
}

static void copier_scale32_chunk(int32_t *dst, int nmax, const int16_t *gain, int nch)
{
	bool non_sat = copier_gains_non_sat(gain, nch);
	int i = 0;

	if (nch == 1) {
		int32_t g0 = gain[0];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s32(((int64_t)dst[i + 1] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s32(((int64_t)dst[i + 2] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s32(((int64_t)dst[i + 3] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (; i < nmax; i++)
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
		}
	} else if (nch == 2) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s32(((int64_t)dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s32(((int64_t)dst[i + 2] * g0 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s32(((int64_t)dst[i + 3] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (; i + 2 <= nmax; i += 2) {
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s32(((int64_t)dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			if (i < nmax)
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
		}
	} else if (nch == 4) {
		int32_t g0 = gain[0];
		int32_t g1 = gain[1];
		int32_t g2 = gain[2];
		int32_t g3 = gain[3];

		if (__builtin_expect(non_sat, 1)) {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = (int32_t)(((int64_t)dst[i] * g0 + 512) >>
						   GAIN_Q10_INT_SHIFT);
				dst[i + 1] = (int32_t)(((int64_t)dst[i + 1] * g1 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 2] = (int32_t)(((int64_t)dst[i + 2] * g2 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 3] = (int32_t)(((int64_t)dst[i + 3] * g3 + 512) >>
						       GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = (int32_t)(((int64_t)dst[i] * gain[k] + 512) >>
						   GAIN_Q10_INT_SHIFT);
		} else {
			for (; i + 4 <= nmax; i += 4) {
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * g0 + 512) >>
						       GAIN_Q10_INT_SHIFT);
				dst[i + 1] = riscv_sat_s32(((int64_t)dst[i + 1] * g1 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 2] = riscv_sat_s32(((int64_t)dst[i + 2] * g2 + 512) >>
							   GAIN_Q10_INT_SHIFT);
				dst[i + 3] = riscv_sat_s32(((int64_t)dst[i + 3] * g3 + 512) >>
							   GAIN_Q10_INT_SHIFT);
			}
			for (int k = 0; i < nmax; i++, k++)
				dst[i] = riscv_sat_s32(((int64_t)dst[i] * gain[k] + 512) >>
						       GAIN_Q10_INT_SHIFT);
		}
	} else {
		for (int j = 0; j < nch; j++) {
			int32_t g = gain[j];

			if ((uint32_t)g <= UNITY_GAIN_GENERIC) {
				for (i = j; i < nmax; i += nch)
					dst[i] = (int32_t)(((int64_t)dst[i] * g + 512) >>
							   GAIN_Q10_INT_SHIFT);
			} else {
				for (i = j; i < nmax; i += nch)
					dst[i] = riscv_sat_s32(((int64_t)dst[i] * g + 512) >>
							       GAIN_Q10_INT_SHIFT);
			}
		}
	}
}

static inline void copier_calc_trans_gains(const struct copier_gain_params *gain_params,
					   int nch, int16_t *eff_gain)
{
	int16_t gain_env_i16 = gain_params->gain_env >> I64_TO_I16_SHIFT;

	for (int j = 0; j < nch; j++) {
		int16_t env = gain_env_i16 + gain_params->init_gain[j];
		int16_t env_sq = q_multsr_16x16(env, env, 15);

		eff_gain[j] = q_multsr_16x16(gain_params->gain_coeffs[j], env_sq, 15);
	}
}

int copier_gain_input16(struct comp_buffer *buff, enum copier_gain_state state,
			enum copier_gain_envelope_dir dir,
			struct copier_gain_params *gain_params, uint32_t frames)
{
	int16_t *dst = audio_stream_get_rptr(&buff->stream);
	const int nch = audio_stream_get_channels(&buff->stream);
	int samples = frames * nch;
	int16_t eff_gain[MAX_GAIN_COEFFS_CNT];
	int nmax;

	if (nch <= 0 || nch > MAX_GAIN_COEFFS_CNT)
		return -EINVAL;

	switch (state) {
	case STATIC_GAIN:
		if (gain_params->unity_gain)
			return 0;

		while (samples) {
			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale16_chunk(dst, nmax, gain_params->gain_coeffs, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case MUTE:
		while (samples) {
			size_t zeroed_bytes;

			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			zeroed_bytes = nmax * sizeof(int16_t);
			memset_s(dst, zeroed_bytes, 0, zeroed_bytes);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case TRANS_GAIN:
		copier_calc_trans_gains(gain_params, nch, eff_gain);
		while (samples) {
			nmax = audio_stream_samples_without_wrap_s16(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale16_chunk(dst, nmax, eff_gain, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	}

	if (state == MUTE) {
		gain_params->silence_sg_count += frames;
	} else if (state == TRANS_GAIN) {
		gain_params->fade_in_sg_count += frames;
		if (dir == GAIN_ADD)
			gain_params->gain_env += gain_params->step_i64 * frames;
		else
			gain_params->gain_env -= gain_params->step_i64 * frames;
	}

	return 0;
}

int copier_gain_input32(struct comp_buffer *buff, enum copier_gain_state state,
			enum copier_gain_envelope_dir dir,
			struct copier_gain_params *gain_params, uint32_t frames)
{
	int32_t *dst = audio_stream_get_rptr(&buff->stream);
	const int nch = audio_stream_get_channels(&buff->stream);
	int samples = frames * nch;
	int16_t eff_gain[MAX_GAIN_COEFFS_CNT];
	int nmax;

	if (nch <= 0 || nch > MAX_GAIN_COEFFS_CNT)
		return -EINVAL;

	switch (state) {
	case STATIC_GAIN:
		if (gain_params->unity_gain)
			return 0;

		while (samples) {
			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale32_chunk(dst, nmax, gain_params->gain_coeffs, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case MUTE:
		while (samples) {
			size_t zeroed_bytes;

			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			zeroed_bytes = nmax * sizeof(int32_t);
			memset_s(dst, zeroed_bytes, 0, zeroed_bytes);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	case TRANS_GAIN:
		copier_calc_trans_gains(gain_params, nch, eff_gain);
		while (samples) {
			nmax = audio_stream_samples_without_wrap_s32(&buff->stream, dst);
			nmax = MIN(samples, nmax);
			copier_scale32_chunk(dst, nmax, eff_gain, nch);
			samples -= nmax;
			dst = audio_stream_wrap(&buff->stream, dst + nmax);
		}
		break;
	}

	if (state == MUTE) {
		gain_params->silence_sg_count += frames;
	} else if (state == TRANS_GAIN) {
		gain_params->fade_in_sg_count += frames;
		if (dir == GAIN_ADD)
			gain_params->gain_env += gain_params->step_i64 * frames;
		else
			gain_params->gain_env -= gain_params->step_i64 * frames;
	}

	return 0;
}

bool copier_is_unity_gain(struct copier_gain_params *gain_params)
{
	for (int i = 0; i < MAX_GAIN_COEFFS_CNT; i++) {
		if (gain_params->gain_coeffs[i] != UNITY_GAIN_GENERIC)
			return false;
	}
	return true;
}

#endif /* SOF_USE_RISCV_SIMD(COPIER) */
