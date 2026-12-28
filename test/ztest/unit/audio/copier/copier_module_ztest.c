// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Module copier copy tests.
//
// A module copier, a copier without a gateway, copies its input to its
// active outputs and converts the format for each of them. The tests call
// the copy of the copier, copier_module_copy(), and its processed data
// counters, copier_get_processed_data(), from src/audio/copier/copier.c,
// which is included here for its static functions. The buffers are real
// component buffers, used through the sink and source APIs as the module
// adapter does, and the format conversions are the real PCM converters.

#include <zephyr/ztest.h>

#include "../../../../../src/audio/copier/copier.c"

#include <stdint.h>
#include <string.h>

#define TEST_RATE	48000
#define TEST_CHANNELS	2

/* the copier under test, with what copier_module_copy() uses */
struct test_copier {
	struct comp_dev dev;
	struct processing_module mod;
	struct copier_data cd;
};

/* consumer components of the output buffers, only their state is used */
static struct comp_dev active_consumer = { .state = COMP_STATE_ACTIVE };
static struct comp_dev ready_consumer = { .state = COMP_STATE_READY };

static void test_copier_init(struct test_copier *c)
{
	memset(c, 0, sizeof(*c));
	c->mod.dev = &c->dev;
	c->dev.mod = &c->mod;
	module_set_private_data(&c->mod, &c->cd);
}

static void test_ipc4_fmt(struct ipc4_audio_format *fmt, enum sof_ipc_frame frame)
{
	memset(fmt, 0, sizeof(*fmt));
	fmt->sampling_frequency = TEST_RATE;
	fmt->channels_count = TEST_CHANNELS;
	fmt->interleaving_style = IPC4_CHANNELS_INTERLEAVED;
	fmt->s_type = IPC4_TYPE_SIGNED_INTEGER;

	switch (frame) {
	case SOF_IPC_FRAME_S16_LE:
		fmt->depth = IPC4_DEPTH_16BIT;
		fmt->valid_bit_depth = IPC4_DEPTH_16BIT;
		break;
	case SOF_IPC_FRAME_S32_LE:
		fmt->depth = IPC4_DEPTH_32BIT;
		fmt->valid_bit_depth = IPC4_DEPTH_32BIT;
		break;
	default:
		zassert_unreachable("unsupported test format %d", frame);
	}
}

/* set the converter of an output pin, as copier_prepare() and the sink format config do */
static void test_set_converter(struct test_copier *c, int pin, enum sof_ipc_frame in,
			       enum sof_ipc_frame out)
{
	struct ipc4_audio_format in_fmt, out_fmt;

	test_ipc4_fmt(&in_fmt, in);
	test_ipc4_fmt(&out_fmt, out);
	c->cd.converter[pin] = get_converter_func(&in_fmt, &out_fmt, ipc4_gtw_none,
						  ipc4_bidirection, DUMMY_CHMAP);
	zassert_not_null(c->cd.converter[pin], "no converter for %d to %d", in, out);
}

static uint32_t test_sample_bytes(enum sof_ipc_frame frame)
{
	return frame == SOF_IPC_FRAME_S16_LE ? sizeof(int16_t) : sizeof(int32_t);
}

/*
 * A buffer of the given size in frames. For an output buffer, the ID tells
 * the copier output pin: IPC4_SRC_QUEUE_ID() of it, the low 16 bits.
 */
static struct comp_buffer *test_buffer(uint32_t frames, uint32_t id, enum sof_ipc_frame frame,
				       struct comp_dev *consumer)
{
	struct sof_ipc_buffer desc = {
		.size = frames * TEST_CHANNELS * test_sample_bytes(frame),
		.comp.id = id,
	};
	struct sof_ipc_stream_params params = {
		.frame_fmt = frame,
		.rate = TEST_RATE,
		.channels = TEST_CHANNELS,
		.buffer_fmt = SOF_IPC_BUFFER_INTERLEAVED,
	};
	struct comp_buffer *buf = buffer_new(NULL, &desc, BUFFER_USAGE_NOT_SHARED);

	zassert_not_null(buf);
	zassert_ok(buffer_set_params(buf, &params, true));
	buf->sink = consumer;

	return buf;
}

/* move the empty buffer read and write pointers on by that many frames */
static void test_buffer_offset(struct comp_buffer *buf, uint32_t frames)
{
	uint32_t bytes = frames * audio_stream_frame_bytes(&buf->stream);

	audio_stream_produce(&buf->stream, bytes);
	audio_stream_consume(&buf->stream, bytes);
}

/* write S16 samples first, first + 1, ... through the sink API of the buffer */
static void test_write_s16(struct comp_buffer *buf, uint32_t frames, int first)
{
	struct sof_sink *sink = audio_buffer_get_sink(&buf->audio_buffer);
	size_t bytes = frames * TEST_CHANNELS * sizeof(int16_t);
	void *ptr, *start;
	size_t size;
	uint32_t i;

	zassert_ok(sink_get_buffer(sink, bytes, &ptr, &start, &size));
	for (i = 0; i < frames * TEST_CHANNELS; i++) {
		*(int16_t *)ptr = first + i;
		ptr = (int16_t *)ptr + 1;
		if ((char *)ptr >= (char *)start + size)
			ptr = start;
	}
	zassert_ok(sink_commit_buffer(sink, bytes));
}

/*
 * Check that the buffer has exactly that many frames, of the S16 samples
 * first, first + 1, ..., as S16 or as S32, and consume them.
 */
static void test_check_samples(struct comp_buffer *buf, uint32_t frames, int first,
			       enum sof_ipc_frame frame)
{
	struct sof_source *source = audio_buffer_get_source(&buf->audio_buffer);
	size_t sample_bytes = test_sample_bytes(frame);
	size_t bytes = frames * TEST_CHANNELS * sample_bytes;
	const void *ptr, *start;
	size_t size;
	uint32_t i;

	zassert_equal(source_get_data_frames_available(source), frames,
		      "%zu frames in the buffer, %u expected",
		      source_get_data_frames_available(source), frames);
	if (!frames)
		return;

	zassert_ok(source_get_data(source, bytes, &ptr, &start, &size));
	for (i = 0; i < frames * TEST_CHANNELS; i++) {
		int16_t expected = first + i;

		if (frame == SOF_IPC_FRAME_S16_LE)
			zassert_equal(*(const int16_t *)ptr, expected, "sample %u", i);
		else
			zassert_equal(*(const int32_t *)ptr, (int32_t)expected << 16,
				      "sample %u", i);
		ptr = (const char *)ptr + sample_bytes;
		if ((const char *)ptr >= (const char *)start + size)
			ptr = start;
	}
	zassert_ok(source_release_data(source, bytes));
}

static int test_copy(struct test_copier *c, struct comp_buffer *src,
		     struct comp_buffer **sink_bufs, int num_sinks)
{
	struct sof_source *source = audio_buffer_get_source(&src->audio_buffer);
	struct sof_sink *sinks[IPC4_COPIER_MODULE_OUTPUT_PINS_COUNT + 1];
	int i;

	for (i = 0; i < num_sinks; i++)
		sinks[i] = audio_buffer_get_sink(&sink_bufs[i]->audio_buffer);

	return copier_module_copy(&c->mod, &source, 1, sinks, num_sinks);
}

static uint64_t test_processed(struct test_copier *c, bool input)
{
	return copier_get_processed_data(&c->dev, 0, input);
}

#define S16_FRAME_BYTES	(TEST_CHANNELS * sizeof(int16_t))

/* One output: all the input frames are copied, and both counters count them */
ZTEST(copier_module, test_one_sink)
{
	struct test_copier c;
	struct comp_buffer *src, *out[1];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);

	test_write_s16(src, 16, 100);
	zassert_ok(test_copy(&c, src, out, 1));

	test_check_samples(out[0], 16, 100, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 0, 0, SOF_IPC_FRAME_S16_LE);
	zassert_equal(test_processed(&c, true), 16 * S16_FRAME_BYTES);
	zassert_equal(test_processed(&c, false), 16 * S16_FRAME_BYTES);

	buffer_free(src);
	buffer_free(out[0]);
}

/* One output with less free space than the input has: copy what fits */
ZTEST(copier_module, test_one_sink_limited)
{
	struct test_copier c;
	struct comp_buffer *src, *out[1];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(8, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);

	test_write_s16(src, 16, 0);
	zassert_ok(test_copy(&c, src, out, 1));
	test_check_samples(out[0], 8, 0, SOF_IPC_FRAME_S16_LE);

	/* the rest at the next copy, without frames repeated or lost */
	zassert_ok(test_copy(&c, src, out, 1));
	test_check_samples(out[0], 8, 8 * TEST_CHANNELS, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 0, 0, SOF_IPC_FRAME_S16_LE);

	buffer_free(src);
	buffer_free(out[0]);
}

/*
 * Outputs with different free space get the same frames: as many as the
 * output with the least free space takes, and the rest at the next copy.
 */
static void test_sinks_same_frames(bool small_first)
{
	struct test_copier c;
	struct comp_buffer *src, *big, *small, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	test_set_converter(&c, 1, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	big = test_buffer(32, IPC4_COMP_ID(small_first ? 1 : 0, 0), SOF_IPC_FRAME_S16_LE,
			  &active_consumer);
	small = test_buffer(8, IPC4_COMP_ID(small_first ? 0 : 1, 0), SOF_IPC_FRAME_S16_LE,
			    &active_consumer);
	out[0] = small_first ? small : big;
	out[1] = small_first ? big : small;

	test_write_s16(src, 16, 0);
	zassert_ok(test_copy(&c, src, out, 2));

	test_check_samples(big, 8, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(small, 8, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 8, 8 * TEST_CHANNELS, SOF_IPC_FRAME_S16_LE);

	/* test_check_samples() consumed the source, write its frames again */
	test_write_s16(src, 8, 8 * TEST_CHANNELS);
	zassert_ok(test_copy(&c, src, out, 2));

	test_check_samples(big, 8, 8 * TEST_CHANNELS, SOF_IPC_FRAME_S16_LE);
	test_check_samples(small, 8, 8 * TEST_CHANNELS, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 0, 0, SOF_IPC_FRAME_S16_LE);

	buffer_free(src);
	buffer_free(big);
	buffer_free(small);
}

ZTEST(copier_module, test_sinks_same_frames_small_first)
{
	test_sinks_same_frames(true);
}

ZTEST(copier_module, test_sinks_same_frames_small_last)
{
	test_sinks_same_frames(false);
}

/* The input counter counts the frames once, the output counter for every output */
ZTEST(copier_module, test_processed_data)
{
	struct test_copier c;
	struct comp_buffer *src, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	test_set_converter(&c, 1, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);
	out[1] = test_buffer(32, IPC4_COMP_ID(1, 0), SOF_IPC_FRAME_S32_LE, &active_consumer);

	test_write_s16(src, 10, 0);
	zassert_ok(test_copy(&c, src, out, 2));
	test_write_s16(src, 6, 0);
	zassert_ok(test_copy(&c, src, out, 2));

	zassert_equal(test_processed(&c, true), 16 * S16_FRAME_BYTES);
	zassert_equal(test_processed(&c, false),
		      16 * S16_FRAME_BYTES + 16 * TEST_CHANNELS * sizeof(int32_t));

	/* there is one stream, stream 1 has no data */
	zassert_equal(copier_get_processed_data(&c.dev, 1, true), 0);

	buffer_free(src);
	buffer_free(out[0]);
	buffer_free(out[1]);
}

/* An output whose consumer isn't active gets nothing and doesn't limit the others */
ZTEST(copier_module, test_inactive_sink)
{
	struct test_copier c;
	struct comp_buffer *src, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	test_set_converter(&c, 1, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(4, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &ready_consumer);
	out[1] = test_buffer(32, IPC4_COMP_ID(1, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);

	test_write_s16(src, 16, 0);
	zassert_ok(test_copy(&c, src, out, 2));

	test_check_samples(out[0], 0, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(out[1], 16, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 0, 0, SOF_IPC_FRAME_S16_LE);
	zassert_equal(test_processed(&c, false), 16 * S16_FRAME_BYTES);

	buffer_free(src);
	buffer_free(out[0]);
	buffer_free(out[1]);
}

/* Without an active output, nothing is copied or consumed */
ZTEST(copier_module, test_no_active_sink)
{
	struct test_copier c;
	struct comp_buffer *src, *out[1];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &ready_consumer);

	test_write_s16(src, 16, 0);
	zassert_ok(test_copy(&c, src, out, 1));

	test_check_samples(out[0], 0, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 16, 0, SOF_IPC_FRAME_S16_LE);
	zassert_equal(test_processed(&c, true), 0);
	zassert_equal(test_processed(&c, false), 0);

	buffer_free(src);
	buffer_free(out[0]);
}

/*
 * An active output on a pin the copier doesn't have fails the copy before
 * any output gets data or the input is consumed.
 */
ZTEST(copier_module, test_invalid_output_pin)
{
	struct test_copier c;
	struct comp_buffer *src, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);
	out[1] = test_buffer(32, IPC4_COMP_ID(IPC4_COPIER_MODULE_OUTPUT_PINS_COUNT, 0),
			     SOF_IPC_FRAME_S16_LE, &active_consumer);

	test_write_s16(src, 16, 0);
	zassert_equal(test_copy(&c, src, out, 2), -EINVAL);

	test_check_samples(out[0], 0, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(out[1], 0, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(src, 16, 0, SOF_IPC_FRAME_S16_LE);
	zassert_equal(test_processed(&c, true), 0);
	zassert_equal(test_processed(&c, false), 0);

	buffer_free(src);
	buffer_free(out[0]);
	buffer_free(out[1]);
}

/* Each output gets the input in its own format */
ZTEST(copier_module, test_format_conversion)
{
	struct test_copier c;
	struct comp_buffer *src, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	test_set_converter(&c, 1, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);
	out[1] = test_buffer(32, IPC4_COMP_ID(1, 0), SOF_IPC_FRAME_S32_LE, &active_consumer);

	test_write_s16(src, 16, -1000);
	zassert_ok(test_copy(&c, src, out, 2));

	test_check_samples(out[0], 16, -1000, SOF_IPC_FRAME_S16_LE);
	test_check_samples(out[1], 16, -1000, SOF_IPC_FRAME_S32_LE);

	buffer_free(src);
	buffer_free(out[0]);
	buffer_free(out[1]);
}

/* The copy wraps around the ends of the input and output buffers */
ZTEST(copier_module, test_wrap_around)
{
	struct test_copier c;
	struct comp_buffer *src, *out[2];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	test_set_converter(&c, 1, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S32_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);
	out[1] = test_buffer(32, IPC4_COMP_ID(1, 0), SOF_IPC_FRAME_S32_LE, &active_consumer);
	test_buffer_offset(src, 27);
	test_buffer_offset(out[0], 29);
	test_buffer_offset(out[1], 23);

	test_write_s16(src, 20, 0);
	zassert_ok(test_copy(&c, src, out, 2));

	test_check_samples(out[0], 20, 0, SOF_IPC_FRAME_S16_LE);
	test_check_samples(out[1], 20, 0, SOF_IPC_FRAME_S32_LE);
	test_check_samples(src, 0, 0, SOF_IPC_FRAME_S16_LE);

	buffer_free(src);
	buffer_free(out[0]);
	buffer_free(out[1]);
}

/* An empty input copies nothing */
ZTEST(copier_module, test_empty_source)
{
	struct test_copier c;
	struct comp_buffer *src, *out[1];

	test_copier_init(&c);
	test_set_converter(&c, 0, SOF_IPC_FRAME_S16_LE, SOF_IPC_FRAME_S16_LE);
	src = test_buffer(32, 0, SOF_IPC_FRAME_S16_LE, NULL);
	out[0] = test_buffer(32, IPC4_COMP_ID(0, 0), SOF_IPC_FRAME_S16_LE, &active_consumer);

	zassert_ok(test_copy(&c, src, out, 1));

	test_check_samples(out[0], 0, 0, SOF_IPC_FRAME_S16_LE);
	zassert_equal(test_processed(&c, true), 0);
	zassert_equal(test_processed(&c, false), 0);

	buffer_free(src);
	buffer_free(out[0]);
}

ZTEST_SUITE(copier_module, NULL, NULL, NULL, NULL, NULL);
