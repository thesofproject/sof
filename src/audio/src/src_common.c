// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2017 Intel Corporation. All rights reserved.
//
// Author: Seppo Ingalsuo <seppo.ingalsuo@linux.intel.com>
//         Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/common.h>
#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/audio_stream.h>
#include <sof/audio/ipc-config.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/sink_source_utils.h>
#include <sof/lib/fast-get.h>
#include <sof/lib/cold.h>
#include <rtos/panic.h>
#include <sof/ipc/msg.h>
#include <rtos/alloc.h>
#include <rtos/init.h>
#include <sof/lib/uuid.h>
#include <sof/list.h>
#include <sof/math/numbers.h>
#include <rtos/string.h>
#include <sof/ut.h>
#include <sof/trace/trace.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <ipc4/base-config.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>

#include "src_common.h"
#include "src_config.h"

LOG_MODULE_REGISTER(src, CONFIG_SOF_LOG_LEVEL);

/* Calculates buffers to allocate for a SRC mode */
static int src_buffer_lengths(struct comp_dev *dev, struct comp_data *cd, unsigned int nch)
{
	const struct src_stage *stage1;
	const struct src_stage *stage2;
	struct src_param *a;
	int fs_in, fs_out;
	size_t source_frames;
	int r1, n;

	a = &cd->param;
	fs_in = cd->source_rate;
	fs_out = cd->sink_rate;
	source_frames = cd->source_frames;

	if (nch > CONFIG_PLATFORM_MAX_CHANNELS) {
		/* TODO: should be device, not class */
		comp_err(dev, "nch = %u > PLATFORM_MAX_CHANNELS",
			 nch);
		return -EINVAL;
	}

	a->nch = nch;

	stage1 = a->stage1;
	stage2 = a->stage2;

	/* Check from stage1 parameter for a deleted in/out rate combination.*/
	if (stage1->filter_length < 1) {
		comp_err(dev, "Non-supported combination sfs_in = %d, fs_out = %d",
			 fs_in, fs_out);
		return -EINVAL;
	}

	a->fir_s1 = nch * src_fir_delay_length(stage1);
	a->out_s1 = nch * src_out_delay_length(stage1);

	/* Computing of number of blocks to process is done in
	 * copy() per each frame.
	 */
	a->stage1_times = 0;
	a->stage2_times = 0;
	a->blk_in = 0;
	a->blk_out = 0;

	if (stage2->filter_length == 1) {
		a->fir_s2 = 0;
		a->out_s2 = 0;
		a->sbuf_length = 0;
	} else {
		a->fir_s2 = nch * src_fir_delay_length(stage2);
		a->out_s2 = nch * src_out_delay_length(stage2);

		/* Stage 1 is repeated max. amount that just exceeds one
		 * period.
		 */
		r1 = source_frames / stage1->blk_in + 1;

		/* Set sbuf length to allow storing two stage 1 output
		 * periods. This is an empirically found value for no
		 * xruns to happen with SRC in/out buffers. Due to
		 * variable number of blocks to process per each stage
		 * there is no equation known for minimum size.
		 */
		n = 2 * stage1->blk_out * r1;
		a->sbuf_length = nch * (n + (n >> 3));
	}

	a->src_multich = a->fir_s1 + a->fir_s2 + a->out_s1 + a->out_s2;
	a->total = a->sbuf_length + a->src_multich;

	return 0;
}

static int init_stages(const struct src_stage *stage1, const struct src_stage *stage2,
		       struct polyphase_src *src, struct src_param *p,
		       int n, int32_t *delay_lines_start)
{
	/* Clear FIR state */
	src_state_reset(&src->state1);
	src_state_reset(&src->state2);

	src->number_of_stages = n;
	src->stage1 = stage1;
	src->stage2 = stage2;
	if (n == 1 && stage1->blk_out == 0)
		return -EINVAL;

	/* Optimized SRC requires subfilter length multiple of 4 */
	if (stage1->filter_length > 1 && (stage1->subfilter_length & 0x3) > 0)
		return -EINVAL;

	if (stage2->filter_length > 1 && (stage2->subfilter_length & 0x3) > 0)
		return -EINVAL;

	/* Delay line sizes */
	src->state1.fir_delay_size = p->fir_s1;
	src->state1.out_delay_size = p->out_s1;
	src->state1.fir_delay = delay_lines_start;
	src->state1.out_delay =
		src->state1.fir_delay + src->state1.fir_delay_size;
	/* Initialize to last ensures that circular wrap cannot happen
	 * mid-frame. The size is multiple of channels count.
	 */
	src->state1.fir_wp = &src->state1.fir_delay[p->fir_s1 - 1];
	src->state1.out_rp = src->state1.out_delay;
	if (n > 1) {
		src->state2.fir_delay_size = p->fir_s2;
		src->state2.out_delay_size = p->out_s2;
		src->state2.fir_delay =
			src->state1.out_delay + src->state1.out_delay_size;
		src->state2.out_delay =
			src->state2.fir_delay + src->state2.fir_delay_size;
		/* Initialize to last ensures that circular wrap cannot happen
		 * mid-frame. The size is multiple of channels count.
		 */
		src->state2.fir_wp = &src->state2.fir_delay[p->fir_s2 - 1];
		src->state2.out_rp = src->state2.out_delay;
	} else {
		src->state2.fir_delay_size = 0;
		src->state2.out_delay_size = 0;
		src->state2.fir_delay = NULL;
		src->state2.out_delay = NULL;
	}

	/* Check the sizes are less than MAX */
	if (src->state1.fir_delay_size > p->max_fir_delay_size_xnch ||
	    src->state1.out_delay_size > p->max_out_delay_size_xnch ||
	    src->state2.fir_delay_size > p->max_fir_delay_size_xnch ||
	    src->state2.out_delay_size > p->max_out_delay_size_xnch) {
		src->state1.fir_delay = NULL;
		src->state1.out_delay = NULL;
		src->state2.fir_delay = NULL;
		src->state2.out_delay = NULL;
		return -EINVAL;
	}

	return 0;
}

static int src_polyphase_init(struct polyphase_src *src, struct src_param *p,
			      int32_t *delay_lines_start)
{
	const struct src_stage *stage1;
	const struct src_stage *stage2;
	int n_stages;
	int ret;

	if (p->idx_in < 0 || p->idx_out < 0)
		return -EINVAL;

	/* Get setup for 2 stage conversion */
	stage1 = p->stage1;
	stage2 = p->stage2;
	ret = init_stages(stage1, stage2, src, p, 2, delay_lines_start);
	if (ret < 0)
		return -EINVAL;

	/* Get number of stages used for optimize opportunity. 2nd
	 * stage length is one if conversion needs only one stage.
	 * If input and output rate is the same return 0 to
	 * use a simple copy function instead of 1 stage FIR with one
	 * tap.
	 */

	n_stages = (src->stage2->filter_length == 1) ? 1 : 2;
	if (p->in_fs[p->idx_in] == p->out_fs[p->idx_out])
		n_stages = 0;

	/* If filter length for first stage is zero this is a deleted
	 * mode from in/out matrix. Computing of such SRC mode needs
	 * to be prevented.
	 */
	if (src->stage1->filter_length == 0)
		return -EINVAL;

	return n_stages;
}

/* Normal 2 stage SRC */
static int src_2s(struct comp_data *cd,
		  struct sof_source *source, struct sof_sink *sink)
{
	struct src_stage_prm s1;
	struct src_stage_prm s2;
	int s1_blk_in;
	int s1_blk_out;
	int s2_blk_in;
	int s2_blk_out;
	uint32_t n_read = 0, n_written = 0;
	int ret;
	uint8_t const *source_buffer_start;
	uint8_t *sink_buffer_start;
	void *sbuf_end_addr = &cd->delay_lines[cd->param.sbuf_length];
	size_t sbuf_size = cd->param.sbuf_length * sizeof(int32_t);
	/* chan sink == chan src therefore we only need to use one*/
	unsigned int nch = source_get_channels(source);
	int sbuf_free = cd->param.sbuf_length - cd->sbuf_avail;
	size_t avail_b = source_get_data_available(source);
	size_t free_b = sink_get_free_size(sink);
	size_t sz = cd->sample_container_bytes;
	size_t source_frag_size = cd->param.blk_in * source_get_frame_bytes(source);
	size_t sink_frag_size = cd->param.blk_out * sink_get_frame_bytes(sink);

	ret = source_get_data(source, source_frag_size,
			      &s1.x_rptr, (void const **)&source_buffer_start, &s1.x_size);
	if (ret)
		return ret;
	s1.x_end_addr = source_buffer_start + s1.x_size;

	ret = sink_get_buffer(sink, sink_frag_size,
			      &s2.y_wptr, (void **)&sink_buffer_start, &s2.y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}
	s2.y_end_addr = sink_buffer_start + s2.y_size;

	s1.y_end_addr = sbuf_end_addr;
	s1.y_size = sbuf_size;
	s1.state = &cd->src.state1;
	s1.stage = cd->src.stage1;
	s1.y_wptr = cd->sbuf_w_ptr;
	s1.nch = nch;
	s1.shift = cd->data_shift;

	s2.x_end_addr = sbuf_end_addr;
	s2.x_size = sbuf_size;
	s2.state = &cd->src.state2;
	s2.stage = cd->src.stage2;
	s2.x_rptr = cd->sbuf_r_ptr;
	s2.nch = nch;
	s2.shift = cd->data_shift;

	/* Test if 1st stage can be run with default block length to reach
	 * the period length or just under it.
	 */
	s1.times = cd->param.stage1_times;
	s1_blk_out = s1.times * cd->src.stage1->blk_out * nch;

	/* The sbuf may limit how many times s1 can be looped. It's harder
	 * to prepare for in advance so the repeats number is adjusted down
	 * here if need.
	 */
	if (s1_blk_out > sbuf_free) {
		s1.times = sbuf_free / (cd->src.stage1->blk_out * nch);
		s1_blk_out = s1.times * cd->src.stage1->blk_out * nch;
	}

	s1_blk_in = s1.times * cd->src.stage1->blk_in * nch;
	if (avail_b >= s1_blk_in * sz && sbuf_free >= s1_blk_out) {
		cd->polyphase_func(&s1);

		cd->sbuf_w_ptr = s1.y_wptr;
		cd->sbuf_avail += s1_blk_out;
		n_read += s1.times * cd->src.stage1->blk_in;
	}

	s2.times = cd->param.stage2_times;
	s2_blk_in = s2.times * cd->src.stage2->blk_in * nch;
	if (s2_blk_in > cd->sbuf_avail) {
		s2.times = cd->sbuf_avail / (cd->src.stage2->blk_in * nch);
		s2_blk_in = s2.times * cd->src.stage2->blk_in * nch;
	}

	/* Test if second stage can be run with default block length. */
	s2_blk_out = s2.times * cd->src.stage2->blk_out * nch;
	if (cd->sbuf_avail >= s2_blk_in && free_b >= s2_blk_out * sz) {
		cd->polyphase_func(&s2);

		cd->sbuf_r_ptr = s2.x_rptr;
		cd->sbuf_avail -= s2_blk_in;
		n_written += s2.times * cd->src.stage2->blk_out;
	}

	/* commit the processed data */
	source_release_data(source, n_read * source_get_frame_bytes(source));
	sink_commit_buffer(sink, n_written * sink_get_frame_bytes(sink));
	return 0;
}

/* 1 stage SRC for simple conversions */
static int src_1s(struct comp_data *cd, struct sof_source *source,
		  struct sof_sink *sink)
{
	struct src_stage_prm s1;
	int ret;
	uint8_t const *source_buffer_start;
	uint8_t *sink_buffer_start;
	size_t source_frag_size = cd->param.blk_in * source_get_frame_bytes(source);
	size_t sink_frag_size = cd->param.blk_out * sink_get_frame_bytes(sink);

	ret = source_get_data(source, source_frag_size,
			      &s1.x_rptr, (void const **)&source_buffer_start, &s1.x_size);
	if (ret)
		return ret;
	s1.x_end_addr = source_buffer_start + s1.x_size;

	ret = sink_get_buffer(sink, sink_frag_size,
			      &s1.y_wptr, (void **)&sink_buffer_start, &s1.y_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}
	s1.y_end_addr = sink_buffer_start + s1.y_size;

	s1.times = cd->param.stage1_times;
	s1.state = &cd->src.state1;
	s1.stage = cd->src.stage1;
	s1.nch = source_get_channels(source);	/* src channels must == sink channels */
	s1.shift = cd->data_shift;

	cd->polyphase_func(&s1);

	/* commit the processed data */
	source_release_data(source, UINT_MAX);
	sink_commit_buffer(sink, UINT_MAX);

	return 0;
}

/* A fast copy function for same in and out rate */
int src_copy_sxx(struct comp_data *cd, struct sof_source *source,
		 struct sof_sink *sink)
{
	size_t frames = cd->param.blk_in;

	switch (source_get_frm_fmt(source)) {
	case SOF_IPC_FRAME_S16_LE:
	case SOF_IPC_FRAME_S24_4LE:
	case SOF_IPC_FRAME_S32_LE:
#if CONFIG_FORMAT_FLOAT
	case SOF_IPC_FRAME_FLOAT:
#endif
		return source_to_sink_copy(source, sink, true,
					   frames * source_get_frame_bytes(source));
	default:
		break;
	}

	return -ENOTSUP;
}

void src_set_alignment(struct sof_source *source)
{
	const uint32_t byte_align = SOF_FRAME_BYTE_ALIGN;
	const uint32_t frame_align_req = SOF_FRAME_COUNT_ALIGN;

	source_set_alignment_constants(source, byte_align, frame_align_req);
}

static int src_verify_params(struct processing_module *mod)
{
	struct sof_ipc_stream_params *params = mod->stream_params;
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int ret;

	comp_dbg(dev, "entry");

	/* check whether params->rate (received from driver) are equal
	 * to src->source_rate (PLAYBACK) or src->sink_rate (CAPTURE) set during
	 * creating src component in src_new().
	 * src->source/sink_rate = 0 means that source/sink rate can vary.
	 */
	if (dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		ret = src_stream_pcm_sink_rate_check(cd->ipc_config, params);
		if (ret < 0) {
			comp_err(dev, "sink stream rate does not match rate fetched from ipc.");
			return ret;
		}
	} else {
		ret = src_stream_pcm_source_rate_check(cd->ipc_config, params);
		if (ret < 0) {
			comp_err(dev, "source stream rate does not match rate fetched from ipc.");
			return ret;
		}
	}

	/* update downstream (playback) or upstream (capture) buffer parameters
	 */
	ret = comp_verify_params(dev, BUFF_PARAMS_RATE, params);
	if (ret < 0)
		comp_err(dev, "comp_verify_params() failed.");

	return ret;
}

static bool src_get_copy_limits(const struct comp_data *cd,
				struct sof_source *source,
				struct sof_sink *sink,
				struct src_param *sp)
{
	const struct src_stage *s1;
	const struct src_stage *s2;
	size_t frames_src;
	size_t frames_snk;

	/* Get SRC parameters */
	s1 = cd->src.stage1;
	s2 = cd->src.stage2;

	/* Calculate how many blocks can be processed with
	 * available source and free sink frames amount.
	 */
	frames_snk = sink_get_free_frames(sink);
	frames_src = source_get_data_frames_available(source);
	if (!s1 || !s1->blk_in || !s1->blk_out)
		return false;

	if (s2 && s2->filter_length > 1) {
		/* Two polyphase filters case */
		size_t sbuf_avail = cd->sbuf_avail / cd->param.nch;
		size_t sbuf_free = (cd->param.sbuf_length - cd->sbuf_avail) / cd->param.nch;

		if (!s2->blk_in || !s2->blk_out)
			return false;

		frames_snk = MIN(frames_snk, cd->sink_frames + s2->blk_out);
		frames_src = MIN(frames_src, cd->source_frames + s1->blk_in);
		sp->stage1_times = MIN(frames_src / s1->blk_in, sbuf_free / s1->blk_out);
		sp->stage2_times = MIN(frames_snk / s2->blk_out,
				       (sbuf_avail + sp->stage1_times * s1->blk_out) / s2->blk_in);
		sp->blk_in = sp->stage1_times * s1->blk_in;
		sp->blk_out = sp->stage2_times * s2->blk_out;
	} else {
		/* Single polyphase filter case */
		frames_snk = MIN(frames_snk, cd->sink_frames + s1->blk_out);
		sp->stage1_times = frames_snk / s1->blk_out;
		sp->stage1_times = MIN(sp->stage1_times,
				       frames_src / s1->blk_in);
		sp->blk_in = sp->stage1_times * s1->blk_in;
		sp->blk_out = sp->stage1_times * s1->blk_out;
	}

	if (sp->blk_in == 0 && sp->blk_out == 0)
		return false;

	return true;
}

int src_params_general(struct processing_module *mod,
		       struct sof_source *source,
		       struct sof_sink *sink)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	size_t delay_lines_size;
	size_t old_total;
	int32_t *buffer_start;
	int n;
	int err;

	comp_info(dev, "entry");

	err = src_set_params(mod, sink);
	if (err < 0) {
		comp_err(dev, "set params failed.");
		return err;
	}

	err = src_verify_params(mod);
	if (err < 0) {
		comp_err(dev, "pcm params verification failed.");
		return err;
	}

	comp_info(dev, "source_rate = %u, sink_rate = %u",
		  cd->source_rate, cd->sink_rate);
	comp_dbg(dev, "sample_container_bytes = %zu, channels = %u, dev->frames = %u",
		 cd->sample_container_bytes, cd->channels_count, dev->frames);
	if (!cd->sink_rate) {
		comp_err(dev, "zero sink rate");
		return  -EINVAL;
	}

	cd->source_frames = dev->frames * cd->source_rate / cd->sink_rate;
	cd->sink_frames = dev->frames;

	old_total = cd->param.total;

	/* Allocate needed memory for delay lines */
	err = src_buffer_lengths(dev, cd, cd->channels_count);
	if (err < 0) {
		comp_err(dev, "src_buffer_lengths() failed");
		return err;
	}

	/*
	 * delay_lines_size is used to compute buffer_start which needs to
	 * be aligned to 8 bytes as required by some Xtensa
	 * instructions (e.g AE_L32X2F24_XC)
	 */
	if (cd->param.total == 0) {
		comp_err(dev, "configuration failed: total size = 0");

		return  -EINVAL;
	}
	delay_lines_size = ALIGN_UP(sizeof(int32_t) * cd->param.total, 8);

	if (!cd->delay_lines || old_total != cd->param.total) {
		/* free any existing delay lines */
		mod_free(mod, cd->delay_lines);

		/* Align delay lines for SIMD circular buffer accesses */
		cd->delay_lines = mod_alloc_align(mod, delay_lines_size, SOF_FRAME_BYTE_ALIGN);
		if (!cd->delay_lines) {
			comp_err(dev, "failed to alloc cd->delay_lines, delay_lines_size = %zu",
				 delay_lines_size);
			return  -ENOMEM;
		}
	}

	/* Clear all delay lines here */
	memset(cd->delay_lines, 0, delay_lines_size);
	buffer_start = cd->delay_lines + ALIGN_UP(cd->param.sbuf_length, 2);

	/* Initialize SRC for actual sample rate */
	n = src_polyphase_init(&cd->src, &cd->param, buffer_start);

	/* Reset stage buffer */
	cd->sbuf_r_ptr = cd->delay_lines;
	cd->sbuf_w_ptr = cd->delay_lines;
	cd->sbuf_avail = 0;

	switch (n) {
	case 0:
		/* 1:1 fast copy */
		cd->src_func = src_copy_sxx;
		break;
	case 1:
		cd->src_func = src_1s; /* Simpler 1 stage SRC */
		break;
	case 2:
		cd->src_func = src_2s; /* Default 2 stage SRC */
		break;
	default:
		/* This is possibly due to missing coefficients for
		 * requested rates combination.
		 */
		comp_info(dev, "missing coefficients for requested rates combination");
		cd->src_func = src_fallback;
		return  -EINVAL;
	}

	return 0;
}

/* Allocate delay lines and initialize the polyphase SRC filter.
 * Assumes that cd->param rate table pointers (in_fs, out_fs, etc.)
 * and stage pointers (stage1, stage2) are already set up via
 * cd->setup_stages().
 */
int src_allocate_delay_lines(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	size_t delay_lines_size;
	int32_t *buffer_start;
	int n;
	int ret;

	/* For LL modules dev->period is already set from the pipeline.
	 * Compute dev->frames so buffer sizing works.
	 */
	if (!dev->frames)
		component_set_nearest_period_frames(dev, cd->sink_rate);

	if (!cd->sink_rate) {
		comp_err(dev, "zero sink rate");
		return -EINVAL;
	}

	cd->source_frames = dev->frames * cd->source_rate / cd->sink_rate;
	cd->sink_frames = dev->frames;

	/* Allocate needed memory for delay lines */
	ret = src_buffer_lengths(dev, cd, cd->channels_count);
	if (ret < 0) {
		comp_err(dev, "src_buffer_lengths() failed");
		return ret;
	}

	delay_lines_size = ALIGN_UP(sizeof(int32_t) * cd->param.total, 8);
	if (delay_lines_size == 0) {
		comp_err(dev, "delay_lines_size = 0");
		return -EINVAL;
	}

	mod_free(mod, cd->delay_lines);

	cd->delay_lines = mod_alloc(mod, delay_lines_size);
	if (!cd->delay_lines) {
		comp_err(dev, "failed to alloc cd->delay_lines, delay_lines_size = %zu",
			 delay_lines_size);
		return -ENOMEM;
	}

	memset(cd->delay_lines, 0, delay_lines_size);
	buffer_start = cd->delay_lines + ALIGN_UP(cd->param.sbuf_length, 2);

	/* Initialize SRC for actual sample rate */
	n = src_polyphase_init(&cd->src, &cd->param, buffer_start);

	/* Reset stage buffer */
	cd->sbuf_r_ptr = cd->delay_lines;
	cd->sbuf_w_ptr = cd->delay_lines;
	cd->sbuf_avail = 0;

	switch (n) {
	case 0:
		cd->src_func = src_copy_sxx;
		break;
	case 1:
		cd->src_func = src_1s;
		break;
	case 2:
		cd->src_func = src_2s;
		break;
	default:
		comp_info(dev, "missing coefficients for requested rates combination");
		cd->src_func = src_fallback;
		return -EINVAL;
	}

	return 0;
}

int src_param_set(struct comp_dev *dev, struct comp_data *cd)
{
	struct src_param *a = &cd->param;
	int fs_in = cd->source_rate;
	int fs_out = cd->sink_rate;

	a->idx_in = src_find_fs(a->in_fs, a->num_in_fs, fs_in);
	a->idx_out = src_find_fs(a->out_fs, a->num_out_fs, fs_out);

	/* Check that both in and out rates are supported */
	if (a->idx_in < 0 || a->idx_out < 0) {
		comp_err(dev, "rates not supported, fs_in: %u, fs_out: %u",
			 fs_in, fs_out);
		return -EINVAL;
	}

	return 0;
}

int src_allocate_copy_stages(struct processing_module *mod, struct src_param *prm,
			     const struct src_stage *stage_src1,
			     const struct src_stage *stage_src2)
{
#if CONFIG_FAST_GET
	struct src_stage *stage_dst;
	size_t coef_size[2];
#if SRC_SHORT
	size_t tap_size = sizeof(int16_t);
#else
	size_t tap_size = sizeof(int32_t);
#endif

	stage_dst = mod_alloc(mod, 2 * sizeof(*stage_dst));
	if (!stage_dst) {
		comp_err(mod->dev, "failed to allocate stages");
		return -ENOMEM;
	}

	/* Make local copies of the src_stages */
	stage_dst[0] = *stage_src1;
	stage_dst[1] = *stage_src2;

	coef_size[0] = tap_size * stage_src1->filter_length;
	coef_size[1] = tap_size * stage_src2->filter_length;

	if (coef_size[0] == 0 || coef_size[1] == 0) {
		comp_err(mod->dev,
			 "illegal zero coefficient vector size for unsupported conversion request %d to %d",
			 prm->in_fs[prm->idx_in], prm->out_fs[prm->idx_out]);
		return -EINVAL;
	}

	stage_dst[0].coefs = mod_fast_get(mod, stage_src1->coefs, coef_size[0]);
	stage_dst[1].coefs = mod_fast_get(mod, stage_src2->coefs, coef_size[1]);

	if (!stage_dst[0].coefs || !stage_dst[1].coefs)  {
		comp_err(mod->dev, "failed to allocate coefficients");
		return -ENOMEM;
	}

	prm->stage1 = stage_dst;
	prm->stage2 = stage_dst + 1;
#else
	prm->stage1 = stage_src1;
	prm->stage2 = stage_src2;
#endif

	return 0;
}

bool src_is_ready_to_process(struct processing_module *mod,
			     struct sof_source **sources, int num_of_sources,
			     struct sof_sink **sinks, int num_of_sinks)
{
	struct src_param limits;

	return src_get_copy_limits(module_get_private_data(mod), sources[0], sinks[0], &limits);
}

int src_process(struct processing_module *mod,
		struct sof_source **sources, int num_of_sources,
		struct sof_sink **sinks, int num_of_sinks)
{
	struct comp_data *cd = module_get_private_data(mod);

	comp_dbg(mod->dev, "entry");

	/* src component needs 1 source and 1 sink */
	if (!src_get_copy_limits(cd, sources[0], sinks[0], &cd->param)) {
		comp_dbg(mod->dev, "No data to process.");
		return 0;
	}

	return cd->src_func(cd, sources[0], sinks[0]);
}

int src_reset(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	comp_info(mod->dev, "entry");

	cd->src_func = src_fallback;
	src_polyphase_reset_state(&cd->src);

	/* Reset stage buffer */
	cd->sbuf_r_ptr = cd->delay_lines;
	cd->sbuf_w_ptr = cd->delay_lines;
	cd->sbuf_avail = 0;

	return 0;
}

__cold int src_free(struct processing_module *mod)
{
	struct comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	comp_info(mod->dev, "entry");

#if CONFIG_FAST_GET
	struct src_param *a = &cd->param;

	if (a->stage1)
		mod_fast_put(mod, a->stage1->coefs);
	if (a->stage2)
		mod_fast_put(mod, a->stage2->coefs);
#endif

	mod_free(mod, cd->delay_lines);
	mod_free(mod, cd);

	return 0;
}
