// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// WebRTC Noise Suppression module — SOF module_interface core.
//
// Single-input, single-output PCM effect (mic → denoised mic). The module
// converts interleaved S16/S32 → planar float, accumulates a full 10 ms frame,
// runs the backend NS for each channel, and converts float → S16/S32 back to
// the sink. Latency is at most 10 ms (one NS frame period).

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/audio_stream.h>
#include <module/audio/source_api.h>
#include <module/audio/sink_api.h>
#include <sof/math/numbers.h>
#include <rtos/init.h>
#include <rtos/string.h>
#include <errno.h>
#include <stdint.h>
#include <math.h>
#include "webrtc_ns.h"

/* UUID registered in uuid-registry.txt. */
SOF_DEFINE_REG_UUID(webrtc_ns);

LOG_MODULE_REGISTER(webrtc_ns, CONFIG_SOF_LOG_LEVEL);

/* S32 normalisation scale factor (2^31). */
#define WEBRTC_NS_S32_SCALE	2147483648.0f

/* S16 normalisation scale factor (2^15). */
#define WEBRTC_NS_S16_SCALE	32768.0f

/**
 * webrtc_ns_init() - Allocate private data and initialise the backend.
 */
__cold static int webrtc_ns_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct webrtc_ns_comp_data *cd;
	int ret, i;

	assert_can_be_cold();
	comp_info(dev, "webrtc_ns: init");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;
	cd->backend = &webrtc_ns_backend;

	/* Wire up permanent planar buffer pointer arrays. */
	for (i = 0; i < WEBRTC_NS_CHANNELS_MAX; i++) {
		cd->in_ptrs[i]  = cd->in_buf[i];
		cd->out_ptrs[i] = cd->out_fifo[i];
	}

	comp_info(dev, "webrtc_ns: backend '%s'", cd->backend->name);

	webrtc_ns_set_active_mod(mod);

	if (cd->backend->init) {
		ret = cd->backend->init(mod);
		if (ret) {
			comp_err(dev, "webrtc_ns: backend init failed %d", ret);
			mod_free(mod, cd);
			return ret;
		}
	}

	return 0;
}

/*
 * Start the input half full of silence so NS frames complete 5 ms after AEC frames.
 * Prime 5 ms of output silence to keep the 10 ms delay.
 */
static void webrtc_ns_prime(struct webrtc_ns_comp_data *cd)
{
	int c;

	cd->buffered_in_frames = cd->proc_frame_samples / 2;
	cd->buffered_out_frames = cd->proc_frame_samples / 2;
	for (c = 0; c < cd->channels; c++) {
		memset(cd->in_buf[c], 0, sizeof(float) * cd->buffered_in_frames);
		memset(cd->out_fifo[c], 0, sizeof(float) * cd->buffered_out_frames);
	}
}

/**
 * webrtc_ns_prepare() - Configure NS for the negotiated pipeline format.
 */
__cold static int webrtc_ns_prepare(struct processing_module *mod,
				    struct sof_source **sources, int num_of_sources,
				    struct sof_sink **sinks, int num_of_sinks)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int rate, in_fmt, out_fmt, ret;

	assert_can_be_cold();

	if (num_of_sources != 1 || num_of_sinks != 1) {
		comp_err(dev, "webrtc_ns: need exactly 1 source and 1 sink");
		return -EINVAL;
	}

	rate = source_get_rate(sources[0]);
	in_fmt = source_get_frm_fmt(sources[0]);
	out_fmt = sink_get_frm_fmt(sinks[0]);
	cd->channels = source_get_channels(sources[0]);

	if (cd->channels != sink_get_channels(sinks[0]) ||
	    rate != sink_get_rate(sinks[0])) {
		comp_err(dev, "webrtc_ns: source/sink mismatch");
		return -EINVAL;
	}

	if (cd->channels > WEBRTC_NS_CHANNELS_MAX) {
		comp_err(dev, "webrtc_ns: too many channels %d (max %d)",
			 cd->channels, WEBRTC_NS_CHANNELS_MAX);
		return -EINVAL;
	}

	/* NS only accepts 8/16 kHz without filterbank. */
	if (rate != 8000 && rate != 16000) {
		comp_err(dev, "webrtc_ns: unsupported rate %d (only 8000 and 16000 Hz supported)", rate);
		return -EINVAL;
	}

	if ((in_fmt != SOF_IPC_FRAME_S16_LE && in_fmt != SOF_IPC_FRAME_S32_LE) ||
	    (out_fmt != SOF_IPC_FRAME_S16_LE && out_fmt != SOF_IPC_FRAME_S32_LE)) {
		comp_err(dev, "webrtc_ns: unsupported format in=%d out=%d", in_fmt, out_fmt);
		return -EINVAL;
	}

	cd->in_rate = rate;
	cd->proc_rate = rate;
	cd->in_frame_bytes    = source_get_frame_bytes(sources[0]);
	cd->proc_frame_samples = (cd->proc_rate * 10) / 1000; /* 10 ms */
	cd->in_frame_samples   = cd->proc_frame_samples;

	comp_info(dev, "webrtc_ns: in_rate=%d proc_rate=%d ch=%d in_fmt=%d out_fmt=%d proc_frame=%d",
		  cd->in_rate, cd->proc_rate, cd->channels, in_fmt, out_fmt,
		  cd->proc_frame_samples);

	webrtc_ns_set_active_mod(mod);

	if (cd->backend->configure) {
		ret = cd->backend->configure(mod, cd->proc_rate,
					     CONFIG_WEBRTC_NS_LEVEL,
					     cd->channels);
		if (ret) {
			comp_err(dev, "webrtc_ns: backend configure failed %d", ret);
			return ret;
		}
	}

	webrtc_ns_prime(cd);
	cd->configured = true;
	return 0;
}

/**
 * s32_to_float() - Convert interleaved S32 samples to planar float in S16 scale.
 * @cd:       Module private data (channels, proc_frame_samples).
 * @src:      Source pointer (interleaved S32, raw[ch]).
 * @n_frames: Number of frames (each frame has cd->channels samples).
 * @frame0:   Starting offset in the planar float buffer (for accumulation).
 */
static void s32_to_float(struct webrtc_ns_comp_data *cd,
			 const int32_t *src, int n_frames, int frame0)
{
	int i, c;

	for (i = 0; i < n_frames; i++)
		for (c = 0; c < cd->channels; c++)
			cd->in_buf[c][frame0 + i] = (float)(src[i * cd->channels + c] >> 16);
}

/**
 * s16_to_float() - Convert interleaved S16 samples to planar float in S16 scale.
 */
static void s16_to_float(struct webrtc_ns_comp_data *cd,
			 const int16_t *src, int n_frames, int frame0)
{
	int i, c;

	for (i = 0; i < n_frames; i++)
		for (c = 0; c < cd->channels; c++)
			cd->in_buf[c][frame0 + i] = (float)src[i * cd->channels + c];
}

/**
 * float_to_s32() - Write planar float NS output back as interleaved S32.
 */
static void float_to_s32(struct webrtc_ns_comp_data *cd,
			 int32_t *dst, int n_frames, int fifo_offset)
{
	int i, c;

	for (i = 0; i < n_frames; i++) {
		for (c = 0; c < cd->channels; c++) {
			float f = cd->out_fifo[c][fifo_offset + i];

			f = f >  32767.0f ?  32767.0f :
			    f < -32768.0f ? -32768.0f : f;
			dst[i * cd->channels + c] = (int32_t)f << 16;
		}
	}
}

/**
 * float_to_s16() - Write planar float NS output back as interleaved S16.
 */
static void float_to_s16(struct webrtc_ns_comp_data *cd,
			 int16_t *dst, int n_frames, int fifo_offset)
{
	int i, c;

	for (i = 0; i < n_frames; i++) {
		for (c = 0; c < cd->channels; c++) {
			float f = cd->out_fifo[c][fifo_offset + i];

			f = f >  32767.0f ?  32767.0f :
			    f < -32768.0f ? -32768.0f : f;
			dst[i * cd->channels + c] = (int16_t)f;
		}
	}
}

/**
 * webrtc_ns_process() - Run NS on accumulated 10 ms frames with lookahead FIFO.
 */
static int webrtc_ns_process(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct sof_source *src = sources[0];
	struct sof_sink *snk = sinks[0];
	enum sof_ipc_frame in_fmt = source_get_frm_fmt(src);
	enum sof_ipc_frame out_fmt = sink_get_frm_fmt(snk);
	size_t in_sample_bytes = (in_fmt == SOF_IPC_FRAME_S16_LE) ? sizeof(int16_t) : sizeof(int32_t);
	size_t out_sample_bytes = (out_fmt == SOF_IPC_FRAME_S16_LE) ? sizeof(int16_t) : sizeof(int32_t);
	size_t in_frame_bytes = source_get_frame_bytes(src);
	size_t out_frame_bytes = sink_get_frame_bytes(snk);
	int avail = (int)source_get_data_frames_available(src);
	int free  = (int)sink_get_free_frames(snk);
	int n = MIN(avail, free);
	size_t in_nbytes, out_nbytes, src_bytes, snk_bytes;
	struct cir_buf_source source_buf;
	struct cir_buf_sink sink_buf;
	int ret, drain, c;

	if (n <= 0)
		return 0;

	/* Cap to available space in in_buf */
	n = MIN(n, WEBRTC_NS_FIFO_FRAMES - cd->buffered_in_frames);
	if (n <= 0)
		return 0;

	in_nbytes = (size_t)n * in_frame_bytes;
	out_nbytes = (size_t)n * out_frame_bytes;

	ret = source_get_data(src, in_nbytes, &source_buf.ptr, &source_buf.buf_start, &src_bytes);
	if (ret)
		return ret;
	source_buf.buf_end = (const char *)source_buf.buf_start + src_bytes;

	ret = sink_get_buffer(snk, out_nbytes, &sink_buf.ptr, &sink_buf.buf_start, &snk_bytes);
	if (ret) {
		source_release_data(src, 0);
		return ret;
	}
	sink_buf.buf_end = (char *)sink_buf.buf_start + snk_bytes;

	/* Convert input to planar float, accumulating into in_buf[]. */
	{
		size_t remaining = n;
		size_t offset = cd->buffered_in_frames;
		const void *r_ptr = source_buf.ptr;

		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(r_ptr, source_buf.buf_end,
								  in_sample_bytes, cd->channels);
			size_t f = MIN(remaining, fmax);

			if (in_fmt == SOF_IPC_FRAME_S32_LE)
				s32_to_float(cd, r_ptr, f, offset);
			else
				s16_to_float(cd, r_ptr, f, offset);

			remaining -= f;
			offset += f;
			r_ptr = source_cir_buf_wrap((const char *)r_ptr + f * in_frame_bytes,
						    source_buf.buf_start, source_buf.buf_end);
		}
	}

	source_release_data(src, in_nbytes);
	cd->buffered_in_frames += n;

	/*
	 * Process complete NS frames. Each call consumes proc_frame_samples.
	 * Any partial frame remains in in_buf[] for the next cycle.
	 */
	while (cd->buffered_in_frames >= cd->proc_frame_samples &&
	       cd->buffered_out_frames + cd->proc_frame_samples <= WEBRTC_NS_FIFO_FRAMES) {
		int fs = cd->proc_frame_samples;
		const float *in_ptrs[WEBRTC_NS_CHANNELS_MAX];
		float *out_ptrs[WEBRTC_NS_CHANNELS_MAX];

		for (c = 0; c < cd->channels; c++) {
			in_ptrs[c] = cd->in_buf[c];
			out_ptrs[c] = &cd->out_fifo[c][cd->buffered_out_frames];
		}

		ret = cd->backend->process(mod, in_ptrs, out_ptrs, fs);
		if (ret) {
			comp_err(mod->dev, "webrtc_ns: backend process error %d", ret);
			for (c = 0; c < cd->channels; c++)
				memcpy(&cd->out_fifo[c][cd->buffered_out_frames],
				       cd->in_buf[c],
				       (size_t)fs * sizeof(float));
		}

		cd->buffered_out_frames += fs;
		cd->buffered_in_frames -= fs;

		if (cd->buffered_in_frames > 0) {
			for (c = 0; c < cd->channels; c++)
				memmove(cd->in_buf[c], cd->in_buf[c] + fs,
					(size_t)cd->buffered_in_frames * sizeof(float));
		}
	}

	/* Drain n frames from out_fifo to sink */
	drain = MIN(n, cd->buffered_out_frames);
	if (drain > 0) {
		size_t remaining = drain;
		size_t offset = 0;
		void *w_ptr = sink_buf.ptr;

		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(w_ptr, sink_buf.buf_end,
								  out_sample_bytes, cd->channels);
			size_t f = MIN(remaining, fmax);

			if (out_fmt == SOF_IPC_FRAME_S32_LE)
				float_to_s32(cd, w_ptr, f, offset);
			else
				float_to_s16(cd, w_ptr, f, offset);

			remaining -= f;
			offset += f;
			w_ptr = cir_buf_wrap((char *)w_ptr + f * out_frame_bytes,
					     sink_buf.buf_start, sink_buf.buf_end);
		}

		cd->buffered_out_frames -= drain;
		if (cd->buffered_out_frames > 0) {
			for (c = 0; c < cd->channels; c++)
				memmove(cd->out_fifo[c], cd->out_fifo[c] + drain,
					(size_t)cd->buffered_out_frames * sizeof(float));
		}
	}

	/* If buffered_out_frames was somehow less than n, zero remainder */
	if (drain < n) {
		size_t remaining = n - drain;
		void *w_ptr = (char *)sink_buf.ptr + drain * out_frame_bytes;
		w_ptr = cir_buf_wrap(w_ptr, sink_buf.buf_start, sink_buf.buf_end);

		while (remaining) {
			size_t fmax = circ_buf_frames_without_wrap(w_ptr, sink_buf.buf_end,
								  out_sample_bytes, cd->channels);
			size_t f = MIN(remaining, fmax);

			memset(w_ptr, 0, f * out_frame_bytes);
			remaining -= f;
			w_ptr = cir_buf_wrap((char *)w_ptr + f * out_frame_bytes,
					     sink_buf.buf_start, sink_buf.buf_end);
		}
	}

	sink_commit_buffer(snk, out_nbytes);
	return 0;
}

/**
 * webrtc_ns_reset() - Flush accumulator and reset backend state.
 */
static int webrtc_ns_reset(struct processing_module *mod)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);

	comp_dbg(mod->dev, "webrtc_ns: reset");
	webrtc_ns_prime(cd);

	webrtc_ns_set_active_mod(mod);

	if (cd->backend->reset)
		return cd->backend->reset(mod);

	return 0;
}

/**
 * webrtc_ns_free() - Free all resources.
 */
__cold static int webrtc_ns_free(struct processing_module *mod)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();
	comp_dbg(mod->dev, "webrtc_ns: free");

	webrtc_ns_set_active_mod(mod);

	if (cd->backend->free)
		cd->backend->free(mod);

	mod_free(mod, cd);
	return 0;
}

static const struct module_interface webrtc_ns_interface = {
	.init    = webrtc_ns_init,
	.prepare = webrtc_ns_prepare,
	.process = webrtc_ns_process,
	.reset   = webrtc_ns_reset,
	.free    = webrtc_ns_free,
};

#if CONFIG_COMP_WEBRTC_NS_MODULE

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("WRTCNS", &webrtc_ns_interface, 1,
				  SOF_REG_UUID(webrtc_ns), 40);

SOF_LLEXT_BUILDINFO;

#else

DECLARE_TR_CTX(webrtc_ns_tr, SOF_UUID(webrtc_ns_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(webrtc_ns_interface, webrtc_ns_uuid, webrtc_ns_tr);
SOF_MODULE_INIT(webrtc_ns, sys_comp_module_webrtc_ns_interface_init);

#endif
