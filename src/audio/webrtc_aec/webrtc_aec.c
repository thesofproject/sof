// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// WebRTC AEC module — SOF IPC4 module_interface core.
//
// Accepts dual IPC4 input pins (queue 0 = microphone capture, queue 1 = playback
// echo reference) and produces a single echo-cancelled capture stream.
// Handles multi-rate 10 ms frame accumulation, optional 48/32 <-> 16 kHz
// resampling, S16/S32 sample conversion, and IPC4 switch controls before
// delegating echo cancellation to the selected backend.

#include <sof/audio/module_adapter/module/generic.h>
#include <module/audio/source_api.h>
#include <module/audio/sink_api.h>
#include <sof/audio/audio_stream.h>
#include <ipc4/header.h>
#include <sof/math/numbers.h>
#include <module/module/init.h>
#include <sof/lib/string.h>
#include <limits.h>
#include <stddef.h>
#include <errno.h>
#include <stdint.h>
#include "webrtc_aec.h"

#if !CONFIG_COMP_WEBRTC_AEC_STUB
#include <signal_processing_library.h>
#else
static inline void WebRtcSpl_Resample48khzTo16khz(const int16_t *in, int16_t *out, void *state, int32_t *tmp)
{
	(void)in; (void)out; (void)state; (void)tmp;
}
static inline void WebRtcSpl_ResetResample48khzTo16khz(void *state)
{
	(void)state;
}
static inline void WebRtcSpl_Resample16khzTo48khz(const int16_t *in, int16_t *out, void *state, int32_t *tmp)
{
	(void)in; (void)out; (void)state; (void)tmp;
}
static inline void WebRtcSpl_ResetResample16khzTo48khz(void *state)
{
	(void)state;
}
static inline void WebRtcSpl_DownsampleBy2(const int16_t *in, size_t len, int16_t *out, int32_t *state)
{
	(void)in; (void)len; (void)out; (void)state;
}
static inline void WebRtcSpl_UpsampleBy2(const int16_t *in, size_t len, int16_t *out, int32_t *state)
{
	(void)in; (void)len; (void)out; (void)state;
}
#endif

#if !CONFIG_COMP_WEBRTC_AEC_STUB && !CONFIG_WEBRTC_AEC_BACKEND_FLOAT && \
	!CONFIG_WEBRTC_AEC_BACKEND_AEC3 && !CONFIG_WEBRTC_AEC_BACKEND_AECM
#error "webrtc_aec: select at least one backend"
#endif

SOF_DEFINE_REG_UUID(webrtc_aec);
LOG_MODULE_REGISTER(webrtc_aec, CONFIG_SOF_LOG_LEVEL);

/* ----------------------------------------------------------------
 * Helper: convert between S32/S16 interleaved ↔ per-channel S16
 * (matching the style of google_rtc_audio_processing.c)
 * ---------------------------------------------------------------- */

/**
 * src_to_s16() - Copy frames from a source into per-channel S16 scratch.
 * Handles both S16 and S32 pipeline formats.
 * @src:    SOF source (provides source_get_data / source_release_data)
 * @n:      number of frames to consume
 * @dst:    per-channel S16 destination (ch × frame_samples)
 * @frame0: offset within dst at which to start writing
 * @ch:     number of channels
 * @is_s32: true if the pipeline format is S32_LE
 */
static void src_to_s16(struct sof_source *src, int n,
		       int16_t *const *dst,
		       int frame0, int ch, bool is_s32)
{
	size_t sample_sz = is_s32 ? sizeof(int32_t) : sizeof(int16_t);
	size_t frame_bytes = (size_t)ch * sample_sz;
	size_t nbytes = (size_t)n * frame_bytes;
	struct cir_buf_source source_buf;
	size_t bufsz;
	int remaining = n;
	int cur_frame = frame0;
	int err;

	err = source_get_data(src, nbytes, &source_buf.ptr, &source_buf.buf_start, &bufsz);
	if (err)
		return; /* shouldn't happen if caller checked availability */
	source_buf.buf_end = (const char *)source_buf.buf_start + bufsz;

	while (remaining > 0) {
		size_t fmax = circ_buf_frames_without_wrap(source_buf.ptr, source_buf.buf_end,
							  sample_sz, (size_t)ch);
		size_t chunk = MIN((size_t)remaining, fmax);
		size_t i;
		int c;

		for (i = 0; i < chunk; i++) {
			for (c = 0; c < ch; c++) {
				if (is_s32) {
					int32_t s = *(const int32_t *)source_buf.ptr;

					dst[c][cur_frame + i] = (int16_t)(s >> 16);
					source_buf.ptr = (const char *)source_buf.ptr + sizeof(int32_t);
				} else {
					dst[c][cur_frame + i] = *(const int16_t *)source_buf.ptr;
					source_buf.ptr = (const char *)source_buf.ptr + sizeof(int16_t);
				}
			}
		}

		remaining -= (int)chunk;
		cur_frame += (int)chunk;
		source_buf.ptr = source_cir_buf_wrap(source_buf.ptr, source_buf.buf_start, source_buf.buf_end);
	}

	source_release_data(src, nbytes);
}

/**
 * src_to_s16_avg() - Copy frames from a source into mono S16 scratch.
 * Averages all channels of each frame, for a mono output from a
 * multi-channel microphone. Handles both S16 and S32 pipeline formats.
 * @src:    SOF source (provides source_get_data / source_release_data)
 * @n:      number of frames to consume
 * @dst:    S16 destination, only dst[0] is written
 * @frame0: offset within dst at which to start writing
 * @ch:     number of source channels
 * @is_s32: true if the pipeline format is S32_LE
 */
static void src_to_s16_avg(struct sof_source *src, int n,
			   int16_t *const *dst,
			   int frame0, int ch, bool is_s32)
{
	size_t sample_sz = is_s32 ? sizeof(int32_t) : sizeof(int16_t);
	size_t frame_bytes = (size_t)ch * sample_sz;
	size_t nbytes = (size_t)n * frame_bytes;
	struct cir_buf_source source_buf;
	size_t bufsz;
	int remaining = n;
	int cur_frame = frame0;
	int err;

	err = source_get_data(src, nbytes, &source_buf.ptr, &source_buf.buf_start, &bufsz);
	if (err)
		return; /* shouldn't happen if caller checked availability */
	source_buf.buf_end = (const char *)source_buf.buf_start + bufsz;

	while (remaining > 0) {
		size_t fmax = circ_buf_frames_without_wrap(source_buf.ptr, source_buf.buf_end,
							  sample_sz, (size_t)ch);
		size_t chunk = MIN((size_t)remaining, fmax);
		size_t i;
		int c;

		for (i = 0; i < chunk; i++) {
			int64_t acc = 0;

			for (c = 0; c < ch; c++) {
				if (is_s32) {
					acc += *(const int32_t *)source_buf.ptr;
					source_buf.ptr = (const char *)source_buf.ptr + sizeof(int32_t);
				} else {
					acc += *(const int16_t *)source_buf.ptr;
					source_buf.ptr = (const char *)source_buf.ptr + sizeof(int16_t);
				}
			}

			/* The average of in-range samples stays in range */
			acc /= ch;
			dst[0][cur_frame + i] = is_s32 ? (int16_t)(acc >> 16) : (int16_t)acc;
		}

		remaining -= (int)chunk;
		cur_frame += (int)chunk;
		source_buf.ptr = source_cir_buf_wrap(source_buf.ptr, source_buf.buf_start, source_buf.buf_end);
	}

	source_release_data(src, nbytes);
}

/**
 * s16_to_sink() - Write per-channel S16 output to a SOF sink.
 * Upshifts to S32 if the pipeline format requires it, handling buffer wrapping.
 * @dst:    SOF sink
 * @src:    per-channel S16 source (ch × frame_samples, from index 0)
 * @n:      number of frames to write
 * @ch:     number of channels
 * @is_s32: true if the pipeline format is S32_LE
 */
static void s16_to_sink(struct sof_sink *dst, int16_t *const *src,
			int n, int ch, bool is_s32)
{
	size_t sample_sz = is_s32 ? sizeof(int32_t) : sizeof(int16_t);
	size_t frame_bytes = (size_t)ch * sample_sz;
	size_t nbytes = (size_t)n * frame_bytes;
	struct cir_buf_sink sink_buf;
	size_t bufsz;
	int remaining = n;
	int cur_frame = 0;
	int err;

	err = sink_get_buffer(dst, nbytes, &sink_buf.ptr, &sink_buf.buf_start, &bufsz);
	if (err)
		return;
	sink_buf.buf_end = (char *)sink_buf.buf_start + bufsz;

	while (remaining > 0) {
		size_t fmax = circ_buf_frames_without_wrap(sink_buf.ptr, sink_buf.buf_end,
							  sample_sz, (size_t)ch);
		size_t chunk = MIN((size_t)remaining, fmax);
		size_t i;
		int c;

		for (i = 0; i < chunk; i++) {
			for (c = 0; c < ch; c++) {
				if (is_s32) {
					*(int32_t *)sink_buf.ptr = (int32_t)src[c][cur_frame + i] << 16;
					sink_buf.ptr = (char *)sink_buf.ptr + sizeof(int32_t);
				} else {
					*(int16_t *)sink_buf.ptr = src[c][cur_frame + i];
					sink_buf.ptr = (char *)sink_buf.ptr + sizeof(int16_t);
				}
			}
		}

		remaining -= (int)chunk;
		cur_frame += (int)chunk;
		sink_buf.ptr = cir_buf_wrap(sink_buf.ptr, sink_buf.buf_start, sink_buf.buf_end);
	}

	sink_commit_buffer(dst, nbytes);
}

static int src_drop_frames(struct sof_source *src, int frames)
{
	size_t frame_bytes = source_get_frame_bytes(src);
	const void *data_ptr, *buf_start;
	size_t buf_size, nbytes;
	int err;

	if (frames <= 0 || !frame_bytes)
		return 0;

	nbytes = (size_t)frames * frame_bytes;
	err = source_get_data(src, nbytes, &data_ptr, &buf_start, &buf_size);
	if (err)
		return err;

	source_release_data(src, nbytes);
	return 0;
}

static void webrtc_aec_resolve_sources(struct sof_source **sources, int num_of_sources,
				       int *mic_idx, int *ref_idx)
{
	uint32_t q0, q1;

	*mic_idx = 0;
	*ref_idx = -1;

	if (num_of_sources <= 1)
		return;

	/*
	 * IPC4 binds topology Pin 0 (queue 0) to the capture microphone stream and
	 * Pin 1 (queue 1) to the playback echo reference. Resolve via queue IDs
	 * because sources[] order depends on pipeline attachment order.
	 */
	q0 = IPC4_SINK_QUEUE_ID(source_get_id(sources[0]));
	q1 = IPC4_SINK_QUEUE_ID(source_get_id(sources[1]));
	if (q0 != q1 && q1 < q0) {
		*mic_idx = 1;
		*ref_idx = 0;
	} else {
		*mic_idx = 0;
		*ref_idx = 1;
	}
}

/* ----------------------------------------------------------------
 * Configuration blob
 * ---------------------------------------------------------------- */

/**
 * \brief Set the configuration defaults from Kconfig.
 *
 * The options of a backend that is not built get the Kconfig defaults.
 *
 * \param[out] cfg Configuration to set
 */
static void webrtc_aec_config_defaults(struct webrtc_aec_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	if (IS_ENABLED(CONFIG_WEBRTC_AEC_SELECT_FLOAT))
		cfg->backend = WEBRTC_AEC_ID_FLOAT;
	else if (IS_ENABLED(CONFIG_WEBRTC_AEC_SELECT_AEC3))
		cfg->backend = WEBRTC_AEC_ID_AEC3;
	else if (IS_ENABLED(CONFIG_WEBRTC_AEC_SELECT_AECM))
		cfg->backend = WEBRTC_AEC_ID_AECM;
	else
		cfg->backend = WEBRTC_AEC_ID_AUTO;

	cfg->suppression = CONFIG_WEBRTC_AEC_SUPPRESSION_LEVEL;
	cfg->downmix_ref = IS_ENABLED(CONFIG_WEBRTC_AEC_STEREO_DOWNMIX_REF);
#ifdef CONFIG_WEBRTC_AEC_MIC_DELAY_MS
	cfg->mic_delay_ms = CONFIG_WEBRTC_AEC_MIC_DELAY_MS;
#else
	cfg->mic_delay_ms = 8;
#endif
#ifdef CONFIG_WEBRTC_AEC_DELAY_MS
	cfg->float_delay_ms = CONFIG_WEBRTC_AEC_DELAY_MS;
#endif
#ifdef CONFIG_WEBRTC_AEC_REF_GAIN
	cfg->float_ref_gain = CONFIG_WEBRTC_AEC_REF_GAIN;
#else
	cfg->float_ref_gain = 16;
#endif
	cfg->float_linear_output = IS_ENABLED(CONFIG_WEBRTC_AEC_FLOAT_LINEAR_OUTPUT);
	cfg->float_delay_agnostic = IS_ENABLED(CONFIG_WEBRTC_AEC_DELAY_AGNOSTIC);
#ifdef CONFIG_WEBRTC_AEC_AEC3_DELAY_MS
	cfg->aec3_delay_ms = CONFIG_WEBRTC_AEC_AEC3_DELAY_MS;
#else
	cfg->aec3_delay_ms = 20;
#endif
	cfg->aec3_external_delay_est = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_EXTERNAL_DELAY_EST);
#ifdef CONFIG_WEBRTC_AEC_AEC3_FILTER_BLOCKS
	cfg->aec3_filter_blocks = CONFIG_WEBRTC_AEC_AEC3_FILTER_BLOCKS;
	cfg->aec3_coarse_filter_blocks = CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER_BLOCKS;
	cfg->aec3_adapt_rate_pct = CONFIG_WEBRTC_AEC_AEC3_ADAPT_RATE_PCT;
	cfg->aec3_arena_kb = DIV_ROUND_UP(CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE, 1024);
#else
	cfg->aec3_filter_blocks = 12;
	cfg->aec3_adapt_rate_pct = 100;
#endif
	cfg->aec3_coarse_filter = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER);
	cfg->aec3_linear_output = IS_ENABLED(CONFIG_WEBRTC_AEC_AEC3_LINEAR_OUTPUT);
	cfg->aec3_stereo_content_detect = IS_ENABLED(CONFIG_WEBRTC_AEC_STEREO_CONTENT_DETECT);
#ifdef CONFIG_WEBRTC_AEC_AECM_DELAY_MS
	cfg->aecm_delay_ms = CONFIG_WEBRTC_AEC_AECM_DELAY_MS;
#else
	cfg->aecm_delay_ms = 20;
#endif
	cfg->aecm_filter_len_ms = CONFIG_WEBRTC_AEC_FILTER_LEN_MS;
}

/** \brief Valid range of a configuration field. */
struct webrtc_aec_config_range {
	const char *name;	/**< Field name for the error trace */
	size_t offset;		/**< Field offset in struct webrtc_aec_config */
	int32_t min;		/**< Minimum value */
	int32_t max;		/**< Maximum value */
};

#define WEBRTC_AEC_RANGE(field, lo, hi) \
	{ #field, offsetof(struct webrtc_aec_config, field), lo, hi }

static const struct webrtc_aec_config_range webrtc_aec_config_ranges[] = {
	WEBRTC_AEC_RANGE(backend, WEBRTC_AEC_ID_AUTO, WEBRTC_AEC_ID_AECM),
	WEBRTC_AEC_RANGE(suppression, 0, 2),
	WEBRTC_AEC_RANGE(mic_delay_ms, 0, WEBRTC_AEC_MIC_DELAY_MAX_MS),
	WEBRTC_AEC_RANGE(downmix_ref, 0, 1),
	WEBRTC_AEC_RANGE(float_delay_ms, 0, 15),
	WEBRTC_AEC_RANGE(float_ref_gain, 1, 256),
	WEBRTC_AEC_RANGE(float_linear_output, 0, 1),
	WEBRTC_AEC_RANGE(float_mu_permille, 0, 1000),
	WEBRTC_AEC_RANGE(float_delay_agnostic, 0, 1),
	WEBRTC_AEC_RANGE(aec3_delay_ms, 0, 500),
	WEBRTC_AEC_RANGE(aec3_external_delay_est, 0, 1),
	WEBRTC_AEC_RANGE(aec3_filter_blocks, 1, 30),
	WEBRTC_AEC_RANGE(aec3_coarse_filter, 0, 1),
	WEBRTC_AEC_RANGE(aec3_coarse_filter_blocks, 0, 30),
	WEBRTC_AEC_RANGE(aec3_linear_output, 0, 1),
	WEBRTC_AEC_RANGE(aec3_adapt_rate_pct, 10, 100),
	WEBRTC_AEC_RANGE(aec3_stereo_content_detect, 0, 1),
	WEBRTC_AEC_RANGE(aec3_arena_kb, 0, 4096),
	WEBRTC_AEC_RANGE(aecm_delay_ms, 0, 500),
	WEBRTC_AEC_RANGE(aecm_filter_len_ms, 32, 128),
};

/**
 * \brief Get a built backend by its identifier.
 *
 * \param[in] id Backend identifier
 * \return Backend, NULL if the backend is not built
 */
static const struct webrtc_aec_backend *webrtc_aec_backend_by_id(int32_t id)
{
	switch (id) {
#if CONFIG_WEBRTC_AEC_BACKEND_FLOAT
	case WEBRTC_AEC_ID_FLOAT:
		return &webrtc_aec_backend_float;
#endif
#if CONFIG_WEBRTC_AEC_BACKEND_AEC3
	case WEBRTC_AEC_ID_AEC3:
		return &webrtc_aec_backend_aec3;
#endif
#if CONFIG_WEBRTC_AEC_BACKEND_AECM
	case WEBRTC_AEC_ID_AECM:
		return &webrtc_aec_backend_aecm;
#endif
	default:
		return NULL;
	}
}

/**
 * \brief Check a configuration.
 *
 * \param[in] mod Processing module
 * \param[in] cfg Configuration to check
 * \return 0 if valid, -EINVAL otherwise
 */
static int webrtc_aec_config_check(struct processing_module *mod,
				   const struct webrtc_aec_config *cfg)
{
	const struct webrtc_aec_config_range *r;
	int32_t val;
	int i;

	for (i = 0; i < ARRAY_SIZE(webrtc_aec_config_ranges); i++) {
		r = &webrtc_aec_config_ranges[i];
		val = *(const int32_t *)((const uint8_t *)cfg + r->offset);
		if (val < r->min || val > r->max) {
			LOG_ERR_COMP(mod->dev, "webrtc_aec: config %s %d not in %d - %d",
				 r->name, val, r->min, r->max);
			return -EINVAL;
		}
	}

	if (cfg->aecm_filter_len_ms != 32 && cfg->aecm_filter_len_ms != 64 &&
	    cfg->aecm_filter_len_ms != 128) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: config aecm_filter_len_ms %d not 32, 64 or 128",
			 cfg->aecm_filter_len_ms);
		return -EINVAL;
	}

	if (!IS_ENABLED(CONFIG_COMP_WEBRTC_AEC_STUB) && cfg->backend != WEBRTC_AEC_ID_AUTO &&
	    !webrtc_aec_backend_by_id(cfg->backend)) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: config backend %d is not built",
			 cfg->backend);
		return -EINVAL;
	}

	return 0;
}

/**
 * \brief Set the configuration from the bytes control payload.
 *
 * The fields that a short blob does not contain get the Kconfig defaults.
 *
 * \param[in] mod  Processing module
 * \param[in] data Payload, struct webrtc_aec_config or a beginning of it
 * \param[in] size Payload size in bytes
 * \return 0 on success, -EINVAL for an invalid blob
 */
static int webrtc_aec_config_set(struct processing_module *mod, const uint8_t *data,
				 size_t size)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_config cfg;
	int ret;

	if (!size || size > sizeof(cfg) || size % sizeof(int32_t)) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: invalid config size %zu, max %zu",
			 size, sizeof(cfg));
		return -EINVAL;
	}

	webrtc_aec_config_defaults(&cfg);
	memcpy_s(&cfg, sizeof(cfg), data, size);
	ret = webrtc_aec_config_check(mod, &cfg);
	if (ret)
		return ret;

	cd->config = cfg;
	LOG_INF_COMP(mod->dev, "webrtc_aec: config backend %d supp %d mic_delay %d, %s",
		  cfg.backend, cfg.suppression, cfg.mic_delay_ms,
		  cd->configured ? "used at next stream start" : "updated");
	return 0;
}

/**
 * \brief Get the echo path delay of a backend from the configuration.
 *
 * \param[in] cfg Configuration
 * \param[in] id  Backend identifier
 * \return Delay in ms
 */
static int webrtc_aec_config_delay(const struct webrtc_aec_config *cfg,
				   enum webrtc_aec_backend_id id)
{
	switch (id) {
	case WEBRTC_AEC_ID_FLOAT:
		return cfg->float_delay_ms;
	case WEBRTC_AEC_ID_AEC3:
		return cfg->aec3_delay_ms;
	case WEBRTC_AEC_ID_AECM:
		return cfg->aecm_delay_ms;
	default:
		return 0;
	}
}

/* ----------------------------------------------------------------
 * module_interface operations
 * ---------------------------------------------------------------- */

__cold static int webrtc_aec_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct webrtc_aec_comp_data *cd;

	assert_can_be_cold();
	LOG_INF_COMP(dev, "webrtc_aec: init");

	/* Buffers and backend state are allocated in prepare() for the formats. */
	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;
	cd->mem.mod = mod;
	cd->enabled = false;
	cd->high_suppression = false;
	webrtc_aec_config_defaults(&cd->config);

	/* Two input pins: mic + echo reference. */
	mod->max_sources = 2;

	return 0;
}

/**
 * \brief Select the backend for the negotiated formats.
 *
 * The configured backend, or with WEBRTC_AEC_ID_AUTO the backend for the
 * echo reference channel count, see WEBRTC_AEC_SELECT_AUTO in Kconfig.
 *
 * \param[in] cd Module data with effective_ref_ch set
 * \return Backend
 */
static const struct webrtc_aec_backend *
webrtc_aec_select_backend(const struct webrtc_aec_comp_data *cd)
{
#if CONFIG_COMP_WEBRTC_AEC_STUB
	return &webrtc_aec_backend_stub;
#else
	/* webrtc_aec_config_check() allows only built backends */
	if (cd->config.backend != WEBRTC_AEC_ID_AUTO)
		return webrtc_aec_backend_by_id(cd->config.backend);

#if CONFIG_WEBRTC_AEC_BACKEND_AEC3
	/* AEC3 cancels a multi-channel reference jointly */
	if (cd->effective_ref_ch > 1)
		return &webrtc_aec_backend_aec3;
#endif
#if CONFIG_WEBRTC_AEC_BACKEND_FLOAT
	return &webrtc_aec_backend_float;
#elif CONFIG_WEBRTC_AEC_BACKEND_AECM
	return &webrtc_aec_backend_aecm;
#else
	return &webrtc_aec_backend_aec3;
#endif
#endif
}

/**
 * \brief Take a buffer from the prepare() allocation.
 *
 * \param[in]     base Allocation start, NULL to only compute the size
 * \param[in,out] off  Offset of the next buffer in the allocation
 * \param[in]     size Buffer size in bytes
 * \return Buffer, NULL if base is NULL
 */
static void *webrtc_aec_take(uint8_t *base, size_t *off, size_t size)
{
	void *p = base ? base + *off : NULL;

	*off += ROUND_UP(size, WEBRTC_AEC_BUF_ALIGN);
	return p;
}

/**
 * \brief Lay out the buffers for the negotiated channel counts and rate.
 *
 * \param[in] cd   Module data with the formats set
 * \param[in] base Allocation start to set the buffer pointers, NULL to only
 *                 compute the size
 * \return Allocation size in bytes
 */
static size_t webrtc_aec_bufs_layout(struct webrtc_aec_comp_data *cd, uint8_t *base)
{
	size_t fifo_bytes = (size_t)cd->fifo_frames * sizeof(int16_t);
	size_t f16_bytes = WEBRTC_AEC_FRAME_SAMPLES_16K * sizeof(int16_t);
	size_t off = 0;
	int c;

	for (c = 0; c < cd->mic_channels; c++) {
		cd->mic_buf[c] = webrtc_aec_take(base, &off, fifo_bytes);
		cd->out_fifo[c] = webrtc_aec_take(base, &off, fifo_bytes);
	}
	for (c = 0; c < cd->ref_channels; c++)
		cd->ref_buf[c] = webrtc_aec_take(base, &off, fifo_bytes);

	if (cd->resamp_mode == WEBRTC_AEC_RESAMP_NONE)
		return off;

	for (c = 0; c < cd->mic_channels; c++) {
		cd->mic16[c] = webrtc_aec_take(base, &off, f16_bytes);
		cd->out16[c] = webrtc_aec_take(base, &off, f16_bytes);
	}
	for (c = 0; c < cd->ref_channels; c++)
		cd->ref16[c] = webrtc_aec_take(base, &off, f16_bytes);

	cd->mic_down = webrtc_aec_take(base, &off, sizeof(*cd->mic_down) * cd->mic_channels);
	cd->ref_down = webrtc_aec_take(base, &off, sizeof(*cd->ref_down) * cd->ref_channels);
	cd->out_up = webrtc_aec_take(base, &off, sizeof(*cd->out_up) * cd->mic_channels);
	if (cd->resamp_mode == WEBRTC_AEC_RESAMP_48_TO_16)
		cd->resamp_tmpmem = webrtc_aec_take(base, &off,
						    sizeof(int32_t) * WEBRTC_AEC_RESAMP_TMP_LEN);

	return off;
}

/**
 * \brief Get the pipeline period of the module in frames.
 *
 * \param[in] mic             Microphone source
 * \param[in] out             Output sink
 * \param[in] mic_frame_bytes Microphone frame size in bytes
 * \param[in] out_frame_bytes Output frame size in bytes
 * \return The larger of the source and sink periods in frames
 */
static int webrtc_aec_period_frames(struct sof_source *mic, struct sof_sink *out,
				    int mic_frame_bytes, int out_frame_bytes)
{
	int in = mic_frame_bytes ? (int)(source_get_min_available(mic) / mic_frame_bytes) : 0;
	int sink = out_frame_bytes ? (int)(sink_get_min_free_space(out) / out_frame_bytes) : 0;

	return MAX(in, sink);
}

/**
 * \brief Allocate the buffers for the negotiated channel counts and rate.
 *
 * The FIFOs hold one pipeline period and one 10 ms block, so that a period
 * longer than the block is consumed completely in every call, but at least
 * WEBRTC_AEC_FIFO_BLOCKS blocks.
 *
 * \param[in] mod           Processing module with the formats set in its data
 * \param[in] period_frames Pipeline period in frames
 * \return 0 on success, -ENOMEM if the allocation fails
 */
static int webrtc_aec_bufs_alloc(struct processing_module *mod, int period_frames)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	size_t size;

	cd->fifo_frames = MAX(WEBRTC_AEC_FIFO_BLOCKS * cd->frame_samples,
			      period_frames + cd->frame_samples);
	size = webrtc_aec_bufs_layout(cd, NULL);
	cd->bufs = mod_zalloc(mod, size);
	if (!cd->bufs) {
		LOG_ERR_COMP(mod->dev, "webrtc_aec: failed to allocate %zu bytes of buffers", size);
		return -ENOMEM;
	}

	webrtc_aec_bufs_layout(cd, cd->bufs);
	LOG_INF_COMP(mod->dev, "webrtc_aec: allocated %zu bytes of buffers", size);
	return 0;
}

/**
 * \brief Free the buffers and the backend state allocated in prepare().
 *
 * \param[in] mod Processing module
 */
static void webrtc_aec_release(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct webrtc_aec_mem *prev;

	cd->configured = false;
	if (cd->backend && cd->backend->free) {
		prev = webrtc_aec_mem_enter(&cd->mem);
		cd->backend->free(mod);
		webrtc_aec_mem_exit(prev);
	}
	cd->backend = NULL;

	if (cd->bufs) {
		mod_free(mod, cd->bufs);
		cd->bufs = NULL;
	}
}

static void webrtc_aec_reset_resamplers(struct webrtc_aec_comp_data *cd)
{
	int c;

	if (cd->resamp_mode == WEBRTC_AEC_RESAMP_48_TO_16) {
		for (c = 0; c < cd->mic_channels; c++) {
			WebRtcSpl_ResetResample48khzTo16khz((void *)&cd->mic_down[c].s48);
			WebRtcSpl_ResetResample16khzTo48khz((void *)&cd->out_up[c].s48);
		}
		for (c = 0; c < cd->ref_channels; c++)
			WebRtcSpl_ResetResample48khzTo16khz((void *)&cd->ref_down[c].s48);
	} else if (cd->resamp_mode == WEBRTC_AEC_RESAMP_32_TO_16) {
		memset(cd->mic_down, 0, sizeof(*cd->mic_down) * cd->mic_channels);
		memset(cd->out_up, 0, sizeof(*cd->out_up) * cd->mic_channels);
		memset(cd->ref_down, 0, sizeof(*cd->ref_down) * cd->ref_channels);
	}
}

__cold static int webrtc_aec_prepare(struct processing_module *mod,
				     struct sof_source **sources, int num_of_sources,
				     struct sof_sink **sinks, int num_of_sinks)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct webrtc_aec_mem *prev;
	int mic_fmt, ref_fmt, out_fmt, mic_rate, ref_rate, ret;

	assert_can_be_cold();

	/* Free the state of a previous prepare() without reset() */
	webrtc_aec_release(mod);
	cd->downmix_ref = cd->config.downmix_ref;

	if ((num_of_sources != 1 && num_of_sources != 2) || num_of_sinks != 1) {
		LOG_ERR_COMP(dev, "webrtc_aec: need 1 or 2 sources and 1 sink (got %d/%d)",
			 num_of_sources, num_of_sinks);
		return -EINVAL;
	}

	webrtc_aec_resolve_sources(sources, num_of_sources, &cd->mic_src, &cd->ref_src);

	mic_fmt  = source_get_frm_fmt(sources[cd->mic_src]);
	mic_rate = source_get_rate(sources[cd->mic_src]);
	cd->mic_in_channels = source_get_channels(sources[cd->mic_src]);

	if (cd->ref_src >= 0) {
		/* Pin 1 may come from a separate render pipeline; apply its IPC4 pin format. */
		if (!mod->priv.cfg.input_pins || mod->priv.cfg.nb_input_pins < 2) {
			LOG_ERR_COMP(dev, "webrtc_aec: no reference pin format");
			return -EINVAL;
		}
		ipc4_update_source_format(sources[cd->ref_src],
					  &mod->priv.cfg.input_pins[1].audio_fmt);
		ref_fmt  = source_get_frm_fmt(sources[cd->ref_src]);
		ref_rate = source_get_rate(sources[cd->ref_src]);
		cd->ref_channels = source_get_channels(sources[cd->ref_src]);
		if (mic_rate != ref_rate) {
			LOG_ERR_COMP(dev, "webrtc_aec: mic_rate %d != ref_rate %d", mic_rate, ref_rate);
			return -EINVAL;
		}
	} else {
		ref_fmt  = mic_fmt;
		ref_rate = mic_rate;
		cd->ref_channels = 1;
	}

	if (cd->mic_in_channels <= 0 || cd->mic_in_channels > WEBRTC_AEC_CHANNELS_MAX) {
		LOG_ERR_COMP(dev, "webrtc_aec: invalid mic_channels %d (max %d)",
			 cd->mic_in_channels, WEBRTC_AEC_CHANNELS_MAX);
		return -EINVAL;
	}

	/*
	 * The output channel count follows the sink format. A mono output from a
	 * multi-channel microphone averages the microphone channels before the AEC,
	 * e.g. for a mono WoV KPB with a stereo echo reference. Otherwise the
	 * output has one channel per microphone channel.
	 */
	cd->downmix_mic = cd->mic_in_channels > 1 && sink_get_channels(sinks[0]) == 1;
	cd->mic_channels = cd->downmix_mic ? 1 : cd->mic_in_channels;
	if (sink_get_channels(sinks[0]) != cd->mic_channels) {
		LOG_ERR_COMP(dev, "webrtc_aec: output channels %d do not match mic channels %d (input %d)",
			 sink_get_channels(sinks[0]), cd->mic_channels, cd->mic_in_channels);
		return -EINVAL;
	}
	if (cd->ref_channels <= 0 || cd->ref_channels > WEBRTC_AEC_CHANNELS_MAX) {
		LOG_ERR_COMP(dev, "webrtc_aec: invalid ref_channels %d (max %d)",
			 cd->ref_channels, WEBRTC_AEC_CHANNELS_MAX);
		return -EINVAL;
	}
	/* Optional Kconfig downmix reduces multi-channel far-end convolution load to mono. */
	cd->effective_ref_ch = (cd->downmix_ref && cd->ref_channels > 1) ? 1 : cd->ref_channels;
	cd->rate = mic_rate;

	/* Backends operate at 16 kHz or 8 kHz natively.
	 * When the pipeline operates at 32 kHz or 48 kHz, downsample to 16 kHz
	 * before AEC processing and upsample afterward.
	 */
	if (cd->rate == 48000) {
		cd->proc_rate = 16000;
		cd->resamp_mode = WEBRTC_AEC_RESAMP_48_TO_16;
		cd->frame_samples = WEBRTC_AEC_FRAME_SAMPLES_48K;
	} else if (cd->rate == 32000) {
		cd->proc_rate = 16000;
		cd->resamp_mode = WEBRTC_AEC_RESAMP_32_TO_16;
		cd->frame_samples = WEBRTC_AEC_FRAME_SAMPLES_32K;
	} else if (cd->rate == 16000 || cd->rate == 8000) {
		cd->proc_rate = cd->rate;
		cd->resamp_mode = WEBRTC_AEC_RESAMP_NONE;
		cd->frame_samples = (cd->proc_rate * 10) / 1000;
	} else {
		LOG_ERR_COMP(dev, "webrtc_aec: unsupported pipeline rate %d (must be 48000, 32000, 16000, or 8000)",
			 cd->rate);
		return -EINVAL;
	}

	out_fmt = sink_get_frm_fmt(sinks[0]);
	if ((mic_fmt != SOF_IPC_FRAME_S16_LE && mic_fmt != SOF_IPC_FRAME_S32_LE) ||
	    (ref_fmt != SOF_IPC_FRAME_S16_LE && ref_fmt != SOF_IPC_FRAME_S32_LE) ||
	    (out_fmt != SOF_IPC_FRAME_S16_LE && out_fmt != SOF_IPC_FRAME_S32_LE)) {
		LOG_ERR_COMP(dev, "webrtc_aec: unsupported format mic=%d ref=%d out=%d",
			 mic_fmt, ref_fmt, out_fmt);
		return -EINVAL;
	}

	cd->mic_is_s32 = (mic_fmt == SOF_IPC_FRAME_S32_LE);
	cd->ref_is_s32 = (ref_fmt == SOF_IPC_FRAME_S32_LE);
	cd->out_is_s32 = (out_fmt == SOF_IPC_FRAME_S32_LE);
	cd->mic_frame_bytes = source_get_frame_bytes(sources[cd->mic_src]);
	cd->ref_frame_bytes = cd->ref_src >= 0 ?
		source_get_frame_bytes(sources[cd->ref_src]) : cd->mic_frame_bytes;
	cd->out_frame_bytes = sink_get_frame_bytes(sinks[0]);

	if (cd->frame_samples > WEBRTC_AEC_FRAME_SAMPLES_MAX) {
		LOG_ERR_COMP(dev, "webrtc_aec: frame_samples %d exceeds max %d",
			 cd->frame_samples, WEBRTC_AEC_FRAME_SAMPLES_MAX);
		return -EINVAL;
	}

	LOG_INF_COMP(dev, "webrtc_aec: mic_src=%d ref_src=%d rate=%d/%d mic_ch=%d (eff_mic=%d) ref_ch=%d (eff_ref=%d) frame=%d %s/%s->%s resamp=%d",
		  cd->mic_src, cd->ref_src, cd->rate, cd->proc_rate,
		  cd->mic_in_channels, cd->mic_channels, cd->ref_channels, cd->effective_ref_ch,
		  cd->frame_samples, cd->mic_is_s32 ? "S32" : "S16",
		  cd->ref_is_s32 ? "S32" : "S16", cd->out_is_s32 ? "S32" : "S16",
		  cd->resamp_mode);

	cd->backend = webrtc_aec_select_backend(cd);
	cd->delay_ms = webrtc_aec_config_delay(&cd->config, cd->backend->id);
	LOG_INF_COMP(dev, "webrtc_aec: backend '%s' for %d reference channels",
		  cd->backend->name, cd->effective_ref_ch);

	ret = webrtc_aec_bufs_alloc(mod, webrtc_aec_period_frames(sources[cd->mic_src], sinks[0],
							      cd->mic_frame_bytes,
							      cd->out_frame_bytes));
	if (ret) {
		cd->backend = NULL;
		return ret;
	}

	webrtc_aec_reset_resamplers(cd);

	prev = webrtc_aec_mem_enter(&cd->mem);
	cd->mem.alloc_bytes = 0;
	ret = cd->backend->init ? cd->backend->init(mod) : 0;
	if (ret) {
		LOG_ERR_COMP(dev, "webrtc_aec: backend init failed %d", ret);
		goto err;
	}

	if (cd->backend->configure) {
		ret = cd->backend->configure(mod, cd->proc_rate,
					     cd->config.aecm_filter_len_ms,
					     cd->config.suppression,
					     cd->mic_channels, cd->effective_ref_ch);
		if (ret) {
			LOG_ERR_COMP(dev, "webrtc_aec: backend configure failed %d", ret);
			goto err;
		}
	}

	if (cd->backend->set_delay)
		cd->backend->set_delay(mod, cd->delay_ms);

	webrtc_aec_mem_exit(prev);
	LOG_INF_COMP(dev, "webrtc_aec: backend allocated %zu bytes", cd->mem.alloc_bytes);

	/*
	 * Prime output FIFO with one zeroed 10 ms frame so asymmetric sub-10 ms
	 * pipeline periods can drain symmetrically on the first scheduling cycles.
	 * The buffers are zeroed by the allocation.
	 */
	cd->buffered_in_frames = 0;
	cd->buffered_out_frames = cd->frame_samples;
	cd->last_ref_ok = true;
	cd->ref_mismatch_warned = false;
	cd->configured = true;
	return 0;

err:
	webrtc_aec_mem_exit(prev);
	webrtc_aec_release(mod);
	return ret;
}

static int webrtc_aec_ref_surplus(struct sof_source *mic, struct sof_source *ref,
				  int *ref_min_out)
{
	int fmic, fref, ref_min;
	size_t ref_fb;

	if (!ref) {
		if (ref_min_out)
			*ref_min_out = 0;
		return 0;
	}

	fmic = mic ? (int)source_get_data_frames_available(mic) : 0;
	fref = (int)source_get_data_frames_available(ref);
	ref_fb = source_get_frame_bytes(ref);
	ref_min = ref_fb ? (int)(source_get_min_available(ref) / ref_fb) : 0;

	if (ref_min_out)
		*ref_min_out = ref_min;

	/*
	 * Preserve reference frames matching queued mic backlog (and at least
	 * one ref period so freshly starting capture remains aligned); only
	 * frames beyond MAX(fmic, ref_min) are true surplus.
	 */
	return fref - MAX(fmic, ref_min);
}

static void webrtc_aec_downmix_ref_s16(int16_t *const *dst,
				     int ref_channels, int nsamp)
{
	int i, c;

	if (ref_channels <= 1)
		return;

	for (i = 0; i < nsamp; i++) {
		int32_t acc = 0;

		for (c = 0; c < ref_channels; c++)
			acc += dst[c][i];
		dst[0][i] = (int16_t)(acc / ref_channels);
	}
}

static void webrtc_aec_run_block(struct processing_module *mod,
				 struct webrtc_aec_comp_data *cd, int fs)
{
	int c, ret;

	if (!cd->enabled) {
		/* Bypassed: pass mic straight through */
		for (c = 0; c < cd->mic_channels; c++) {
			memcpy(&cd->out_fifo[c][cd->buffered_out_frames],
			       cd->mic_buf[c], (size_t)fs * sizeof(int16_t));
		}
		return;
	}

	if (cd->downmix_ref && cd->ref_channels > 1)
		webrtc_aec_downmix_ref_s16(cd->ref_buf, cd->ref_channels, fs);

	if (cd->resamp_mode != WEBRTC_AEC_RESAMP_NONE) {
		const int16_t *mic_ptrs[WEBRTC_AEC_CHANNELS_MAX];
		const int16_t *ref_ptrs[WEBRTC_AEC_CHANNELS_MAX];
		int16_t *out_ptrs[WEBRTC_AEC_CHANNELS_MAX];

		/* Downsample 48 kHz or 32 kHz mic and ref into 16 kHz 10 ms scratch buffers. */
		for (c = 0; c < cd->mic_channels; c++) {
			if (cd->resamp_mode == WEBRTC_AEC_RESAMP_48_TO_16)
				WebRtcSpl_Resample48khzTo16khz(cd->mic_buf[c], cd->mic16[c],
							      (void *)&cd->mic_down[c].s48,
							      cd->resamp_tmpmem);
			else
				WebRtcSpl_DownsampleBy2(cd->mic_buf[c], WEBRTC_AEC_FRAME_SAMPLES_32K,
							cd->mic16[c], cd->mic_down[c].s32);
			mic_ptrs[c] = cd->mic16[c];
			out_ptrs[c] = cd->out16[c];
		}

		for (c = 0; c < cd->effective_ref_ch; c++) {
			if (cd->resamp_mode == WEBRTC_AEC_RESAMP_48_TO_16)
				WebRtcSpl_Resample48khzTo16khz(cd->ref_buf[c], cd->ref16[c],
							      (void *)&cd->ref_down[c].s48,
							      cd->resamp_tmpmem);
			else
				WebRtcSpl_DownsampleBy2(cd->ref_buf[c], WEBRTC_AEC_FRAME_SAMPLES_32K,
							cd->ref16[c], cd->ref_down[c].s32);
			ref_ptrs[c] = cd->ref16[c];
		}

		/*
		 * Prefer joint multi-channel process_frame() (AEC3 / Float MIMO) so all R x C
		 * spatial correlations stay intact; fall back to per-channel AECm otherwise.
		 */
		if (cd->backend->process_frame) {
			ret = cd->backend->process_frame(mod, mic_ptrs, ref_ptrs, out_ptrs,
							 WEBRTC_AEC_FRAME_SAMPLES_16K,
							 cd->mic_channels, cd->effective_ref_ch);
			if (ret) {
				for (c = 0; c < cd->mic_channels; c++)
					memcpy(cd->out16[c], cd->mic16[c],
					       WEBRTC_AEC_FRAME_SAMPLES_16K * sizeof(int16_t));
			}
		} else {
			/* Per-channel backends cannot map R != C directly, so average ref to mono. */
			if (cd->effective_ref_ch > 1 && cd->effective_ref_ch != cd->mic_channels) {
				int i;

				for (i = 0; i < WEBRTC_AEC_FRAME_SAMPLES_16K; i++) {
					int32_t acc = 0;

					for (c = 0; c < cd->effective_ref_ch; c++)
						acc += cd->ref16[c][i];
					cd->ref16[0][i] = (int16_t)(acc / cd->effective_ref_ch);
				}
			}

			for (c = 0; c < cd->mic_channels; c++) {
				const int16_t *ref_ch = (cd->effective_ref_ch == cd->mic_channels) ?
					cd->ref16[c] : cd->ref16[0];

				ret = cd->backend->process_ch(mod, cd->mic16[c], ref_ch,
							      cd->out16[c],
							      WEBRTC_AEC_FRAME_SAMPLES_16K, c);
				if (ret)
					memcpy(cd->out16[c], cd->mic16[c],
					       WEBRTC_AEC_FRAME_SAMPLES_16K * sizeof(int16_t));
			}
		}

		/* Upsample processed 16 kHz frames back to pipeline rate inside out_fifo. */
		for (c = 0; c < cd->mic_channels; c++) {
			if (cd->resamp_mode == WEBRTC_AEC_RESAMP_48_TO_16)
				WebRtcSpl_Resample16khzTo48khz(cd->out16[c],
							      &cd->out_fifo[c][cd->buffered_out_frames],
							      (void *)&cd->out_up[c].s48,
							      cd->resamp_tmpmem);
			else
				WebRtcSpl_UpsampleBy2(cd->out16[c], WEBRTC_AEC_FRAME_SAMPLES_16K,
						      &cd->out_fifo[c][cd->buffered_out_frames],
						      cd->out_up[c].s32);
		}
		return;
	}

	/* Native 16 kHz or 8 kHz: feed backend directly without resampling overhead. */
	if (cd->backend->process_frame) {
		const int16_t *mic_ptrs[WEBRTC_AEC_CHANNELS_MAX];
		const int16_t *ref_ptrs[WEBRTC_AEC_CHANNELS_MAX];
		int16_t *out_ptrs[WEBRTC_AEC_CHANNELS_MAX];

		for (c = 0; c < cd->mic_channels; c++) {
			mic_ptrs[c] = cd->mic_buf[c];
			out_ptrs[c] = &cd->out_fifo[c][cd->buffered_out_frames];
		}
		for (c = 0; c < cd->effective_ref_ch; c++)
			ref_ptrs[c] = cd->ref_buf[c];

		ret = cd->backend->process_frame(mod, mic_ptrs, ref_ptrs, out_ptrs,
						 fs, cd->mic_channels, cd->effective_ref_ch);
		if (ret) {
			for (c = 0; c < cd->mic_channels; c++) {
				memcpy(&cd->out_fifo[c][cd->buffered_out_frames],
				       cd->mic_buf[c], (size_t)fs * sizeof(int16_t));
			}
		}
	} else {
		if (cd->effective_ref_ch > 1 && cd->effective_ref_ch != cd->mic_channels)
			webrtc_aec_downmix_ref_s16(cd->ref_buf, cd->effective_ref_ch, fs);

		for (c = 0; c < cd->mic_channels; c++) {
			const int16_t *ref_ch = (cd->effective_ref_ch == cd->mic_channels) ?
				cd->ref_buf[c] : cd->ref_buf[0];

			ret = cd->backend->process_ch(mod, cd->mic_buf[c], ref_ch,
						      &cd->out_fifo[c][cd->buffered_out_frames],
						      fs, c);
			if (ret) {
				memcpy(&cd->out_fifo[c][cd->buffered_out_frames],
				       cd->mic_buf[c], (size_t)fs * sizeof(int16_t));
			}
		}
	}
}

static int webrtc_aec_process(struct processing_module *mod,
			      struct sof_source **sources, int num_of_sources,
			      struct sof_sink **sinks, int num_of_sinks)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct sof_source *mic;
	struct sof_source *ref;
	struct sof_sink   *out;
	int mic_idx, ref_idx;
	int fmic, fref, n, drain, c, ref_min, surplus;
	bool ref_s32;

	if (!cd->configured || num_of_sources < 1 || num_of_sinks < 1)
		return 0;

	webrtc_aec_resolve_sources(sources, num_of_sources, &mic_idx, &ref_idx);
	cd->mic_src = mic_idx;
	cd->ref_src = ref_idx;

	mic = sources[mic_idx];
	ref = ref_idx >= 0 ? sources[ref_idx] : NULL;
	out = sinks[0];
	fmic = (int)source_get_data_frames_available(mic);
	fref = ref ? (int)source_get_data_frames_available(ref) : 0;

	/* Cap copy size to mic availability, input FIFO capacity, and free sink frames. */
	n = MIN(fmic, cd->fifo_frames - cd->buffered_in_frames);
	n = MIN(n, (int)sink_get_free_frames(out));
	if (n <= 0) {
		/* Drain surplus reference data even when mic/sink stalls so render never blocks. */
		surplus = webrtc_aec_ref_surplus(mic, ref, &ref_min);
		if (surplus > 0 && surplus >= ref_min)
			src_drop_frames(ref, surplus);
		return 0;
	}

	/* Convert mic input to per-channel S16, or to mono S16 for a mono output */
	if (cd->downmix_mic)
		src_to_s16_avg(mic, n, cd->mic_buf, cd->buffered_in_frames, cd->mic_in_channels,
			       cd->mic_is_s32);
	else
		src_to_s16(mic, n, cd->mic_buf, cd->buffered_in_frames, cd->mic_channels,
			   cd->mic_is_s32);

	/*
	 * Validate dynamically attached reference source format/channels and trim
	 * only genuine surplus beyond queued mic frames so alignment stays intact.
	 */
	if (ref) {
		int ref_ch = source_get_channels(ref);
		int ref_fmt = source_get_frm_fmt(ref);

		if (ref_ch != cd->ref_channels ||
		    (ref_fmt != SOF_IPC_FRAME_S16_LE && ref_fmt != SOF_IPC_FRAME_S32_LE)) {
			if (!cd->ref_mismatch_warned) {
				LOG_WRN_COMP(mod->dev,
					  "webrtc_aec: ref mismatch ch=%d (exp %d) fmt=%d, dropping",
					  ref_ch, cd->ref_channels, ref_fmt);
				cd->ref_mismatch_warned = true;
			}
			src_drop_frames(ref, fref);
			fref = 0;
			ref_s32 = cd->ref_is_s32;
		} else {
			ref_s32 = (ref_fmt == SOF_IPC_FRAME_S32_LE);
		}
	} else {
		ref_s32 = cd->ref_is_s32;
	}

	/* Keep reference aligned with mic cadence and zero-pad if render underruns or is silent. */
	if (fref > fmic && src_drop_frames(ref, fref - fmic) == 0)
		fref = fmic;
	if (fref >= n) {
		src_to_s16(ref, n, cd->ref_buf, cd->buffered_in_frames, cd->ref_channels, ref_s32);
	} else if (fref > 0) {
		src_to_s16(ref, fref, cd->ref_buf, cd->buffered_in_frames, cd->ref_channels, ref_s32);
		for (c = 0; c < cd->ref_channels; c++)
			memset(&cd->ref_buf[c][cd->buffered_in_frames + fref], 0,
			       (size_t)(n - fref) * sizeof(int16_t));
	} else {
		for (c = 0; c < cd->ref_channels; c++)
			memset(&cd->ref_buf[c][cd->buffered_in_frames], 0,
			       (size_t)n * sizeof(int16_t));
	}

	cd->buffered_in_frames += n;

	/* Process complete 10 ms blocks into out_fifo */
	while (cd->buffered_in_frames >= cd->frame_samples &&
	       cd->buffered_out_frames + cd->frame_samples <= cd->fifo_frames) {
		int fs = cd->frame_samples;

		webrtc_aec_run_block(mod, cd, fs);

		cd->buffered_out_frames += fs;
		cd->buffered_in_frames -= fs;

		if (cd->buffered_in_frames > 0) {
			for (c = 0; c < cd->mic_channels; c++) {
				memmove(cd->mic_buf[c], cd->mic_buf[c] + fs,
					(size_t)cd->buffered_in_frames * sizeof(int16_t));
			}
			for (c = 0; c < cd->ref_channels; c++) {
				memmove(cd->ref_buf[c], cd->ref_buf[c] + fs,
					(size_t)cd->buffered_in_frames * sizeof(int16_t));
			}
		}
	}

	/* Drain exactly n frames from out_fifo to sink to maintain symmetric period I/O */
	drain = MIN(n, cd->buffered_out_frames);
	if (drain > 0) {
		s16_to_sink(out, cd->out_fifo, drain, cd->mic_channels, cd->out_is_s32);
		cd->buffered_out_frames -= drain;
		if (cd->buffered_out_frames > 0) {
			for (c = 0; c < cd->mic_channels; c++)
				memmove(cd->out_fifo[c], cd->out_fifo[c] + drain,
					(size_t)cd->buffered_out_frames * sizeof(int16_t));
		}
	}

	cd->last_ref_ok = (fref > 0);
	return 0;
}

/*
 * The stream stopped, free everything prepare() allocated so an idle
 * instance holds no AEC memory. The next prepare() starts from scratch.
 */
static int webrtc_aec_reset(struct processing_module *mod)
{
	LOG_DBG_COMP(mod->dev, "webrtc_aec: reset");
	webrtc_aec_release(mod);
	return 0;
}

__cold static int webrtc_aec_free(struct processing_module *mod)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();
	LOG_DBG_COMP(mod->dev, "webrtc_aec: free");

	if (cd) {
		webrtc_aec_release(mod);
		mod_free(mod, cd);
	}

	return 0;
}

static int webrtc_aec_apply_ctl(struct processing_module *mod,
				struct webrtc_aec_comp_data *cd,
				uint32_t id, uint32_t value)
{
	struct comp_dev *dev = mod->dev;

	switch (id) {
	case WEBRTC_AEC_CTL_ID_ENABLE:
		cd->enabled = (value != 0);
		LOG_INF_COMP(dev, "webrtc_aec: switch enable = %d", cd->enabled);
		return 0;
	case WEBRTC_AEC_CTL_ID_HIGH_SUPPRESSION: {
		struct webrtc_aec_mem *prev;
		int ret = 0;

		cd->high_suppression = (value != 0);
		LOG_INF_COMP(dev, "webrtc_aec: high suppression = %d", cd->high_suppression);
		if (cd->backend && cd->backend->set_suppression) {
			prev = webrtc_aec_mem_enter(&cd->mem);
			ret = cd->backend->set_suppression(mod, cd->high_suppression);
			webrtc_aec_mem_exit(prev);
		}
		return ret;
	}
	default:
		LOG_ERR_COMP(dev, "webrtc_aec: unknown control id %u", id);
		return -EINVAL;
	}
}

static int webrtc_aec_set_config(struct processing_module *mod, uint32_t param_id,
				 enum module_cfg_fragment_position pos, uint32_t data_offset_size,
				 const uint8_t *fragment, size_t fragment_size, uint8_t *response,
				 size_t response_size)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	if (param_id == WEBRTC_AEC_CONFIG_PARAM_ID) {
		/* The blob is small, it comes in a single fragment */
		if (pos != MODULE_CFG_FRAGMENT_SINGLE) {
			LOG_ERR_COMP(dev, "webrtc_aec: fragmented config is not supported");
			return -EINVAL;
		}

		return webrtc_aec_config_set(mod, fragment, fragment_size);
	}

	if (param_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		const struct sof_ipc4_control_msg_payload *ctl =
			(const struct sof_ipc4_control_msg_payload *)fragment;

		if (pos != MODULE_CFG_FRAGMENT_SINGLE ||
		    fragment_size < sizeof(struct sof_ipc4_control_msg_payload) +
		    sizeof(struct sof_ipc4_ctrl_value_chan)) {
			LOG_ERR_COMP(dev, "webrtc_aec: invalid payload size %zu", fragment_size);
			return -EINVAL;
		}

		if (ctl->num_elems != WEBRTC_AEC_CTL_NUM_ELEMS) {
			LOG_ERR_COMP(dev, "webrtc_aec: invalid num_elems %d", ctl->num_elems);
			return -EINVAL;
		}

		return webrtc_aec_apply_ctl(mod, cd, ctl->id, ctl->chanv[0].value);
	}

	LOG_ERR_COMP(dev, "webrtc_aec: unsupported param_id 0x%x", param_id);
	return -EINVAL;
}

static int webrtc_aec_get_config(struct processing_module *mod, uint32_t config_id,
				 uint32_t *data_offset_size, uint8_t *fragment,
				 size_t fragment_size)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);

	if (config_id == WEBRTC_AEC_CONFIG_PARAM_ID) {
		if (fragment_size < sizeof(cd->config))
			return -EINVAL;

		memcpy_s(fragment, fragment_size, &cd->config, sizeof(cd->config));
		*data_offset_size = sizeof(cd->config);
		return 0;
	}

	if (config_id == SOF_IPC4_SWITCH_CONTROL_PARAM_ID) {
		struct sof_ipc4_control_msg_payload *ctl =
			(struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(struct sof_ipc4_control_msg_payload) +
		    sizeof(struct sof_ipc4_ctrl_value_chan))
			return -EINVAL;

		switch (ctl->id) {
		case WEBRTC_AEC_CTL_ID_ENABLE:
			ctl->chanv[0].value = cd->enabled ? 1 : 0;
			break;
		case WEBRTC_AEC_CTL_ID_HIGH_SUPPRESSION:
			ctl->chanv[0].value = cd->high_suppression ? 1 : 0;
			break;
		default:
			return -EINVAL;
		}

		ctl->num_elems = WEBRTC_AEC_CTL_NUM_ELEMS;
		ctl->chanv[0].channel = 0;
		*data_offset_size = sizeof(struct sof_ipc4_control_msg_payload) +
				    sizeof(struct sof_ipc4_ctrl_value_chan);
		return 0;
	}

	return -EINVAL;
}

static bool webrtc_aec_is_ready_to_process(struct processing_module *mod,
					   struct sof_source **sources,
					   int num_of_sources,
					   struct sof_sink **sinks,
					   int num_of_sinks)
{
	struct webrtc_aec_comp_data *cd = module_get_private_data(mod);
	struct sof_source *mic, *ref;
	struct sof_sink *out;
	int mic_idx, ref_idx;

	if (!cd || !cd->configured || num_of_sources < 1 || num_of_sinks < 1)
		return false;

	webrtc_aec_resolve_sources(sources, num_of_sources, &mic_idx, &ref_idx);
	mic = sources[mic_idx];
	ref = ref_idx >= 0 ? sources[ref_idx] : NULL;
	out = sinks[0];

	if (source_get_data_available(mic) >= source_get_min_available(mic) &&
	    sink_get_free_size(out) >= sink_get_min_free_space(out))
		return true;

	{
		int ref_min;
		int surplus = webrtc_aec_ref_surplus(mic, ref, &ref_min);

		if (ref_min > 0 && surplus >= ref_min)
			return true;
	}

	return false;
}

static const struct module_interface webrtc_aec_interface = {
	.init                = webrtc_aec_init,
	.prepare             = webrtc_aec_prepare,
	.is_ready_to_process = webrtc_aec_is_ready_to_process,
	.process             = webrtc_aec_process,
	.set_configuration   = webrtc_aec_set_config,
	.get_configuration   = webrtc_aec_get_config,
	.reset               = webrtc_aec_reset,
	.free                = webrtc_aec_free,
};

#if CONFIG_COMP_WEBRTC_AEC_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used = {
	.module = {
		.name = "WRTCAEC",
		.uuid = SOF_REG_UUID(webrtc_aec),
		.entry_point = (uint32_t)(&webrtc_aec_interface),
		.instance_max_count = 40,
		.type = {
			.load_type = SOF_MAN_MOD_TYPE_LLEXT,
			.domain_dp = 1,
		},
		.affinity_mask = 2,
	}
};

SOF_LLEXT_BUILDINFO;

#else

DECLARE_MODULE_ADAPTER(webrtc_aec_interface, webrtc_aec_uuid, webrtc_aec_tr);
SOF_MODULE_INIT(webrtc_aec, sys_comp_module_webrtc_aec_interface_init);

#endif
