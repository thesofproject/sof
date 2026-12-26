// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Real Classic Float AEC backend for the webrtc_aec module.
//
// Wraps WebRtcAec_Create/Init/BufferFarend/Process from the WebRTC AEC
// (Partitioned Block Frequency Domain MDF) floating-point library.
//
// API summary:
//   WebRtcAec_Create()       — allocate Aec handle
//   WebRtcAec_Init()         — configure sample rate (8000, 16000, 32000, 48000 Hz)
//   WebRtcAec_BufferFarend() — queue 10 ms of float echo reference (far-end)
//   WebRtcAec_Process()      — cancel echo from near-end mic frame (float)
//   WebRtcAec_set_config()   — configure NLP suppression mode
//   WebRtcAec_Free()         — release handle
//
// Single-precision floating-point operations lowered to native hardware FPU
// instructions on Panther Lake (intel_ace30_ptl). One handle per channel.

#include <sof/audio/module_adapter/module/generic.h>
#include <errno.h>
#include <math.h>
#include "webrtc_aec.h"
/* The LLEXT build does not force-include the math declarations */
#include "webrtc_aec-mathdecl.h"

#include <webrtc/modules/audio_processing/aec/include/echo_cancellation.h>
#include <webrtc/modules/audio_processing/aec/aec_core.h>

LOG_MODULE_DECLARE(webrtc_aec, CONFIG_SOF_LOG_LEVEL);

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
/* 100 frames of 10 ms */
#define WEBRTC_AEC_ERLE_FRAMES	100
/* Far-end active when the reference frame is above -50 dBFS */
#define WEBRTC_AEC_ERLE_REF_MIN	(32768.0f * 32768.0f * 1e-5f)
#define WEBRTC_AEC_FS_ENERGY	(32768.0f * 32768.0f)
#endif

#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
/* 10 ms frame energy envelopes, lag search -200 .. +600 ms every 5 s */
#define WEBRTC_AEC_XC_HIST	256
#define WEBRTC_AEC_XC_WIN	170
#define WEBRTC_AEC_XC_LAG_MIN	-20
#define WEBRTC_AEC_XC_LAG_MAX	60
#define WEBRTC_AEC_XC_FRAMES	500
#endif

struct webrtc_aec_float_data {
	void   *aec[WEBRTC_AEC_CHANNELS_MAX];
	int     num_mic_channels;
	int     num_ref_channels;
	int     suppression;
	int     stats_frames;
	int16_t ref_peak;
	int16_t mic_peak;
#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
	int     erle_frames;
	int     erle_active;
	float   erle_mic_e;
	float   erle_out_e;
	float   erle_ref_e;
#endif
#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
	int     xc_pos;
	int     xc_count;
	int     xc_frames;
	float   xc_ref[WEBRTC_AEC_XC_HIST];
	float   xc_mic[WEBRTC_AEC_XC_HIST];
#endif
	int     mic_dly_len;	/* microphone delay in samples, 0 for none */
	int     mic_dly_pos[WEBRTC_AEC_CHANNELS_MAX];
	float   *mic_dly;	/* mic_dly_len samples per microphone channel */
	float   ref_gain;	/* linear gain on the reference */
	int     delay_ms;
	float   ref_f[WEBRTC_AEC_CHANNELS_MAX][WEBRTC_AEC_FRAME_SAMPLES_16K];
	float   mic_f[WEBRTC_AEC_FRAME_SAMPLES_16K];
	float   out_f[WEBRTC_AEC_FRAME_SAMPLES_16K];
};

static int webrtc_aec_float_init(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd;

	rd = mod_zalloc(mod, sizeof(*rd));
	if (!rd)
		return -ENOMEM;

	rd->delay_ms = cd->delay_ms;
	cd->backend_data = rd;
	LOG_INF_COMP(mod->dev, "webrtc_aec: Classic Float AEC backend initialised");
	return 0;
}

static int webrtc_aec_float_apply_cfg(struct processing_module *mod,
					struct webrtc_aec_float_data *rd,
					void *inst, int ch)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct AecCore *core = WebRtcAec_aec_core(inst);
	AecConfig config;
	int ret;

	if (core) {
		if (cd->config.float_delay_agnostic) {
			WebRtcAec_enable_delay_agnostic(core, 1);
			WebRtcAec_enable_extended_filter(core, 1);
		}

		/* After WebRtcAec_Init() that sets the library defaults */
		WebRtcAec_enable_linear_only(core, cd->config.float_linear_output);
		if (cd->config.float_mu_permille)
			WebRtcAec_set_normal_mu(core, cd->config.float_mu_permille / 1000.0f);
	}

	config.nlpMode = (cd->high_suppression || rd->suppression > 1) ? kAecNlpAggressive :
			 (rd->suppression == 0) ? kAecNlpConservative : kAecNlpModerate;
	config.skewMode = kAecFalse;
	config.metricsMode = kAecTrue;
	config.delay_logging = IS_ENABLED(CONFIG_WEBRTC_AEC_DELAY_DEBUG) ?
			       kAecTrue : kAecFalse;

	ret = WebRtcAec_set_config(inst, config);
	if (ret) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: set_config ch%d failed %d", ch, ret);
		return ret;
	}

	return 0;
}

static int webrtc_aec_float_configure(struct processing_module *mod, int sample_rate_hz,
				      int filter_len_ms, int suppression,
				      int num_mic_channels, int num_ref_channels)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	int c, ret;

	/* Free previously allocated handles. */
	for (c = 0; c < rd->num_mic_channels; c++) {
		if (rd->aec[c]) {
			WebRtcAec_Free(rd->aec[c]);
			rd->aec[c] = NULL;
		}
	}
	if (rd->mic_dly) {
		mod_free(mod, rd->mic_dly);
		rd->mic_dly = NULL;
	}
	rd->num_mic_channels = 0;
	rd->num_ref_channels = num_ref_channels;
	rd->suppression      = suppression;
	rd->delay_ms         = cd->delay_ms;
	rd->ref_gain         = (float)cd->config.float_ref_gain;

	/* The microphone delay line, zeroed for a silent start */
	rd->mic_dly_len = cd->config.mic_delay_ms * sample_rate_hz / 1000;
	memset(rd->mic_dly_pos, 0, sizeof(rd->mic_dly_pos));
	if (rd->mic_dly_len) {
		rd->mic_dly = mod_zalloc(mod, sizeof(float) * rd->mic_dly_len * num_mic_channels);
		if (!rd->mic_dly) {
			LOG_ERR_COMP(mod->dev, "webrtc_aec: mic delay allocation failed");
			return -ENOMEM;
		}
	}

	/* Classic Float AEC is single-capture-channel per handle, so allocate one per mic. */
	for (c = 0; c < num_mic_channels; c++) {
		rd->aec[c] = WebRtcAec_Create();
		if (!rd->aec[c]) {
			LOG_ERR_COMP(mod->dev, "webrtc_aec: WebRtcAec_Create() failed ch%d", c);
			goto err;
		}

		ret = WebRtcAec_Init(rd->aec[c], sample_rate_hz, sample_rate_hz);
		if (ret) {
			LOG_ERR_COMP(mod->dev,
				 "webrtc_aec: WebRtcAec_Init(ch%d, %d) failed %d",
				 c, sample_rate_hz, ret);
			goto err;
		}

		if (webrtc_aec_float_apply_cfg(mod, rd, rd->aec[c], c))
			goto err;
	}

	rd->num_mic_channels = num_mic_channels;
	rd->stats_frames = 0;
	rd->ref_peak = 0;
	rd->mic_peak = 0;
	LOG_INF_COMP(mod->dev, "webrtc_aec: Float AEC rate=%d high_supp=%d mic_ch=%d ref_ch=%d delay=%d ms ref_gain=%d mic_delay=%d ms linear=%d mu=%d",
		  sample_rate_hz, cd->high_suppression, num_mic_channels, num_ref_channels,
		  rd->delay_ms, cd->config.float_ref_gain, cd->config.mic_delay_ms,
		  cd->config.float_linear_output, cd->config.float_mu_permille);
	return 0;

err:
	for (c = 0; c < num_mic_channels; c++) {
		if (rd->aec[c]) {
			WebRtcAec_Free(rd->aec[c]);
			rd->aec[c] = NULL;
		}
	}
	return -ENOMEM;
}

static int webrtc_aec_float_set_suppression(struct processing_module *mod, bool high_suppression)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	AecConfig config;
	int c, ret;

	if (!rd)
		return 0;

	config.nlpMode = high_suppression ? kAecNlpAggressive : kAecNlpModerate;
	config.skewMode = kAecFalse;
	config.metricsMode = kAecTrue;
	config.delay_logging = IS_ENABLED(CONFIG_WEBRTC_AEC_DELAY_DEBUG) ?
			       kAecTrue : kAecFalse;

	for (c = 0; c < rd->num_mic_channels; c++) {
		if (!rd->aec[c])
			continue;
		ret = WebRtcAec_set_config(rd->aec[c], config);
		if (ret) {
			LOG_ERR_COMP(mod->dev, "webrtc_aec: set_config failed %d ch%d", ret, c);
			return ret;
		}
	}

	LOG_INF_COMP(mod->dev, "webrtc_aec: updated float suppression high=%d nlpMode=%d",
		  high_suppression, config.nlpMode);
	return 0;
}

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
/**
 * \brief Round a level in dB to the nearest integer.
 *
 * \param[in] db Level in dB
 * \return Rounded level
 */
static int webrtc_aec_db_round(float db)
{
	return (int)(db + (db >= 0.0f ? 0.5f : -0.5f));
}

/**
 * \brief Accumulate and trace the ERLE of the Float AEC.
 *
 * The ERLE is measured over the far-end active frames, near-end speech in
 * them lowers the value.
 *
 * \param[in]     mod           Processing module
 * \param[in,out] rd            Float AEC backend data
 * \param[in]     ref_f         Reference frame with the reference gain applied
 * \param[in]     frame_samples Frame length in samples
 */
static void webrtc_aec_float_erle(struct processing_module *mod,
				  struct webrtc_aec_float_data *rd,
				  const float *ref_f, int frame_samples)
{
	const float inv_gain = 1.0f / rd->ref_gain;
	float ref_e = 0.0f, mic_e = 0.0f, out_e = 0.0f;
	float norm;
	int i;

	for (i = 0; i < frame_samples; i++) {
		float r = ref_f[i] * inv_gain;

		ref_e += r * r;
		mic_e += rd->mic_f[i] * rd->mic_f[i];
		out_e += rd->out_f[i] * rd->out_f[i];
	}

	if (ref_e > WEBRTC_AEC_ERLE_REF_MIN * frame_samples) {
		rd->erle_ref_e += ref_e;
		rd->erle_mic_e += mic_e;
		rd->erle_out_e += out_e;
		rd->erle_active++;
	}

	if (++rd->erle_frames < WEBRTC_AEC_ERLE_FRAMES)
		return;

	if (rd->erle_active) {
		float mic = rd->erle_mic_e > 1.0f ? rd->erle_mic_e : 1.0f;
		float out = rd->erle_out_e > 1.0f ? rd->erle_out_e : 1.0f;

		norm = WEBRTC_AEC_FS_ENERGY * rd->erle_active * frame_samples;
		LOG_INF_COMP(mod->dev,
			  "webrtc_aec: ERLE %d dB mic %d ref %d dBFS active %d%%",
			  webrtc_aec_db_round(10.0f * log10f(mic / out)),
			  webrtc_aec_db_round(10.0f * log10f(mic / norm)),
			  webrtc_aec_db_round(10.0f * log10f(rd->erle_ref_e / norm)),
			  rd->erle_active * 100 / WEBRTC_AEC_ERLE_FRAMES);
	}

	rd->erle_frames = 0;
	rd->erle_active = 0;
	rd->erle_mic_e = 0.0f;
	rd->erle_out_e = 0.0f;
	rd->erle_ref_e = 0.0f;
}
#endif

#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
/**
 * \brief Get the energy of a 16-bit frame in dB.
 *
 * \param[in] x             Frame
 * \param[in] frame_samples Frame length in samples
 * \return Energy in dB, of the sum of the squares plus one
 */
static float webrtc_aec_frame_db(const int16_t *x, int frame_samples)
{
	float e = 1.0f;
	int i;

	for (i = 0; i < frame_samples; i++)
		e += (float)x[i] * (float)x[i];

	return 10.0f * log10f(e);
}

/**
 * \brief Get the energy of a float reference frame in dB.
 *
 * \param[in] x             Reference frame with the reference gain applied
 * \param[in] frame_samples Frame length in samples
 * \param[in] ref_gain      Reference gain, removed before the energy
 * \return Energy in dB, of the sum of the squares plus one
 */
static float webrtc_aec_frame_db_f(const float *x, int frame_samples, float ref_gain)
{
	const float inv_gain = 1.0f / ref_gain;
	float e = 1.0f;
	int i;

	for (i = 0; i < frame_samples; i++)
		e += x[i] * inv_gain * x[i] * inv_gain;

	return 10.0f * log10f(e);
}

/**
 * \brief Estimate the echo delay from the frame energy envelopes.
 *
 * A coarse estimate, independent of the AEC delay estimator, for debugging
 * the reference alignment.
 *
 * \param[in]     mod           Processing module
 * \param[in,out] rd            Float AEC backend data
 * \param[in]     ref_f         Reference frame with the reference gain applied
 * \param[in]     mic           Microphone frame
 * \param[in]     frame_samples Frame length in samples
 */
static void webrtc_aec_float_xcorr(struct processing_module *mod,
				   struct webrtc_aec_float_data *rd,
				   const float *ref_f, const int16_t *mic,
				   int frame_samples)
{
	const int h = WEBRTC_AEC_XC_HIST;
	float mean_m = 0.0f, mean_r, smm = 0.0f, smr, srr;
	float best_corr = -2.0f;
	int best_lag = 0;
	int newest, start, lag, n, im, ir;

	rd->xc_ref[rd->xc_pos] = webrtc_aec_frame_db_f(ref_f, frame_samples, rd->ref_gain);
	rd->xc_mic[rd->xc_pos] = webrtc_aec_frame_db(mic, frame_samples);
	newest = rd->xc_pos;
	rd->xc_pos = (rd->xc_pos + 1) % h;
	if (rd->xc_count < h)
		rd->xc_count++;

	if (++rd->xc_frames < WEBRTC_AEC_XC_FRAMES || rd->xc_count < h)
		return;

	rd->xc_frames = 0;

	/* Mic window ends -LAG_MIN frames back so negative lags fit in history */
	start = newest + WEBRTC_AEC_XC_LAG_MIN - WEBRTC_AEC_XC_WIN + 1 + h;
	for (n = 0; n < WEBRTC_AEC_XC_WIN; n++)
		mean_m += rd->xc_mic[(start + n) % h];
	mean_m /= WEBRTC_AEC_XC_WIN;
	for (n = 0; n < WEBRTC_AEC_XC_WIN; n++) {
		float d = rd->xc_mic[(start + n) % h] - mean_m;

		smm += d * d;
	}

	for (lag = WEBRTC_AEC_XC_LAG_MIN; lag <= WEBRTC_AEC_XC_LAG_MAX; lag++) {
		mean_r = 0.0f;
		for (n = 0; n < WEBRTC_AEC_XC_WIN; n++)
			mean_r += rd->xc_ref[(start + n - lag + h) % h];
		mean_r /= WEBRTC_AEC_XC_WIN;

		smr = 0.0f;
		srr = 0.0f;
		for (n = 0; n < WEBRTC_AEC_XC_WIN; n++) {
			im = (start + n) % h;
			ir = (start + n - lag + h) % h;
			smr += (rd->xc_mic[im] - mean_m) * (rd->xc_ref[ir] - mean_r);
			srr += (rd->xc_ref[ir] - mean_r) * (rd->xc_ref[ir] - mean_r);
		}

		if (smm > 0.0f && srr > 0.0f) {
			float c = smr / sqrtf(smm * srr);

			if (c > best_corr) {
				best_corr = c;
				best_lag = lag;
			}
		}
	}

	LOG_INF_COMP(mod->dev, "webrtc_aec: xcorr lag %d ms corr %d%%",
		  best_lag * 10, (int)(best_corr * 100.0f));
}
#endif

static int webrtc_aec_float_set_delay(struct processing_module *mod, int delay_ms)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;

	if (!rd)
		return 0;

	rd->delay_ms = delay_ms;
	return 0;
}

static int webrtc_aec_float_get_metrics(struct processing_module *mod,
					int *erl_db, int *erle_db, int *delay_ms)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	AecMetrics m;

	if (!rd || !rd->aec[0])
		return -EINVAL;

	if (WebRtcAec_GetMetrics(rd->aec[0], &m) != 0)
		return -EINVAL;

	if (erl_db)
		*erl_db = m.erl.instant;
	if (erle_db)
		*erle_db = m.erle.instant;
	if (delay_ms)
		*delay_ms = rd->delay_ms;
	return 0;
}

static int webrtc_aec_float_run_ch(struct processing_module *mod,
				   struct webrtc_aec_float_data *rd,
				   const int16_t *mic, const float *ref_f,
				   int16_t *out, int frame_samples, int ch)
{
	const float *const nearend[1] = { rd->mic_f };
	float *const out_ptrs[1] = { rd->out_f };
	int i, ret;

	if (ch >= rd->num_mic_channels || !rd->aec[ch]) {
		memcpy(out, mic, (size_t)frame_samples * sizeof(int16_t));
		return 0;
	}

	/* Queue the far-end reference block before running near-end echo cancellation. */
	ret = WebRtcAec_BufferFarend(rd->aec[ch], ref_f, (size_t)frame_samples);
	if (ret) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: BufferFarend ch%d failed %d", ch, ret);
		return ret;
	}

	for (i = 0; i < frame_samples; i++) {
		rd->mic_f[i] = (float)mic[i];
#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
		if (ch == 0 && mic[i] > rd->mic_peak)
			rd->mic_peak = mic[i];
#endif
	}

	if (rd->mic_dly_len) {
		float *dly = rd->mic_dly + ch * rd->mic_dly_len;

		for (i = 0; i < frame_samples; i++) {
			float x = rd->mic_f[i];

			rd->mic_f[i] = dly[rd->mic_dly_pos[ch]];
			dly[rd->mic_dly_pos[ch]] = x;
			if (++rd->mic_dly_pos[ch] >= rd->mic_dly_len)
				rd->mic_dly_pos[ch] = 0;
		}
	}

	ret = WebRtcAec_Process(rd->aec[ch], nearend, 1, out_ptrs,
				(size_t)frame_samples, (int16_t)rd->delay_ms, 0);
	if (ret) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: Process ch%d failed %d", ch, ret);
		return ret;
	}

#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
	/* Median < 0 means echo arrives before the aligned reference (non-causal) */
	if (ch == 0 && ++rd->stats_frames >= 500) {
		int median, std;
		float poor;

		if (!WebRtcAec_GetDelayMetrics(rd->aec[0], &median, &std, &poor))
			LOG_INF_COMP(mod->dev,
				  "webrtc_aec: delay median %d std %d ms poor %d%% ref_pk %d mic_pk %d",
				  median, std, (int)(poor * 100.0f), rd->ref_peak, rd->mic_peak);
		rd->stats_frames = 0;
		rd->ref_peak = 0;
		rd->mic_peak = 0;
	}
#endif

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
	if (ch == 0)
		webrtc_aec_float_erle(mod, rd, ref_f, frame_samples);
#endif
#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
	if (ch == 0)
		webrtc_aec_float_xcorr(mod, rd, ref_f, mic, frame_samples);
#endif

	/* Round and saturate float output back into signed 16-bit PCM range. */
	for (i = 0; i < frame_samples; i++) {
		float val = rd->out_f[i];
		if (val > 32767.0f)
			out[i] = 32767;
		else if (val < -32768.0f)
			out[i] = -32768;
		else
			out[i] = (int16_t)(val + (val >= 0.0f ? 0.5f : -0.5f));
	}

	return 0;
}

static int webrtc_aec_float_process_frame(struct processing_module *mod,
					  const int16_t *const *mic,
					  const int16_t *const *ref,
					  int16_t *const *out,
					  int frame_samples,
					  int num_mic_channels, int num_ref_channels)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	const float gain = rd->ref_gain;
	int i, c, ret;

	if (frame_samples <= 0 || frame_samples > WEBRTC_AEC_FRAME_SAMPLES_16K ||
	    num_mic_channels <= 0 || num_mic_channels > WEBRTC_AEC_CHANNELS_MAX ||
	    num_ref_channels <= 0 || num_ref_channels > WEBRTC_AEC_CHANNELS_MAX)
		return -EINVAL;

#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
	for (c = 0; c < num_ref_channels; c++) {
		for (i = 0; i < frame_samples; i++) {
			if (ref[c][i] > rd->ref_peak)
				rd->ref_peak = ref[c][i];
		}
	}
#endif

	/*
	 * Convert reference to float once outside the mic loop: use per-channel ref
	 * when ref and mic counts match, otherwise downmix multi-channel ref to mono.
	 * The reference gain is applied here, see webrtc_aec_config.float_ref_gain.
	 */
	if (num_ref_channels == num_mic_channels) {
		for (c = 0; c < num_ref_channels; c++) {
			for (i = 0; i < frame_samples; i++)
				rd->ref_f[c][i] = (float)ref[c][i] * gain;
		}
	} else if (num_ref_channels == 1) {
		for (i = 0; i < frame_samples; i++)
			rd->ref_f[0][i] = (float)ref[0][i] * gain;
	} else {
		float inv = gain / (float)num_ref_channels;

		for (i = 0; i < frame_samples; i++) {
			float acc = 0.0f;

			for (c = 0; c < num_ref_channels; c++)
				acc += (float)ref[c][i];
			rd->ref_f[0][i] = acc * inv;
		}
	}

	for (c = 0; c < num_mic_channels; c++) {
		const float *ref_f = (num_ref_channels == num_mic_channels) ?
			rd->ref_f[c] : rd->ref_f[0];

		ret = webrtc_aec_float_run_ch(mod, rd, mic[c], ref_f, out[c], frame_samples, c);
		if (ret)
			return ret;
	}

	return 0;
}

static int webrtc_aec_float_process_ch(struct processing_module *mod,
				       const int16_t *mic, const int16_t *ref, int16_t *out,
				       int frame_samples, int ch)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	int i;

	if (frame_samples > WEBRTC_AEC_FRAME_SAMPLES_16K)
		return -EINVAL;

	for (i = 0; i < frame_samples; i++) {
		rd->ref_f[0][i] = (float)ref[i] * rd->ref_gain;
#ifdef CONFIG_WEBRTC_AEC_DELAY_DEBUG
		if (ref[i] > rd->ref_peak)
			rd->ref_peak = ref[i];
#endif
	}

	return webrtc_aec_float_run_ch(mod, rd, mic, rd->ref_f[0], out, frame_samples, ch);
}

static int webrtc_aec_float_free(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_float_data *rd = cd->backend_data;
	int c;

	if (!rd)
		return 0;

	for (c = 0; c < rd->num_mic_channels; c++) {
		if (rd->aec[c]) {
			WebRtcAec_Free(rd->aec[c]);
			rd->aec[c] = NULL;
		}
	}
	if (rd->mic_dly)
		mod_free(mod, rd->mic_dly);
	mod_free(mod, rd);
	cd->backend_data = NULL;
	return 0;
}

const struct webrtc_aec_backend webrtc_aec_backend_float = {
	.name            = "aec_float",
	.id              = WEBRTC_AEC_ID_FLOAT,
	.init            = webrtc_aec_float_init,
	.configure       = webrtc_aec_float_configure,
	.set_suppression = webrtc_aec_float_set_suppression,
	.set_delay       = webrtc_aec_float_set_delay,
	.get_metrics     = webrtc_aec_float_get_metrics,
	.process_ch      = webrtc_aec_float_process_ch,
	.process_frame   = webrtc_aec_float_process_frame,
	.free            = webrtc_aec_float_free,
};
