// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Modern WebRTC AEC3 (C++17) backend for the webrtc_aec module.
//
// Wraps EchoCanceller3 via pure C ABI wrapper functions:
//   webrtc_aec3_create()        — instantiate AEC3 with standard defaults
//   webrtc_aec3_buffer_farend() — queue 10 ms of float echo reference (render)
//   webrtc_aec3_process()       — process capture frame and cancel echo
//   webrtc_aec3_free()          — release handle
//
// Single-precision floating-point operations lowered to native hardware FPU
// instructions on Panther Lake (intel_ace30_ptl).

#include <sof/audio/module_adapter/module/generic.h>
#include <errno.h>
#include <math.h>
#include "webrtc_aec.h"
#include "webrtc_aec3_wrapper.h"

LOG_MODULE_DECLARE(webrtc_aec, CONFIG_SOF_LOG_LEVEL);

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
/* 100 frames of 10 ms */
#define WEBRTC_AEC3_ERLE_FRAMES		100
/* Far-end active when the mean reference channel is above -50 dBFS */
#define WEBRTC_AEC3_ERLE_REF_MIN	(32768.0f * 32768.0f * 1e-5f)
#define WEBRTC_AEC3_FS_ENERGY		(32768.0f * 32768.0f)
#endif

struct webrtc_aec3_data {
	webrtc_aec3_inst_t *aec3;
	struct webrtc_aec3_cfg cfg;	/* configuration for re-creation in reset */
	int     num_mic_channels;
	int     num_ref_channels;
	int     suppression;
	uint32_t aec3_frames;
	uint64_t aec3_ref_cyc;
	uint64_t aec3_mic_cyc;
	uint32_t aec3_max_cyc;		/* maximum frame cycles in the trace period */
#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
	int	erle_frames;		/* frames in the current trace period */
	int	erle_active;		/* frames with an active reference */
	float	erle_mic_e;		/* microphone energy in the active frames */
	float	erle_out_e;		/* output energy in the active frames */
	float	erle_ref_e;		/* mean reference channel energy in the active frames */
#endif
	float	*bufs;			/* one allocation for the frame buffers below */
	float	*ref_f[WEBRTC_AEC_CHANNELS_MAX];	/* num_ref_channels */
	float	*mic_f[WEBRTC_AEC_CHANNELS_MAX];	/* num_mic_channels */
	float	*out_f[WEBRTC_AEC_CHANNELS_MAX];	/* num_mic_channels */
};

static int webrtc_aec3_backend_init(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd;

	rd = mod_zalloc(mod, sizeof(*rd));
	if (!rd)
		return -ENOMEM;

	cd->backend_data = rd;
	comp_info(mod->dev, "webrtc_aec: Modern AEC3 (C++17) backend initialised");
	return 0;
}

/**
 * webrtc_aec3_bufs_alloc() - Allocate the float frame buffers.
 * One 10 ms 16 kHz buffer per reference channel and two per microphone
 * channel, for the input and the output.
 * @mod:              processing module
 * @rd:               backend data
 * @num_mic_channels: microphone channel count
 * @num_ref_channels: reference channel count
 *
 * Return: 0 on success, -ENOMEM if the allocation fails.
 */
static int webrtc_aec3_bufs_alloc(struct processing_module *mod, struct webrtc_aec3_data *rd,
				  int num_mic_channels, int num_ref_channels)
{
	const int len = WEBRTC_AEC_FRAME_SAMPLES_16K;
	float *p;
	int ch;

	if (rd->bufs)
		mod_free(mod, rd->bufs);

	rd->bufs = mod_alloc(mod, sizeof(float) * len * (num_ref_channels + 2 * num_mic_channels));
	if (!rd->bufs)
		return -ENOMEM;

	p = rd->bufs;
	for (ch = 0; ch < num_ref_channels; ch++, p += len)
		rd->ref_f[ch] = p;
	for (ch = 0; ch < num_mic_channels; ch++, p += len)
		rd->mic_f[ch] = p;
	for (ch = 0; ch < num_mic_channels; ch++, p += len)
		rd->out_f[ch] = p;
	return 0;
}

/**
 * webrtc_aec3_backend_create() - Create the AEC3 instance from rd->cfg.
 * With CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE the instance is created into the
 * arena of the instance, which is allocated first if needed. The previous
 * AEC3 instance must have been freed.
 * @mod: processing module
 * @rd:  backend data
 *
 * Return: 0 on success, -ENOMEM if the arena or the instance cannot be
 * allocated.
 */
static int webrtc_aec3_backend_create(struct processing_module *mod,
				      struct webrtc_aec3_data *rd)
{
#if WEBRTC_AEC_HAVE_ARENA
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_arena *arena = &cd->mem.arena;
	int ret;

	ret = webrtc_aec_arena_alloc(&cd->mem, CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE);
	if (ret < 0)
		return ret;

	webrtc_aec_arena_open(&cd->mem);
	rd->aec3 = webrtc_aec3_create_cfg(&rd->cfg);
	webrtc_aec_arena_close(&cd->mem);
	if (arena->overflow)
		comp_warn(mod->dev, "webrtc_aec: AEC3 arena overflow, %zu bytes from heap, increase arena to %zu bytes",
			  arena->overflow, arena->used + arena->overflow);
	else
		comp_info(mod->dev, "webrtc_aec: AEC3 arena used %zu of %d bytes",
			  arena->used, CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE);
#else
	rd->aec3 = webrtc_aec3_create_cfg(&rd->cfg);
#endif
	return rd->aec3 ? 0 : -ENOMEM;
}

static int webrtc_aec3_backend_configure(struct processing_module *mod, int sample_rate_hz,
					 int filter_len_ms, int suppression,
					 int num_mic_channels, int num_ref_channels)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;
	struct webrtc_aec3_cfg cfg = {
		.sample_rate_hz = sample_rate_hz,
		.num_render_channels = (num_ref_channels > WEBRTC_AEC_CHANNELS_MAX) ?
					WEBRTC_AEC_CHANNELS_MAX : num_ref_channels,
		.num_capture_channels = (num_mic_channels > WEBRTC_AEC_CHANNELS_MAX) ?
					 WEBRTC_AEC_CHANNELS_MAX : num_mic_channels,
		.delay_ms = cd->delay_ms,
#ifdef CONFIG_WEBRTC_AEC_AEC3_FILTER_BLOCKS
		.filter_length_blocks = CONFIG_WEBRTC_AEC_AEC3_FILTER_BLOCKS,
#else
		.filter_length_blocks = 12,
#endif
		.coarse_filter_length_blocks = CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER_BLOCKS,
		.linear_output = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_LINEAR_OUTPUT),
		.adapt_rate_pct = CONFIG_WEBRTC_AEC_AEC3_ADAPT_RATE_PCT,
		.capture_delay_ms = CONFIG_WEBRTC_AEC_MIC_DELAY_MS,
		.use_external_delay_estimator = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_EXTERNAL_DELAY_EST),
		.enable_coarse_filter = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER),
		.detect_stereo_content = IS_ENABLED(CONFIG_WEBRTC_AEC_STEREO_CONTENT_DETECT),
		.high_suppression = (cd->high_suppression || suppression > 1),
	};

	int ret;

	if (rd->aec3) {
		webrtc_aec3_free(rd->aec3);
		rd->aec3 = NULL;
	}

	rd->num_mic_channels = 0;
	rd->num_ref_channels = 0;
	rd->suppression = suppression;
	rd->aec3_frames = 0;
	rd->aec3_ref_cyc = 0;
	rd->aec3_mic_cyc = 0;
	rd->aec3_max_cyc = 0;
#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
	rd->erle_frames = 0;
	rd->erle_active = 0;
	rd->erle_mic_e = 0.0f;
	rd->erle_out_e = 0.0f;
	rd->erle_ref_e = 0.0f;
#endif
	rd->cfg = cfg;

	ret = webrtc_aec3_bufs_alloc(mod, rd, cfg.num_capture_channels, cfg.num_render_channels);
	if (ret < 0) {
		comp_err(mod->dev, "webrtc_aec: AEC3 frame buffer allocation failed");
		return ret;
	}

	ret = webrtc_aec3_backend_create(mod, rd);
	if (ret < 0) {
		comp_err(mod->dev, "webrtc_aec: AEC3 creation failed rate=%d mic=%d ref=%d",
			 sample_rate_hz, cfg.num_capture_channels, cfg.num_render_channels);
		return ret;
	}

	rd->num_mic_channels = cfg.num_capture_channels;
	rd->num_ref_channels = cfg.num_render_channels;
	comp_info(mod->dev, "webrtc_aec: AEC3 configured rate=%d mic=%d ref=%d blocks=%d coarse=%d ext_delay=%d stereo_det=%d linear=%d adapt=%d%% mic_delay=%d ms",
		  sample_rate_hz, rd->num_mic_channels, rd->num_ref_channels,
		  cfg.filter_length_blocks, cfg.coarse_filter_length_blocks,
		  cfg.use_external_delay_estimator, cfg.detect_stereo_content,
		  cfg.linear_output && sample_rate_hz == 16000, cfg.adapt_rate_pct,
		  cfg.capture_delay_ms);
	return 0;
}

static int webrtc_aec3_backend_set_suppression(struct processing_module *mod, bool high_suppression)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;

	if (!rd || !rd->aec3)
		return 0;

	rd->cfg.high_suppression = high_suppression;
	webrtc_aec3_set_suppression(rd->aec3, high_suppression);
	comp_info(mod->dev, "webrtc_aec: updated AEC3 suppression high=%d", high_suppression);
	return 0;
}

static int webrtc_aec3_backend_set_delay(struct processing_module *mod, int delay_ms)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;

	if (!rd || !rd->aec3)
		return 0;

	if (delay_ms >= 0)
		rd->cfg.delay_ms = delay_ms;
	return webrtc_aec3_set_delay(rd->aec3, delay_ms);
}

static int webrtc_aec3_backend_get_metrics(struct processing_module *mod,
					   int *erl_db, int *erle_db, int *delay_ms)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;

	if (!rd || !rd->aec3)
		return -EINVAL;

	return webrtc_aec3_get_metrics(rd->aec3, erl_db, erle_db, delay_ms);
}

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
/**
 * webrtc_aec3_db_round() - Round a dB value to the nearest integer.
 * @db: value in dB
 *
 * Return: rounded value
 */
static int webrtc_aec3_db_round(float db)
{
	return (int)(db + (db >= 0.0f ? 0.5f : -0.5f));
}

/**
 * webrtc_aec3_erle() - Accumulate and trace the ERLE every 1 s.
 * Same measure and trace format as the Float AEC: microphone energy versus
 * output energy over the frames with an active reference. The microphone
 * channel 0 is used, it is the downmix for a mono output. Near-end speech in
 * the active frames lowers the value. With the linear output this is the
 * linear filter ERLE, which is not comparable to the Float AEC ERLE with its
 * nonlinear processing.
 * @mod:              processing module
 * @rd:               backend data with the float frame buffers
 * @frame_samples:    samples per channel in the frame
 * @num_ref_channels: reference channel count
 */
static void webrtc_aec3_erle(struct processing_module *mod,
			     struct webrtc_aec3_data *rd, int frame_samples,
			     int num_ref_channels)
{
	float ref_e = 0.0f, mic_e = 0.0f, out_e = 0.0f;
	float norm;
	int i, ch;

	for (ch = 0; ch < num_ref_channels; ch++)
		for (i = 0; i < frame_samples; i++)
			ref_e += rd->ref_f[ch][i] * rd->ref_f[ch][i];
	ref_e /= num_ref_channels;

	for (i = 0; i < frame_samples; i++) {
		mic_e += rd->mic_f[0][i] * rd->mic_f[0][i];
		out_e += rd->out_f[0][i] * rd->out_f[0][i];
	}

	if (ref_e > WEBRTC_AEC3_ERLE_REF_MIN * frame_samples) {
		rd->erle_ref_e += ref_e;
		rd->erle_mic_e += mic_e;
		rd->erle_out_e += out_e;
		rd->erle_active++;
	}

	if (++rd->erle_frames < WEBRTC_AEC3_ERLE_FRAMES)
		return;

	if (rd->erle_active) {
		float mic = rd->erle_mic_e > 1.0f ? rd->erle_mic_e : 1.0f;
		float out = rd->erle_out_e > 1.0f ? rd->erle_out_e : 1.0f;

		norm = WEBRTC_AEC3_FS_ENERGY * rd->erle_active * frame_samples;
		comp_info(mod->dev,
			  "webrtc_aec: ERLE %d dB mic %d ref %d dBFS active %d%%",
			  webrtc_aec3_db_round(10.0f * log10f(mic / out)),
			  webrtc_aec3_db_round(10.0f * log10f(mic / norm)),
			  webrtc_aec3_db_round(10.0f * log10f(rd->erle_ref_e / norm)),
			  rd->erle_active * 100 / WEBRTC_AEC3_ERLE_FRAMES);
	}

	rd->erle_frames = 0;
	rd->erle_active = 0;
	rd->erle_mic_e = 0.0f;
	rd->erle_out_e = 0.0f;
	rd->erle_ref_e = 0.0f;
}
#endif

static int webrtc_aec3_backend_process_frame(struct processing_module *mod,
					     const int16_t *const *mic,
					     const int16_t *const *ref,
					     int16_t *const *out,
					     int frame_samples,
					     int num_mic_channels, int num_ref_channels)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;
	const float *nearend[WEBRTC_AEC_CHANNELS_MAX];
	const float *farend[WEBRTC_AEC_CHANNELS_MAX];
	float *out_ptrs[WEBRTC_AEC_CHANNELS_MAX];
	int i, ch, ret;
#if IS_ENABLED(CONFIG_WEBRTC_AEC_PERF_TELEMETRY)
	uint32_t t0, t1, t2;
#endif

	if (frame_samples <= 0 || frame_samples > WEBRTC_AEC_FRAME_SAMPLES_16K ||
	    num_mic_channels <= 0 || num_mic_channels > WEBRTC_AEC_CHANNELS_MAX ||
	    num_ref_channels <= 0 || num_ref_channels > WEBRTC_AEC_CHANNELS_MAX)
		return -EINVAL;

	if (num_mic_channels != rd->num_mic_channels ||
	    num_ref_channels != rd->num_ref_channels || !rd->aec3) {
		for (ch = 0; ch < num_mic_channels; ch++)
			memcpy(out[ch], mic[ch], (size_t)frame_samples * sizeof(int16_t));
		return 0;
	}

	/* WebRTC AudioBuffer operates on float samples in the [-32768, 32767] range. */
	for (ch = 0; ch < num_ref_channels; ch++) {
		for (i = 0; i < frame_samples; i++)
			rd->ref_f[ch][i] = (float)ref[ch][i];
		farend[ch] = rd->ref_f[ch];
	}

	for (ch = 0; ch < num_mic_channels; ch++) {
		for (i = 0; i < frame_samples; i++)
			rd->mic_f[ch][i] = (float)mic[ch][i];
		nearend[ch] = rd->mic_f[ch];
		out_ptrs[ch] = rd->out_f[ch];
	}

	/* Feed all render channels first so AEC3's block aligner sees the current far-end frame. */
#if IS_ENABLED(CONFIG_WEBRTC_AEC_PERF_TELEMETRY)
	t0 = k_cycle_get_32();
#endif
	ret = webrtc_aec3_buffer_farend(rd->aec3, farend, (size_t)num_ref_channels,
					(size_t)frame_samples);
#if IS_ENABLED(CONFIG_WEBRTC_AEC_PERF_TELEMETRY)
	t1 = k_cycle_get_32();
#endif
	if (ret) {
		comp_err(mod->dev, "webrtc_aec: AEC3 BufferFarend failed %d", ret);
		return ret;
	}

	ret = webrtc_aec3_process(rd->aec3, nearend, (size_t)num_mic_channels,
				  out_ptrs, (size_t)frame_samples);
#if IS_ENABLED(CONFIG_WEBRTC_AEC_PERF_TELEMETRY)
	t2 = k_cycle_get_32();
#endif
	if (ret) {
		comp_err(mod->dev, "webrtc_aec: AEC3 Process failed %d", ret);
		return ret;
	}

#if IS_ENABLED(CONFIG_WEBRTC_AEC_PERF_TELEMETRY)
	rd->aec3_ref_cyc += (uint64_t)(t1 - t0);
	rd->aec3_mic_cyc += (uint64_t)(t2 - t1);
	rd->aec3_max_cyc = MAX(rd->aec3_max_cyc, t2 - t0);
	rd->aec3_frames++;
	if (rd->aec3_frames % 100 == 0) {
		int erl = 0, erle = 0, delay = 0;

		webrtc_aec3_get_metrics(rd->aec3, &erl, &erle, &delay);
		comp_info(mod->dev, "webrtc_aec3 metrics: delay=%d ms erl=%d dB erle=%d dB max=%u kcyc",
			  delay, erl, erle, rd->aec3_max_cyc / 1000);
		rd->aec3_max_cyc = 0;
	}
	if (rd->aec3_frames % 20 == 0) {
		comp_info(mod->dev, "webrtc_aec3 (%dx%d) perf: f=%u ref=%u kcyc mic=%u kcyc tot=%u kcyc",
			  num_ref_channels, num_mic_channels, rd->aec3_frames,
			  (uint32_t)(rd->aec3_ref_cyc / (rd->aec3_frames * 1000)),
			  (uint32_t)(rd->aec3_mic_cyc / (rd->aec3_frames * 1000)),
			  (uint32_t)((rd->aec3_ref_cyc + rd->aec3_mic_cyc) / (rd->aec3_frames * 1000)));
	}
#endif

	/* Saturate float capture output back to S16 before pipeline FIFO writeback. */
	for (ch = 0; ch < num_mic_channels; ch++) {
		for (i = 0; i < frame_samples; i++) {
			float val = rd->out_f[ch][i];
			if (val > 32767.0f)
				out[ch][i] = 32767;
			else if (val < -32768.0f)
				out[ch][i] = -32768;
			else
				out[ch][i] = (int16_t)(val + (val >= 0.0f ? 0.5f : -0.5f));
		}
	}

#ifdef CONFIG_WEBRTC_AEC_ERLE_TRACE
	webrtc_aec3_erle(mod, rd, frame_samples, num_ref_channels);
#endif
	return 0;
}

static int webrtc_aec3_backend_process_ch(struct processing_module *mod,
					  const int16_t *mic, const int16_t *ref, int16_t *out,
					  int frame_samples, int ch)
{
	const int16_t *mic_arr[1] = { mic };
	const int16_t *ref_arr[1] = { ref };
	int16_t *out_arr[1] = { out };

	(void)ch;
	return webrtc_aec3_backend_process_frame(mod, mic_arr, ref_arr, out_arr,
						 frame_samples, 1, 1);
}

static int webrtc_aec3_backend_free(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec3_data *rd = cd->backend_data;

	if (!rd)
		return 0;

	if (rd->aec3) {
		webrtc_aec3_free(rd->aec3);
		rd->aec3 = NULL;
	}
#if WEBRTC_AEC_HAVE_ARENA
	webrtc_aec_arena_free(&cd->mem);
#endif
	if (rd->bufs)
		mod_free(mod, rd->bufs);
	mod_free(mod, rd);
	cd->backend_data = NULL;
	return 0;
}

const struct webrtc_aec_backend webrtc_aec_backend_aec3 = {
	.name            = "aec3",
	.default_delay_ms = CONFIG_WEBRTC_AEC_AEC3_DELAY_MS,
	.init            = webrtc_aec3_backend_init,
	.configure       = webrtc_aec3_backend_configure,
	.set_suppression = webrtc_aec3_backend_set_suppression,
	.set_delay       = webrtc_aec3_backend_set_delay,
	.get_metrics     = webrtc_aec3_backend_get_metrics,
	.process_ch      = webrtc_aec3_backend_process_ch,
	.process_frame   = webrtc_aec3_backend_process_frame,
	.free            = webrtc_aec3_backend_free,
};
