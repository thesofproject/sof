// SPDX-License-Identifier: BSD-3-Clause
/*
 * Unit tests for the Google Resonance Audio SOF module.
 */

#include <zephyr/ztest.h>

#include <rtos/sof.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/format.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/common.h>
#include <sof/ipc/common.h>
#include <sof/list.h>
#include <ipc/stream.h>
#include <ipc4/base-config.h>
#include <ipc4/header.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "resonance_audio.h"

extern void sys_comp_module_resonance_audio_interface_init(void);

struct res_test_ctx {
	struct comp_dev *dev;
	struct comp_buffer *in_buf;
	struct comp_buffer *out_buf;
	int rate;
	int in_ch;
	uint32_t fmt;
};

struct res_extended_cfg {
	struct ipc4_base_module_cfg base_cfg;
	struct ipc4_base_module_cfg_ext base_cfg_ext;
	struct ipc4_input_pin_format input_pins[1];
	struct ipc4_output_pin_format output_pins[1];
} __packed __aligned(4);

static struct ipc4_audio_format make_ipc4_fmt(uint32_t rate, uint32_t fmt, uint16_t ch)
{
	uint32_t bits = (fmt == SOF_IPC_FRAME_S32_LE) ? IPC4_DEPTH_32BIT : IPC4_DEPTH_16BIT;

	return (struct ipc4_audio_format){
		.sampling_frequency = rate,
		.depth = bits,
		.ch_map = 0x76543210,
		.ch_cfg = (ch == 1) ? IPC4_CHANNEL_CONFIG_MONO :
			  (ch == 2) ? IPC4_CHANNEL_CONFIG_STEREO :
			  (ch == 6) ? IPC4_CHANNEL_CONFIG_5_POINT_1 : IPC4_CHANNEL_CONFIG_QUATRO,
		.interleaving_style = IPC4_CHANNELS_INTERLEAVED,
		.channels_count = ch,
		.valid_bit_depth = bits,
		.s_type = IPC4_TYPE_SIGNED_INTEGER,
	};
}

static struct comp_buffer *create_buf(struct comp_dev *dev, uint32_t queue_id,
				      uint32_t fmt, uint16_t ch, uint32_t rate,
				      uint32_t size_bytes, bool is_source)
{
	struct sof_ipc_buffer desc = {
		.size = size_bytes,
	};
	struct comp_buffer *buf = buffer_new(NULL, &desc, BUFFER_USAGE_NOT_SHARED);

	if (!buf)
		return NULL;

	memset(buf->stream.addr, 0, size_bytes);
	buf->stream.runtime_stream_params.id = queue_id << 16;
	if (is_source) {
		buf->source = calloc(1, sizeof(*buf->source));
		if (!buf->source) {
			buffer_free(buf);
			return NULL;
		}
		if (dev)
			list_item_append(&buf->sink_list, &dev->bsource_list);
		buf->source->state = COMP_STATE_PREPARE;
	} else {
		buf->sink = calloc(1, sizeof(*buf->sink));
		if (!buf->sink) {
			buffer_free(buf);
			return NULL;
		}
		if (dev)
			list_item_append(&buf->source_list, &dev->bsink_list);
		buf->sink->state = COMP_STATE_PREPARE;
	}

	audio_stream_set_frm_fmt(&buf->stream, fmt);
	audio_stream_set_channels(&buf->stream, ch);
	audio_stream_set_rate(&buf->stream, rate);
	return buf;
}

static void destroy_ctx(struct res_test_ctx *ctx)
{
	if (!ctx)
		return;
	if (ctx->in_buf)
		list_item_del(&ctx->in_buf->sink_list);
	if (ctx->out_buf)
		list_item_del(&ctx->out_buf->source_list);
	if (ctx->dev) {
		free(comp_mod(ctx->dev)->stream_params);
		ctx->dev->drv->ops.free(ctx->dev);
	}
	if (ctx->in_buf) {
		free(ctx->in_buf->source);
		buffer_free(ctx->in_buf);
	}
	if (ctx->out_buf) {
		free(ctx->out_buf->sink);
		buffer_free(ctx->out_buf);
	}
	free(ctx);
}

static int set_switch_ctl(struct processing_module *mod, uint16_t id, uint32_t val)
{
	const struct module_interface *ops = mod->dev->drv->adapter_ops;
	struct {
		struct sof_ipc4_control_msg_payload ctl;
		struct sof_ipc4_ctrl_value_chan chan;
	} __packed __aligned(4) msg = {
		.ctl = {
			.id = id,
			.num_elems = RESONANCE_CTL_NUM_ELEMS,
		},
		.chan = { .channel = 0, .value = val },
	};

	return ops->set_configuration(mod, SOF_IPC4_SWITCH_CONTROL_PARAM_ID,
				      MODULE_CFG_FRAGMENT_SINGLE, 0,
				      (const uint8_t *)&msg, sizeof(msg), NULL, 0);
}

static int get_switch_ctl(struct processing_module *mod, uint16_t id, uint32_t *val)
{
	const struct module_interface *ops = mod->dev->drv->adapter_ops;
	struct {
		struct sof_ipc4_control_msg_payload ctl;
		struct sof_ipc4_ctrl_value_chan chan;
	} __packed __aligned(4) msg = {
		.ctl = {
			.id = id,
			.num_elems = RESONANCE_CTL_NUM_ELEMS,
		},
	};
	uint32_t data_offset = 0;
	int ret;

	ret = ops->get_configuration(mod, SOF_IPC4_SWITCH_CONTROL_PARAM_ID,
				     &data_offset, (uint8_t *)&msg, sizeof(msg));
	if (!ret && val)
		*val = msg.chan.value;
	return ret;
}

static int set_pose_ctl(struct processing_module *mod,
			const struct sof_resonance_pose_cfg *cfg)
{
	const struct module_interface *ops = mod->dev->drv->adapter_ops;
	struct {
		struct sof_ipc4_control_msg_payload ctl;
		struct sof_resonance_pose_cfg cfg;
	} __packed __aligned(4) msg;

	memset(&msg, 0, sizeof(msg));
	msg.ctl.id = 0;
	msg.ctl.num_elems = sizeof(*cfg);
	memcpy(&msg.cfg, cfg, sizeof(*cfg));

	return ops->set_configuration(mod, SOF_IPC4_BYTES_CONTROL_PARAM_ID,
				      MODULE_CFG_FRAGMENT_SINGLE, 0,
				      (const uint8_t *)&msg, sizeof(msg), NULL, 0);
}

static struct res_test_ctx *setup_res_ctx_chmap(int rate, int in_ch, uint32_t fmt,
					      uint32_t ch_map, uint32_t buf_frames,
					      int *prep_ret)
{
	const struct sof_uuid uuid = SOF_REG_UUID(resonance_audio);
	const struct comp_driver *driver = comp_driver_find(&uuid, SOF_COMP_MODULE_ADAPTER);
	struct res_test_ctx *ctx = calloc(1, sizeof(*ctx));
	struct processing_module *mod;
	struct sof_source *sources[1];
	struct sof_sink *sinks[1];
	uint32_t samp_sz = (fmt == SOF_IPC_FRAME_S32_LE) ? 4 : 2;
	uint32_t block_frames = 48;
	uint32_t in_blk_bytes = block_frames * (uint32_t)in_ch * samp_sz;
	uint32_t out_blk_bytes = block_frames * RESONANCE_OUT_CHANNELS * samp_sz;
	struct ipc4_audio_format in_fmt = make_ipc4_fmt((uint32_t)rate, fmt, (uint16_t)in_ch);
	struct ipc4_audio_format out_fmt = make_ipc4_fmt((uint32_t)rate, fmt, RESONANCE_OUT_CHANNELS);

	in_fmt.ch_map = ch_map;
	struct res_extended_cfg mod_cfg = {
		.base_cfg = {
			.ibs = in_blk_bytes,
			.obs = out_blk_bytes,
			.audio_fmt = in_fmt,
		},
		.base_cfg_ext = {
			.nb_input_pins = 1,
			.nb_output_pins = 1,
		},
		.input_pins = {
			{ .pin_index = 0, .ibs = in_blk_bytes, .audio_fmt = in_fmt },
		},
		.output_pins = {
			{ .pin_index = 0, .obs = out_blk_bytes, .audio_fmt = out_fmt },
		},
	};
	struct ipc_config_process spec = {
		.size = sizeof(mod_cfg),
		.data = (const uint8_t *)&mod_cfg,
	};
	struct comp_ipc_config ipc_cfg = {
		.id = 1,
		.proc_domain = COMP_PROCESSING_DOMAIN_DP,
		.type = SOF_COMP_MODULE_ADAPTER,
		.ipc_config_size = spec.size,
	};
	int ret;

	zassert_not_null(driver, "resonance_audio driver not registered");
	zassert_not_null(ctx);
	ctx->rate = rate;
	ctx->in_ch = in_ch;
	ctx->fmt = fmt;

	ctx->dev = driver->ops.create(driver, &ipc_cfg, &spec);
	zassert_not_null(ctx->dev, "Failed to create resonance_audio component");

	ctx->dev->frames = block_frames;
	ctx->dev->period = 1000;
	mod = comp_mod(ctx->dev);
	mod->stream_params = calloc(1, sizeof(*mod->stream_params));
	zassert_not_null(mod->stream_params);

	ctx->in_buf = create_buf(ctx->dev, 0, fmt, in_ch, rate,
				 buf_frames * (uint32_t)in_ch * samp_sz, true);
	ctx->out_buf = create_buf(ctx->dev, 0, fmt, RESONANCE_OUT_CHANNELS, rate,
				  buf_frames * RESONANCE_OUT_CHANNELS * samp_sz, false);
	zassert_not_null(ctx->in_buf);
	zassert_not_null(ctx->out_buf);

	sources[0] = audio_buffer_get_source(&ctx->in_buf->audio_buffer);
	sinks[0] = audio_buffer_get_sink(&ctx->out_buf->audio_buffer);
	source_set_min_available(sources[0], in_blk_bytes);
	sink_set_min_free_space(sinks[0], out_blk_bytes);

	ret = mod->dev->drv->adapter_ops->prepare(mod, sources, 1, sinks, 1);
	if (prep_ret)
		*prep_ret = ret;
	else
		zassert_equal(ret, 0, "prepare() failed: %d", ret);
	return ctx;
}

static struct res_test_ctx *setup_res_ctx(int rate, int in_ch, uint32_t fmt)
{
	return setup_res_ctx_chmap(rate, in_ch, fmt, 0x76543210, 48 * 8, NULL);
}

static void pump_frames_s16(struct res_test_ctx *ctx, const int16_t *in_pcm,
			    int16_t *out_pcm, int num_frames)
{
	struct processing_module *mod = comp_mod(ctx->dev);
	struct sof_source *sources[1] = { audio_buffer_get_source(&ctx->in_buf->audio_buffer) };
	struct sof_sink *sinks[1] = { audio_buffer_get_sink(&ctx->out_buf->audio_buffer) };
	size_t in_bytes = (size_t)num_frames * ctx->in_ch * sizeof(int16_t);
	size_t out_bytes = (size_t)num_frames * RESONANCE_OUT_CHANNELS * sizeof(int16_t);
	struct audio_stream *in_s = &ctx->in_buf->stream;
	struct audio_stream *out_s = &ctx->out_buf->stream;
	uint8_t *wptr;
	uint8_t *rptr;
	size_t avail_sz;
	int ret;

	wptr = audio_stream_get_wptr(in_s);
	memcpy(wptr, in_pcm, in_bytes);
	audio_stream_produce(in_s, in_bytes);

	zassert_true(mod->dev->drv->adapter_ops->is_ready_to_process(mod, sources, 1, sinks, 1));
	ret = mod->dev->drv->adapter_ops->process(mod, sources, 1, sinks, 1);
	zassert_equal(ret, 0, "process() failed: %d", ret);

	avail_sz = audio_stream_get_avail_bytes(out_s);
	zassert_equal(avail_sz, out_bytes, "expected %zu out bytes got %zu", out_bytes, avail_sz);
	rptr = audio_stream_get_rptr(out_s);
	memcpy(out_pcm, rptr, out_bytes);
	audio_stream_consume(out_s, out_bytes);
}

static void pump_frames_s32(struct res_test_ctx *ctx, const int32_t *in_pcm,
			    int32_t *out_pcm, int num_frames)
{
	struct processing_module *mod = comp_mod(ctx->dev);
	struct sof_source *sources[1] = { audio_buffer_get_source(&ctx->in_buf->audio_buffer) };
	struct sof_sink *sinks[1] = { audio_buffer_get_sink(&ctx->out_buf->audio_buffer) };
	size_t in_bytes = (size_t)num_frames * ctx->in_ch * sizeof(int32_t);
	size_t out_bytes = (size_t)num_frames * RESONANCE_OUT_CHANNELS * sizeof(int32_t);
	struct audio_stream *in_s = &ctx->in_buf->stream;
	struct audio_stream *out_s = &ctx->out_buf->stream;
	uint8_t *wptr;
	uint8_t *rptr;
	int ret;

	wptr = audio_stream_get_wptr(in_s);
	memcpy(wptr, in_pcm, in_bytes);
	audio_stream_produce(in_s, in_bytes);

	ret = mod->dev->drv->adapter_ops->process(mod, sources, 1, sinks, 1);
	zassert_equal(ret, 0, "process() failed: %d", ret);

	zassert_equal(audio_stream_get_avail_bytes(out_s), out_bytes);
	rptr = audio_stream_get_rptr(out_s);
	memcpy(out_pcm, rptr, out_bytes);
	audio_stream_consume(out_s, out_bytes);
}

ZTEST(resonance_audio_suite, test_stereo_binaural_asymmetry_s16)
{
	struct res_test_ctx *ctx = setup_res_ctx(48000, 2, SOF_IPC_FRAME_S16_LE);
	int16_t in_blk[48 * 2];
	int16_t out_blk[48 * 2];
	double left_energy = 0.0;
	double right_energy = 0.0;
	int b, f;

	for (b = 0; b < 12; b++) {
		for (f = 0; f < 48; f++) {
			float s = sinf(2.0f * 3.14159265f * 1000.0f *
				       (float)(b * 48 + f) / 48000.0f);
			in_blk[f * 2 + 0] = (int16_t)(s * 16000.0f);
			in_blk[f * 2 + 1] = 0;
		}
		pump_frames_s16(ctx, in_blk, out_blk, 48);
		if (b >= 4) {
			for (f = 0; f < 48; f++) {
				left_energy += (double)out_blk[f * 2 + 0] * out_blk[f * 2 + 0];
				right_energy += (double)out_blk[f * 2 + 1] * out_blk[f * 2 + 1];
			}
		}
	}

	zassert_true(left_energy > 1e6, "Expected non-zero binaural left energy");
	zassert_true(left_energy > right_energy * 1.5,
		     "Left virtual speaker should be louder in left ear (L=%f R=%f)",
		     left_energy, right_energy);

	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_surround_51_s32)
{
	struct res_test_ctx *ctx = setup_res_ctx(48000, 6, SOF_IPC_FRAME_S32_LE);
	int32_t in_blk[48 * 6];
	int32_t out_blk[48 * 2];
	double left_energy = 0.0;
	double right_energy = 0.0;
	int b, f;

	for (b = 0; b < 10; b++) {
		memset(in_blk, 0, sizeof(in_blk));
		for (f = 0; f < 48; f++) {
			float s = sinf(2.0f * 3.14159265f * 800.0f *
				       (float)(b * 48 + f) / 48000.0f);
			/* Drive Right Surround (channel 5 in AAC 5.1 layout: L,R,C,LFE,LS,RS) */
			in_blk[f * 6 + 5] = (int32_t)(s * 1073741824.0f);
		}
		pump_frames_s32(ctx, in_blk, out_blk, 48);
		if (b >= 3) {
			for (f = 0; f < 48; f++) {
				double l = (double)(out_blk[f * 2 + 0] >> 16);
				double r = (double)(out_blk[f * 2 + 1] >> 16);

				left_energy += l * l;
				right_energy += r * r;
			}
		}
	}

	zassert_true(right_energy > left_energy * 1.5,
		     "5.1 RS channel should produce higher right-ear energy (L=%f R=%f)",
		     left_energy, right_energy);

	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_foa_head_rotation_kcontrol)
{
	struct res_test_ctx *ctx = setup_res_ctx(48000, 4, SOF_IPC_FRAME_S16_LE);
	struct processing_module *mod = comp_mod(ctx->dev);
	struct sof_resonance_pose_cfg pose = {
		.magic = RESONANCE_POSE_CFG_MAGIC,
		.version = RESONANCE_POSE_CFG_VERSION,
		.head_pos = { 0.0f, 0.0f, 0.0f },
		/* +90 deg yaw around world +Y axis: listener turns left, front source moves right. */
		.head_quat = { 0.0f, 0.7071068f, 0.0f, 0.7071068f },
		.master_volume = 1.0f,
		.input_mode = 4, /* RESONANCE_MODE_FOA_AMBIX */
		.flags = BIT(2), /* enabled */
	};
	int16_t in_blk[48 * 4];
	int16_t out_blk[48 * 2];
	double left_e = 0.0, right_e = 0.0;
	int b, f;

	zassert_equal(set_pose_ctl(mod, &pose), 0);

	for (b = 0; b < 12; b++) {
		for (f = 0; f < 48; f++) {
			float s = sinf(2.0f * 3.14159265f * 1000.0f *
				       (float)(b * 48 + f) / 48000.0f);
			int16_t v = (int16_t)(s * 12000.0f);
			/* AmbiX ACN: W=0, Y=1, Z=2, X=3 -> front plane wave has W + X */
			in_blk[f * 4 + 0] = v;
			in_blk[f * 4 + 1] = 0;
			in_blk[f * 4 + 2] = 0;
			in_blk[f * 4 + 3] = v;
		}
		pump_frames_s16(ctx, in_blk, out_blk, 48);
		if (b >= 4) {
			for (f = 0; f < 48; f++) {
				left_e += (double)out_blk[f * 2 + 0] * out_blk[f * 2 + 0];
				right_e += (double)out_blk[f * 2 + 1] * out_blk[f * 2 + 1];
			}
		}
	}

	zassert_true(fabs(left_e - right_e) > (left_e + right_e) * 0.2,
		     "90-deg head rotation should break L/R symmetry (L=%f R=%f)",
		     left_e, right_e);

	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_switch_controls_and_bypass)
{
	struct res_test_ctx *ctx = setup_res_ctx(48000, 2, SOF_IPC_FRAME_S16_LE);
	struct processing_module *mod = comp_mod(ctx->dev);
	uint32_t val = 99;
	int16_t in_blk[48 * 2];
	int16_t out_blk[48 * 2];
	int f;

	zassert_equal(set_switch_ctl(mod, RESONANCE_CTL_ID_SPEAKER_MODE, 1), 0);
	zassert_equal(get_switch_ctl(mod, RESONANCE_CTL_ID_SPEAKER_MODE, &val), 0);
	zassert_equal(val, 1U);

	zassert_equal(set_switch_ctl(mod, RESONANCE_CTL_ID_ROOM_ENABLE, 1), 0);
	zassert_equal(get_switch_ctl(mod, RESONANCE_CTL_ID_ROOM_ENABLE, &val), 0);
	zassert_equal(val, 1U);

	zassert_equal(set_switch_ctl(mod, RESONANCE_CTL_ID_ENABLE, 0), 0);
	zassert_equal(get_switch_ctl(mod, RESONANCE_CTL_ID_ENABLE, &val), 0);
	zassert_equal(val, 0U);

	for (f = 0; f < 48; f++) {
		in_blk[f * 2 + 0] = (int16_t)(1000 + f);
		in_blk[f * 2 + 1] = (int16_t)(-1000 - f);
	}
	/* Flush initial 1-block silence lookahead FIFO, then verify clean passthrough. */
	pump_frames_s16(ctx, in_blk, out_blk, 48);
	pump_frames_s16(ctx, in_blk, out_blk, 48);
	zassert_equal(out_blk[0], in_blk[0]);
	zassert_equal(out_blk[1], in_blk[1]);

	zassert_equal(mod->dev->drv->adapter_ops->reset(mod), 0);
	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_dma_metadata_pin1_and_nonblocking)
{
	const struct sof_uuid uuid = SOF_REG_UUID(resonance_audio);
	const struct comp_driver *driver = comp_driver_find(&uuid, SOF_COMP_MODULE_ADAPTER);
	struct res_test_ctx *ctx = calloc(1, sizeof(*ctx));
	struct comp_buffer *meta_buf;
	struct processing_module *mod;
	struct sof_source *sources[2];
	struct sof_sink *sinks[1];
	uint32_t in_blk_bytes = 48 * 4 * sizeof(int16_t);
	uint32_t out_blk_bytes = 48 * 2 * sizeof(int16_t);
	uint32_t meta_blk_bytes = 48 * 2 * sizeof(int32_t);
	struct ipc4_audio_format in_fmt = make_ipc4_fmt(48000, SOF_IPC_FRAME_S16_LE, 4);
	struct ipc4_audio_format meta_fmt = make_ipc4_fmt(48000, SOF_IPC_FRAME_S32_LE, 2);
	struct ipc4_audio_format out_fmt = make_ipc4_fmt(48000, SOF_IPC_FRAME_S16_LE, 2);
	struct {
		struct ipc4_base_module_cfg base_cfg;
		struct ipc4_base_module_cfg_ext base_cfg_ext;
		struct ipc4_input_pin_format input_pins[2];
		struct ipc4_output_pin_format output_pins[1];
	} __packed __aligned(4) mod_cfg = {
		.base_cfg = {
			.ibs = in_blk_bytes,
			.obs = out_blk_bytes,
			.audio_fmt = in_fmt,
		},
		.base_cfg_ext = {
			.nb_input_pins = 2,
			.nb_output_pins = 1,
		},
		.input_pins = {
			{ .pin_index = 0, .ibs = in_blk_bytes, .audio_fmt = in_fmt },
			{ .pin_index = 1, .ibs = meta_blk_bytes, .audio_fmt = meta_fmt },
		},
		.output_pins = {
			{ .pin_index = 0, .obs = out_blk_bytes, .audio_fmt = out_fmt },
		},
	};
	struct ipc_config_process spec = {
		.size = sizeof(mod_cfg),
		.data = (const uint8_t *)&mod_cfg,
	};
	struct comp_ipc_config ipc_cfg = {
		.id = 2,
		.proc_domain = COMP_PROCESSING_DOMAIN_DP,
		.type = SOF_COMP_MODULE_ADAPTER,
		.ipc_config_size = spec.size,
	};
	struct sof_resonance_pose_dma_frame dma_pkt;
	int16_t in_blk[48 * 4];
	int16_t out_blk[48 * 2];
	double left_e = 0.0, right_e = 0.0;
	int b, f, ret;

	zassert_not_null(driver);
	zassert_not_null(ctx);
	ctx->rate = 48000;
	ctx->in_ch = 4;
	ctx->fmt = SOF_IPC_FRAME_S16_LE;

	ctx->dev = driver->ops.create(driver, &ipc_cfg, &spec);
	zassert_not_null(ctx->dev);
	ctx->dev->frames = 48;
	ctx->dev->period = 1000;
	mod = comp_mod(ctx->dev);
	mod->stream_params = calloc(1, sizeof(*mod->stream_params));
	zassert_not_null(mod->stream_params);

	ctx->in_buf = create_buf(ctx->dev, 0, SOF_IPC_FRAME_S16_LE, 4, 48000,
				 in_blk_bytes * 8, true);
	meta_buf = create_buf(ctx->dev, 1, SOF_IPC_FRAME_S32_LE, 2, 48000,
			      meta_blk_bytes * 8, true);
	ctx->out_buf = create_buf(ctx->dev, 0, SOF_IPC_FRAME_S16_LE, 2, 48000,
				  out_blk_bytes * 8, false);
	zassert_not_null(ctx->in_buf);
	zassert_not_null(meta_buf);
	zassert_not_null(ctx->out_buf);

	/* Pass Pin 1 before Pin 0 in sources[] to test IPC4 queue-ID resolution. */
	sources[0] = audio_buffer_get_source(&meta_buf->audio_buffer);
	sources[1] = audio_buffer_get_source(&ctx->in_buf->audio_buffer);
	sinks[0] = audio_buffer_get_sink(&ctx->out_buf->audio_buffer);
	source_set_min_available(sources[0], RESONANCE_DMA_PACKET_BYTES);
	source_set_min_available(sources[1], in_blk_bytes);
	sink_set_min_free_space(sinks[0], out_blk_bytes);

	ret = mod->dev->drv->adapter_ops->prepare(mod, sources, 2, sinks, 1);
	zassert_equal(ret, 0);

	/* Empty Pin 1 metadata must NOT block Pin 0 audio processing. */
	for (f = 0; f < 48 * 4; f++)
		in_blk[f] = 0;
	memcpy(audio_stream_get_wptr(&ctx->in_buf->stream), in_blk, in_blk_bytes);
	audio_stream_produce(&ctx->in_buf->stream, in_blk_bytes);
	zassert_true(mod->dev->drv->adapter_ops->is_ready_to_process(mod, sources, 2, sinks, 1));
	ret = mod->dev->drv->adapter_ops->process(mod, sources, 2, sinks, 1);
	zassert_equal(ret, 0);
	zassert_equal(audio_stream_get_avail_bytes(&ctx->out_buf->stream), out_blk_bytes);
	audio_stream_consume(&ctx->out_buf->stream, out_blk_bytes);

	/* Feed 8-byte zero padding + 128-byte DMA pose frame (+90 deg yaw) into Pin 1. */
	memset(&dma_pkt, 0, sizeof(dma_pkt));
	dma_pkt.cfg.magic = RESONANCE_POSE_CFG_MAGIC;
	dma_pkt.cfg.version = RESONANCE_POSE_CFG_VERSION;
	dma_pkt.cfg.head_quat[1] = 0.7071068f;
	dma_pkt.cfg.head_quat[3] = 0.7071068f;
	dma_pkt.cfg.master_volume = 1.0f;
	dma_pkt.cfg.input_mode = 4;
	dma_pkt.cfg.flags = BIT(2);
	dma_pkt.seq = 1;
	dma_pkt.timestamp_us = 123456;
	dma_pkt.checksum = resonance_pose_dma_checksum(&dma_pkt);

	memset(audio_stream_get_wptr(&meta_buf->stream), 0, 8);
	audio_stream_produce(&meta_buf->stream, 8);
	memcpy(audio_stream_get_wptr(&meta_buf->stream), &dma_pkt, sizeof(dma_pkt));
	audio_stream_produce(&meta_buf->stream, sizeof(dma_pkt));

	for (b = 0; b < 12; b++) {
		for (f = 0; f < 48; f++) {
			float s = sinf(2.0f * 3.14159265f * 1000.0f *
				       (float)(b * 48 + f) / 48000.0f);
			int16_t v = (int16_t)(s * 12000.0f);

			in_blk[f * 4 + 0] = v;
			in_blk[f * 4 + 1] = 0;
			in_blk[f * 4 + 2] = 0;
			in_blk[f * 4 + 3] = v;
		}
		memcpy(audio_stream_get_wptr(&ctx->in_buf->stream), in_blk, in_blk_bytes);
		audio_stream_produce(&ctx->in_buf->stream, in_blk_bytes);
		ret = mod->dev->drv->adapter_ops->process(mod, sources, 2, sinks, 1);
		zassert_equal(ret, 0);
		memcpy(out_blk, audio_stream_get_rptr(&ctx->out_buf->stream), out_blk_bytes);
		audio_stream_consume(&ctx->out_buf->stream, out_blk_bytes);

		if (b >= 4) {
			for (f = 0; f < 48; f++) {
				left_e += (double)out_blk[f * 2 + 0] * out_blk[f * 2 + 0];
				right_e += (double)out_blk[f * 2 + 1] * out_blk[f * 2 + 1];
			}
		}
	}

	zassert_equal(audio_stream_get_avail_bytes(&meta_buf->stream), 0U,
		      "Pin 1 metadata buffer must be completely drained");
	zassert_true(fabs(left_e - right_e) > (left_e + right_e) * 0.2,
		     "DMA +90-deg head rotation should break L/R symmetry (L=%f R=%f)",
		     left_e, right_e);

	list_item_del(&meta_buf->sink_list);
	free(meta_buf->source);
	buffer_free(meta_buf);
	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_pose_input_mode_auto_reset)
{
	struct res_test_ctx *ctx = setup_res_ctx(48000, 2, SOF_IPC_FRAME_S16_LE);
	struct processing_module *mod = comp_mod(ctx->dev);
	struct sof_resonance_pose_cfg cfg = {
		.magic = RESONANCE_POSE_CFG_MAGIC,
		.version = RESONANCE_POSE_CFG_VERSION,
		.head_quat = { 0.0f, 0.0f, 0.0f, 1.0f },
		.master_volume = 1.0f,
		.input_mode = 0, /* explicit MONO */
		.flags = BIT(2),
	};
	int16_t in_blk[48 * 2];
	int16_t out_blk[48 * 2];
	double energy = 0.0;
	int f;

	zassert_equal(set_pose_ctl(mod, &cfg), 0);
	cfg.input_mode = RESONANCE_INPUT_MODE_AUTO;
	zassert_equal(set_pose_ctl(mod, &cfg), 0);
	zassert_equal(mod->dev->drv->adapter_ops->reset(mod), 0);

	for (f = 0; f < 48; f++) {
		in_blk[f * 2 + 0] = 10000;
		in_blk[f * 2 + 1] = -5000;
	}
	pump_frames_s16(ctx, in_blk, out_blk, 48);
	pump_frames_s16(ctx, in_blk, out_blk, 48);
	for (f = 0; f < 48 * 2; f++)
		energy += fabs((double)out_blk[f]);
	zassert_true(energy > 1000.0, "Auto reset to stereo should produce audio");

	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_up_down_mixer_51_chmap_and_invalid_chmap)
{
	/* up_down_mixer 5.1 ch_map: L(0), C(1), R(2), LS(3), RS(4), LFE(7) = 0xFF743210 */
	struct res_test_ctx *ctx = setup_res_ctx_chmap(48000, 6, SOF_IPC_FRAME_S16_LE,
						       0xFF743210, 48 * 8, NULL);
	struct res_test_ctx *bad_ctx;
	int16_t in_blk[48 * 6];
	int16_t out_blk[48 * 2];
	double left_e = 0.0, right_e = 0.0;
	int bad_ret = 0;
	int b, f;

	memset(in_blk, 0, sizeof(in_blk));
	for (b = 0; b < 8; b++) {
		for (f = 0; f < 48; f++) {
			float s = sinf(2.0f * 3.14159265f * 1000.0f *
				       (float)(b * 48 + f) / 48000.0f);
			/* Drive slot 1 (Center in L,C,R,LS,RS,LFE). If unremapped, */
			/* Center would go to Right (30/-30 deg) instead of symmetric Center. */
			in_blk[f * 6 + 1] = (int16_t)(s * 14000.0f);
		}
		pump_frames_s16(ctx, in_blk, out_blk, 48);
		if (b >= 3) {
			for (f = 0; f < 48; f++) {
				left_e += (double)out_blk[f * 2 + 0] * out_blk[f * 2 + 0];
				right_e += (double)out_blk[f * 2 + 1] * out_blk[f * 2 + 1];
			}
		}
	}
	zassert_true(left_e > 1e7 && right_e > 1e7, "Remapped Center must render audio");
	zassert_true(fabs(left_e - right_e) < (left_e + right_e) * 0.05,
		     "Remapped Center must be symmetric (L=%f R=%f)", left_e, right_e);
	destroy_ctx(ctx);

	bad_ctx = setup_res_ctx_chmap(48000, 6, SOF_IPC_FRAME_S16_LE,
				      0xFF000000, 48 * 8, &bad_ret);
	zassert_equal(bad_ret, -EINVAL, "Incomplete 6ch map must be rejected");
	destroy_ctx(bad_ctx);
}

ZTEST(resonance_audio_suite, test_large_batch_512_frames_no_gap)
{
	struct res_test_ctx *ctx = setup_res_ctx_chmap(48000, 2, SOF_IPC_FRAME_S16_LE,
						       0xFFFFFF10, 1024, NULL);
	struct processing_module *mod = comp_mod(ctx->dev);
	struct sof_source *sources[1];
	struct sof_sink *sinks[1];
	int16_t in_blk[512 * 2];
	int16_t out_blk[512 * 2];
	int total_out = 0;
	int zero_run = 0, max_zero_run = 0;
	int f, iter;

	sources[0] = audio_buffer_get_source(&ctx->in_buf->audio_buffer);
	sinks[0] = audio_buffer_get_sink(&ctx->out_buf->audio_buffer);

	for (f = 0; f < 512; f++) {
		float s = sinf(2.0f * 3.14159265f * 1000.0f * (float)f / 48000.0f);
		int16_t v = (int16_t)(s * 12000.0f);

		in_blk[f * 2 + 0] = v;
		in_blk[f * 2 + 1] = v;
	}
	/* Bypass so output exactly reflects lookahead + continuous signal with zero gaps. */
	zassert_equal(set_switch_ctl(mod, RESONANCE_CTL_ID_ENABLE, 0), 0);

	memcpy(audio_stream_get_wptr(&ctx->in_buf->stream), in_blk, sizeof(in_blk));
	audio_stream_produce(&ctx->in_buf->stream, sizeof(in_blk));

	for (iter = 0; iter < 4 && total_out < 512; iter++) {
		uint32_t avail_out;
		int n_got;

		zassert_equal(mod->dev->drv->adapter_ops->process(mod, sources, 1, sinks, 1), 0);
		avail_out = audio_stream_get_avail_bytes(&ctx->out_buf->stream);
		if (avail_out > 0) {
			n_got = (int)(avail_out / (2 * sizeof(int16_t)));
			memcpy(&out_blk[total_out * 2],
			       audio_stream_get_rptr(&ctx->out_buf->stream), avail_out);
			audio_stream_consume(&ctx->out_buf->stream, avail_out);
			total_out += n_got;
		}
	}

	zassert_equal(total_out, 512, "Expected 512 output frames, got %d", total_out);
	/* Skip initial 48-frame lookahead silence, then verify no >= 8-frame zero gap exists. */
	for (f = 48; f < 512; f++) {
		if (out_blk[f * 2] == 0 && out_blk[f * 2 + 1] == 0) {
			zero_run++;
			if (zero_run > max_zero_run)
				max_zero_run = zero_run;
		} else {
			zero_run = 0;
		}
	}
	zassert_true(max_zero_run < 8,
		     "Detected unexpected %d-frame silent gap after 512-frame batch",
		     max_zero_run);
	destroy_ctx(ctx);
}

ZTEST(resonance_audio_suite, test_multi_instance_isolation)
{
	struct res_test_ctx *ctx_a = setup_res_ctx(48000, 4, SOF_IPC_FRAME_S16_LE);
	struct res_test_ctx *ctx_b = setup_res_ctx(48000, 6, SOF_IPC_FRAME_S16_LE);
	int16_t in_a[48 * 4];
	int16_t out_a[48 * 2];
	double energy = 0.0;
	int b, f;

	/* Free instance B while keeping instance A alive and running. */
	destroy_ctx(ctx_b);

	memset(in_a, 0, sizeof(in_a));
	for (b = 0; b < 6; b++) {
		for (f = 0; f < 48; f++) {
			in_a[f * 4 + 0] = (int16_t)(8000.0f *
				sinf(2.0f * 3.14159265f * 1000.0f * (float)(b * 48 + f) / 48000.0f));
		}
		pump_frames_s16(ctx_a, in_a, out_a, 48);
		if (b >= 2) {
			for (f = 0; f < 48 * 2; f++)
				energy += (double)out_a[f] * out_a[f];
		}
	}
	zassert_true(energy > 1e6, "Instance A must remain intact after freeing instance B");
	destroy_ctx(ctx_a);
}

static void *resonance_suite_setup(void)
{
	sys_comp_module_resonance_audio_interface_init();
	return NULL;
}

ZTEST_SUITE(resonance_audio_suite, NULL, resonance_suite_setup, NULL, NULL, NULL);
