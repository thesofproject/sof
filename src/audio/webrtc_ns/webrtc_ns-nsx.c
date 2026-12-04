// SPDX-License-Identifier: BSD-3-Clause
//
// WebRTC NS fixed-point (NSx) backend for the webrtc_ns module: the float algorithm in
// integer arithmetic, to avoid soft-float cost on the DSP.
//
// shortcut: frames are converted float <-> int16 around WebRtcNsx_Process() (two soft-float
// ops per sample), upgrade to an int16 path in webrtc_ns.c if it shows in the profile.

#include <sof/audio/module_adapter/module/generic.h>
#include <errno.h>
#include <stdlib.h>
#include "webrtc_ns.h"

#include <noise_suppression_x.h>

LOG_MODULE_DECLARE(webrtc_ns, CONFIG_SOF_LOG_LEVEL);

#if defined(CONFIG_COMP_WEBRTC_AEC) && !defined(CONFIG_COMP_WEBRTC_AEC_STUB)
#include "../webrtc_aec/webrtc_aec.h"

/*
 * The signal processing library files are built once, for the real AEC, and
 * allocate through its shim. While NSx allocates or frees the FFT, make the NS
 * module the owner, otherwise the memory is freed under another module.
 */
static struct processing_module *nsx_alloc_scope(struct processing_module *mod)
{
	struct processing_module *prev = webrtc_aec_get_active_mod();

	webrtc_aec_set_active_mod(mod);
	return prev;
}

static void nsx_alloc_scope_end(struct processing_module *prev)
{
	webrtc_aec_set_active_mod(prev);
}
#else
static struct processing_module *nsx_alloc_scope(struct processing_module *mod)
{
	return NULL;
}

static void nsx_alloc_scope_end(struct processing_module *prev) { }
#endif

struct webrtc_ns_nsx_data {
	NsxHandle *ns[WEBRTC_NS_CHANNELS_MAX];
	int        num_channels;
};

static void webrtc_ns_nsx_release(struct processing_module *mod, struct webrtc_ns_nsx_data *rd)
{
	struct processing_module *prev = nsx_alloc_scope(mod);
	int c;

	for (c = 0; c < rd->num_channels; c++) {
		if (rd->ns[c]) {
			WebRtcNsx_Free(rd->ns[c]);
			rd->ns[c] = NULL;
		}
	}
	rd->num_channels = 0;
	nsx_alloc_scope_end(prev);
}

static int webrtc_ns_nsx_init(struct processing_module *mod)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct webrtc_ns_nsx_data *rd = mod_zalloc(mod, sizeof(*rd));

	if (!rd)
		return -ENOMEM;

	cd->backend_data = rd;
	comp_info(mod->dev, "webrtc_ns: NSx (fixed point) backend initialised");
	return 0;
}

static int webrtc_ns_nsx_configure(struct processing_module *mod,
				   int sample_rate_hz, int level, int num_channels)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct webrtc_ns_nsx_data *rd = cd->backend_data;
	struct processing_module *prev;
	int c, ret;

	if (sample_rate_hz != 8000 && sample_rate_hz != 16000) {
		comp_err(mod->dev, "webrtc_ns: NSx unsupported rate %d", sample_rate_hz);
		return -EINVAL;
	}

	webrtc_ns_nsx_release(mod, rd);

	prev = nsx_alloc_scope(mod);
	for (c = 0; c < num_channels; c++) {
		rd->ns[c] = WebRtcNsx_Create();
		if (!rd->ns[c]) {
			comp_err(mod->dev, "webrtc_ns: WebRtcNsx_Create() failed ch%d", c);
			goto err;
		}
		rd->num_channels = c + 1;

		ret = WebRtcNsx_Init(rd->ns[c], (uint32_t)sample_rate_hz);
		if (ret) {
			comp_err(mod->dev, "webrtc_ns: WebRtcNsx_Init(ch%d) failed %d", c, ret);
			goto err;
		}

		ret = WebRtcNsx_set_policy(rd->ns[c], level);
		if (ret) {
			comp_err(mod->dev, "webrtc_ns: NSx set_policy(%d) failed %d", level, ret);
			goto err;
		}
	}

	nsx_alloc_scope_end(prev);
	comp_info(mod->dev, "webrtc_ns: NSx rate=%d level=%d ch=%d",
		  sample_rate_hz, level, num_channels);
	return 0;

err:
	nsx_alloc_scope_end(prev);
	webrtc_ns_nsx_release(mod, rd);
	return -ENOMEM;
}

static int webrtc_ns_nsx_process(struct processing_module *mod,
				 const float *const *in, float *const *out,
				 int frame_samples)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct webrtc_ns_nsx_data *rd = cd->backend_data;
	int16_t in16[WEBRTC_NS_FRAME_SAMPLES_MAX];
	int16_t out16[WEBRTC_NS_FRAME_SAMPLES_MAX];
	const short *in_ptr[1] = { in16 };
	short *out_ptr[1] = { out16 };
	int c, i;

	for (c = 0; c < rd->num_channels; c++) {
		for (i = 0; i < frame_samples; i++) {
			float f = in[c][i];

			in16[i] = f > 32767.0f ? 32767 : f < -32768.0f ? -32768 : (int16_t)f;
		}

		WebRtcNsx_Process(rd->ns[c], in_ptr, 1, out_ptr);

		for (i = 0; i < frame_samples; i++)
			out[c][i] = (float)out16[i];
	}

	return 0;
}

static int webrtc_ns_nsx_reset(struct processing_module *mod)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct webrtc_ns_nsx_data *rd = cd->backend_data;
	struct processing_module *prev = nsx_alloc_scope(mod);
	int c;

	for (c = 0; c < rd->num_channels; c++)
		if (rd->ns[c] && WebRtcNsx_Init(rd->ns[c], (uint32_t)cd->proc_rate))
			comp_warn(mod->dev, "webrtc_ns: NSx reset ch%d failed", c);

	nsx_alloc_scope_end(prev);
	return 0;
}

static int webrtc_ns_nsx_free(struct processing_module *mod)
{
	struct webrtc_ns_comp_data *cd = module_get_private_data(mod);
	struct webrtc_ns_nsx_data *rd = cd->backend_data;

	if (!rd)
		return 0;

	webrtc_ns_nsx_release(mod, rd);
	mod_free(mod, rd);
	cd->backend_data = NULL;
	return 0;
}

const struct webrtc_ns_backend webrtc_ns_backend = {
	.name      = "webrtc-nsx",
	.init      = webrtc_ns_nsx_init,
	.configure = webrtc_ns_nsx_configure,
	.process   = webrtc_ns_nsx_process,
	.reset     = webrtc_ns_nsx_reset,
	.free      = webrtc_ns_nsx_free,
};
