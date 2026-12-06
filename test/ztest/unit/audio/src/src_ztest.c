// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <zephyr/ztest.h>

#include <rtos/sof.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/ipc/common.h>
#include <ipc/stream.h>
#include <ipc4/base-config.h>
#include "src/src_common.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CHANNELS	2
#define TEST_BUF_SIZE	(8 * 1024)

struct src_fixture {
	struct comp_dev *dev;
	struct processing_module *mod;
	struct comp_buffer *source;
	struct comp_buffer *sink;
	struct sof_source *sources[1];
	struct sof_sink *sinks[1];
};

static struct ipc4_audio_format make_ipc4_format(uint32_t rate, uint32_t channels)
{
	return (struct ipc4_audio_format){
		.sampling_frequency = rate,
		.depth = IPC4_DEPTH_32BIT,
		.ch_map = 0x76543210,
		.ch_cfg = channels == 1 ? IPC4_CHANNEL_CONFIG_MONO : IPC4_CHANNEL_CONFIG_STEREO,
		.interleaving_style = IPC4_CHANNELS_INTERLEAVED,
		.channels_count = channels,
		.valid_bit_depth = IPC4_DEPTH_32BIT,
		.s_type = IPC4_TYPE_SIGNED_INTEGER,
	};
}

static struct comp_buffer *create_test_buffer(struct comp_dev *dev, bool is_source,
					      uint32_t rate, unsigned int channels)
{
	struct sof_ipc_buffer desc = {
		.size = TEST_BUF_SIZE,
	};
	struct comp_buffer *buffer = buffer_new(NULL, &desc, BUFFER_USAGE_NOT_SHARED);

	zassert_not_null(buffer, "Failed to allocate test buffer");
	memset(audio_stream_get_addr(&buffer->stream), 0, TEST_BUF_SIZE);
	audio_stream_set_frm_fmt(&buffer->stream, SOF_IPC_FRAME_S32_LE);
	audio_stream_set_valid_fmt(&buffer->stream, SOF_IPC_FRAME_S32_LE);
	audio_stream_set_rate(&buffer->stream, rate);
	audio_stream_set_channels(&buffer->stream, channels);

	if (is_source) {
		buffer->source = calloc(1, sizeof(*buffer->source));
		zassert_not_null(buffer->source);
		buffer->source->state = COMP_STATE_PREPARE;
		list_item_append(&buffer->sink_list, &dev->bsource_list);
	} else {
		buffer->sink = calloc(1, sizeof(*buffer->sink));
		zassert_not_null(buffer->sink);
		buffer->sink->state = COMP_STATE_PREPARE;
		list_item_append(&buffer->source_list, &dev->bsink_list);
	}

	return buffer;
}

static void free_test_buffer(struct comp_buffer *buffer, bool is_source)
{
	if (!buffer)
		return;

	if (is_source)
		free(buffer->source);
	else
		free(buffer->sink);
	buffer_free(buffer);
}

static void produce_source_frames(struct comp_buffer *source, size_t frames)
{
	size_t bytes = frames * audio_stream_frame_bytes(&source->stream);

	zassert_true(audio_stream_get_free_bytes(&source->stream) >= bytes,
		     "Not enough free space in source buffer");
	comp_update_buffer_produce(source, bytes);
}

static void fill_sink_buffer(struct comp_buffer *sink)
{
	size_t free_bytes = audio_stream_get_free_bytes(&sink->stream);

	if (free_bytes)
		comp_update_buffer_produce(sink, free_bytes);
}

static void drain_sink_buffer(struct comp_buffer *sink)
{
	size_t avail_bytes = audio_stream_get_avail_bytes(&sink->stream);

	if (avail_bytes)
		comp_update_buffer_consume(sink, avail_bytes);
}

static struct src_fixture *create_src_fixture_ex(uint32_t source_rate, uint32_t sink_rate,
						 bool do_prepare)
{
	const struct sof_uuid uuid = SOF_REG_UUID(src4);
	const struct comp_driver *driver = comp_driver_find(&uuid, SOF_COMP_MODULE_ADAPTER);
	struct ipc4_config_src src_cfg = {
		.base = {
			.ibs = (source_rate / 1000) * TEST_CHANNELS * sizeof(int32_t),
			.obs = (sink_rate / 1000) * TEST_CHANNELS * sizeof(int32_t),
			.audio_fmt = make_ipc4_format(source_rate, TEST_CHANNELS),
		},
		.sink_rate = sink_rate,
	};
	struct ipc_config_process spec = {
		.size = sizeof(src_cfg),
		.data = (const uint8_t *)&src_cfg,
	};
	struct comp_ipc_config ipc_cfg = {
		.id = 1,
		.proc_domain = COMP_PROCESSING_DOMAIN_DP,
		.type = SOF_COMP_MODULE_ADAPTER,
		.ipc_config_size = spec.size,
	};
	struct src_fixture *f;
	const struct module_interface *ops;

	zassert_not_null(driver, "SRC driver not registered");
	f = calloc(1, sizeof(*f));
	zassert_not_null(f);

	f->dev = driver->ops.create(driver, &ipc_cfg, &spec);
	zassert_not_null(f->dev, "Failed to create SRC device");
	f->dev->frames = sink_rate / 1000;
	f->dev->period = 1000;
	f->dev->direction = SOF_IPC_STREAM_PLAYBACK;

	f->mod = comp_mod(f->dev);
	zassert_not_null(f->mod);
	f->mod->stream_params = calloc(1, sizeof(*f->mod->stream_params));
	zassert_not_null(f->mod->stream_params);
	f->mod->stream_params->frame_fmt = SOF_IPC_FRAME_S32_LE;
	f->mod->stream_params->rate = source_rate;
	f->mod->stream_params->channels = TEST_CHANNELS;

	f->source = create_test_buffer(f->dev, true, source_rate, TEST_CHANNELS);
	f->sink = create_test_buffer(f->dev, false, sink_rate, TEST_CHANNELS);
	f->sources[0] = audio_buffer_get_source(&f->source->audio_buffer);
	f->sinks[0] = audio_buffer_get_sink(&f->sink->audio_buffer);
	sink_set_min_free_space(f->sinks[0], src_cfg.base.obs);

	ops = f->dev->drv->adapter_ops;
	if (do_prepare)
		zassert_ok(ops->prepare(f->mod, f->sources, 1, f->sinks, 1),
			   "SRC prepare failed for %u -> %u", source_rate, sink_rate);

	return f;
}

static struct src_fixture *create_src_fixture(uint32_t source_rate, uint32_t sink_rate)
{
	return create_src_fixture_ex(source_rate, sink_rate, true);
}

static void destroy_src_fixture(struct src_fixture *f)
{
	if (!f)
		return;

	free_test_buffer(f->source, true);
	free_test_buffer(f->sink, false);
	if (f->dev) {
		free(comp_mod(f->dev)->stream_params);
		f->dev->drv->ops.free(f->dev);
	}
	free(f);
}

static bool fixture_is_ready(struct src_fixture *f)
{
	const struct module_interface *ops = f->dev->drv->adapter_ops;

	return ops->is_ready_to_process(f->mod, f->sources, 1, f->sinks, 1);
}

static int fixture_process(struct src_fixture *f)
{
	const struct module_interface *ops = f->dev->drv->adapter_ops;

	return ops->process(f->mod, f->sources, 1, f->sinks, 1);
}

static void *src_suite_setup(void)
{
	sys_comp_init(sof_get());
	sys_comp_module_src_interface_init();
	return NULL;
}

ZTEST(src_suite, test_single_stage_not_ready_when_source_empty_or_sink_full)
{
	struct src_fixture *f = create_src_fixture(48000, 16000);
	const struct comp_data *cd = module_get_private_data(f->mod);
	size_t blk_in;

	zassert_not_null(cd->src.stage1);
	blk_in = cd->src.stage1->blk_in;
	zassert_true(blk_in > 0);

	/* Empty source with free sink must NOT report ready (prevents DP busy-loop). */
	zassert_false(fixture_is_ready(f));

	/* Fewer than one input block in source must NOT report ready. */
	if (blk_in > 1) {
		produce_source_frames(f->source, blk_in - 1);
		zassert_false(fixture_is_ready(f));
		produce_source_frames(f->source, 1);
	} else {
		produce_source_frames(f->source, blk_in);
	}

	/* Full sink with available source must NOT report ready. */
	fill_sink_buffer(f->sink);
	zassert_false(fixture_is_ready(f));

	/* Once sink has space and source has >= blk_in frames, SRC is ready and makes progress. */
	drain_sink_buffer(f->sink);
	zassert_true(fixture_is_ready(f));
	zassert_ok(fixture_process(f));
	zassert_true(audio_stream_get_avail_bytes(&f->sink->stream) > 0);

	destroy_src_fixture(f);
}

ZTEST(src_suite, test_passthrough_same_rate_readiness)
{
	struct src_fixture *f = create_src_fixture(48000, 48000);

	/* Empty source + free sink -> not ready. */
	zassert_false(fixture_is_ready(f));

	/* Data in source + full sink -> not ready. */
	produce_source_frames(f->source, 48);
	fill_sink_buffer(f->sink);
	zassert_false(fixture_is_ready(f));

	/* Both available -> ready and copies data. */
	drain_sink_buffer(f->sink);
	zassert_true(fixture_is_ready(f));
	zassert_ok(fixture_process(f));
	zassert_true(audio_stream_get_avail_bytes(&f->sink->stream) > 0);

	destroy_src_fixture(f);
}

ZTEST(src_suite, test_two_stage_readiness_and_sbuf_drain)
{
	struct src_fixture *f = create_src_fixture(44100, 48000);
	struct comp_data *cd = module_get_private_data(f->mod);
	const struct src_stage *s1 = cd->src.stage1;
	const struct src_stage *s2 = cd->src.stage2;

	zassert_not_null(s1);
	zassert_not_null(s2);
	zassert_true(s2->filter_length > 1, "Expected two-stage SRC for 44100 -> 48000");

	/* Empty source, empty sbuf, free sink -> not ready. */
	zassert_false(fixture_is_ready(f));

	/* Supply two periods of input with free sink -> ready and produces output. */
	produce_source_frames(f->source, 88);
	zassert_true(fixture_is_ready(f));
	zassert_ok(fixture_process(f));
	zassert_true(audio_stream_get_avail_bytes(&f->sink->stream) > 0);

	/* Populate sbuf via real stage1 processing while sink is full. */
	comp_update_buffer_consume(f->source, audio_stream_get_avail_bytes(&f->source->stream));
	fill_sink_buffer(f->sink);
	produce_source_frames(f->source, 88);
	zassert_true(fixture_is_ready(f));
	zassert_ok(fixture_process(f));
	zassert_true(cd->sbuf_avail >= (size_t)s2->blk_in * cd->param.nch);

	/* Empty source, free sink -> stage2 must still be ready and drain sbuf into sink. */
	comp_update_buffer_consume(f->source, audio_stream_get_avail_bytes(&f->source->stream));
	drain_sink_buffer(f->sink);
	zassert_true(fixture_is_ready(f));
	zassert_ok(fixture_process(f));
	zassert_true(audio_stream_get_avail_bytes(&f->sink->stream) > 0);

	/* Drain any remaining sbuf blocks until SRC is no longer ready. */
	while (fixture_is_ready(f)) {
		drain_sink_buffer(f->sink);
		zassert_ok(fixture_process(f));
	}
	zassert_true(cd->sbuf_avail < (size_t)s2->blk_in * cd->param.nch);

	/* With full sink and full sbuf, neither stage1 nor stage2 can make progress -> not ready. */
	fill_sink_buffer(f->sink);
	produce_source_frames(f->source, s1->blk_in);
	cd->sbuf_avail = cd->param.sbuf_length;
	zassert_false(fixture_is_ready(f));

	destroy_src_fixture(f);
}

ZTEST(src_suite, test_unprepared_and_reset_not_ready)
{
	struct src_fixture *f = create_src_fixture_ex(48000, 16000, false);
	const struct module_interface *ops = f->mod->dev->drv->adapter_ops;

	/* Before prepare(), stages are NULL -> must not report ready even with data & free sink. */
	produce_source_frames(f->source, 48);
	zassert_false(fixture_is_ready(f));

	/* After prepare(), SRC becomes ready. */
	zassert_ok(ops->prepare(f->mod, f->sources, 1, f->sinks, 1));
	zassert_true(fixture_is_ready(f));

	/* After reset(), stages are cleared -> must not report ready again. */
	zassert_ok(ops->reset(f->mod));
	zassert_false(fixture_is_ready(f));

	destroy_src_fixture(f);
}

ZTEST_SUITE(src_suite, NULL, src_suite_setup, NULL, NULL, NULL);
