// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Adrian Bonislawski <adrian.bonislawski@intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/format.h>
#include <sof/audio/pipeline.h>
#include <sof/ipc/msg.h>
#include <sof/lib/cache.h>
#include <module/module/init.h>
#include <sof/lib/notifier.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/lib/string.h>
#include <sof/ut.h>
#include <zephyr/logging/log.h>
#include <ipc4/fw_reg.h>
#include <ipc/dai.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include "aria.h"

#define ARIA_SET_ATTENUATION 1

LOG_MODULE_REGISTER(aria, CONFIG_SOF_LOG_LEVEL);

/* these ids aligns windows driver requirement to support windows driver */
SOF_DEFINE_REG_UUID(aria);

/**
 * \brief Aria gain index mapping table
 */
const int32_t sof_aria_index_tab[] = {
		0,    1,    2,    3,
		4,    5,    6,    7,
		8,    9,    0,    1,
		2,    3,    4,    5,
		6,    7,    8,    9,
		0,    1,    2,    3
};

static size_t get_required_memory(size_t chan_cnt, size_t smpl_group_cnt)
{
	/* Current implementation is able to apply 1 ms transition */
	const size_t num_of_ms = 1;

	return num_of_ms * chan_cnt * smpl_group_cnt * sizeof(int32_t);
}

static void aria_set_gains(struct aria_data *cd)
{
	int i;

	for (i = 0; i < ARIA_MAX_GAIN_STATES; ++i)
		cd->gains[i] = (1ULL << (32 - cd->att - 1)) - 1;
}

static int aria_algo_init(struct aria_data *cd, void *buffer_desc,
			  size_t att, size_t chan_cnt, size_t smpl_group_cnt)
{
	cd->chan_cnt = chan_cnt;
	cd->smpl_group_cnt = smpl_group_cnt;
	/* The ring holds exactly one chunk, a whole number of frames, so a
	 * frame never straddles its end and the delay stays smpl_group_cnt
	 * frames. The sample count is odd only for an odd channel count,
	 * and the odd channel HiFi paths access the ring with 32-bit scalar
	 * loads and stores. The even channel paths load two samples at a
	 * time; there the ring is a multiple of 8 bytes and the pointers
	 * advance by whole frames, so they keep the alignment of the
	 * allocation. get_required_memory() allocates exactly this size.
	 */
	cd->buff_size = cd->chan_cnt * cd->smpl_group_cnt;
	cd->att = att;
	cd->data_addr = buffer_desc;
	cd->data_ptr = cd->data_addr;
	cd->data_end = cd->data_addr + cd->buff_size;
	cd->buff_pos = 0;

	aria_set_gains(cd);

	memset((void *)cd->data_addr, 0, sizeof(int32_t) * cd->buff_size);
	cd->gain_state = 0;

	return 0;
}

static inline void aria_process_data(struct processing_module *mod,
				     struct cir_buf_source *source,
				     struct cir_buf_sink *sink,
				     size_t frames, size_t frame_bytes)
{
	struct aria_data *cd = module_get_private_data(mod);
	size_t data_size = frame_bytes * frames;
	size_t sample_size = cd->chan_cnt * frames;

	if (cd->att) {
		aria_algo_calc_gain(cd, sof_aria_index_tab[cd->gain_state + 1], source, frames);
		cd->aria_get_data(mod, sink, frames);
	} else {
		/* bypass processing gets unprocessed data from buffer */
		cir_buf_copy(cd->data_ptr, cd->data_addr, cd->data_end,
			     sink->ptr, sink->buf_start, sink->buf_end,
			     data_size);
	}

	cir_buf_copy(source->ptr, source->buf_start, source->buf_end,
		     cd->data_ptr, cd->data_addr, cd->data_end,
		     data_size);
	cd->data_ptr = cir_buf_wrap(cd->data_ptr + sample_size, cd->data_addr, cd->data_end);
}

static int aria_init(struct processing_module *mod)
{
	struct comp_dev *dev = mod->dev;
	struct module_data *mod_data = &mod->priv;
	struct ipc4_base_module_cfg *base_cfg = &mod_data->cfg.base_cfg;
	const struct ipc4_aria_module_cfg *aria = mod_data->cfg.init_data;
	struct aria_data *cd;
	size_t ibs, chc, sgs, sgc, req_mem, att;
	void *buf;

	LOG_INF_COMP(dev, "entry");

	sys_dlist_init(&dev->bsource_list);
	sys_dlist_init(&dev->bsink_list);

	/* sample group size is used as a divisor below, reject configs that make it zero */
	if (!base_cfg->audio_fmt.channels_count || base_cfg->audio_fmt.depth < 8) {
		LOG_ERR_COMP(dev, "invalid channels:%u depth:%d",
			 base_cfg->audio_fmt.channels_count, base_cfg->audio_fmt.depth);
		return -EINVAL;
	}

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd) {
		return -ENOMEM;
	}

	ibs = base_cfg->ibs;
	chc = base_cfg->audio_fmt.channels_count;
	sgs = (base_cfg->audio_fmt.depth >> 3) * chc;
	sgc = ibs / sgs;
	req_mem = get_required_memory(chc, sgc);
	att = aria->attenuation;

	if (aria->attenuation > ARIA_MAX_ATT) {
		LOG_WRN_COMP(dev, "Attenuation value %zu must not be greater than %d",
			  att, ARIA_MAX_ATT);
		att = ARIA_MAX_ATT;
	}
	mod_data->private = cd;

	buf = mod_balloc(mod, req_mem);

	if (!buf) {
		mod_free(mod, cd);
		LOG_ERR_COMP(dev, "allocation failed for size %zu", req_mem);
		return -ENOMEM;
	}

	return aria_algo_init(cd, buf, att, chc, sgc);
}

static int aria_free(struct processing_module *mod)
{
	struct aria_data *cd = module_get_private_data(mod);

	mod_free(mod, cd->data_addr);
	mod_free(mod, cd);
	return 0;
}

static int aria_prepare(struct processing_module *mod,
			struct sof_source **sources, int num_of_sources,
			struct sof_sink **sinks, int num_of_sinks)
{
	const struct ipc4_audio_format *audio_fmt = &mod->priv.cfg.base_cfg.audio_fmt;
	struct comp_dev *dev = mod->dev;
	struct aria_data *cd = module_get_private_data(mod);
	struct comp_buffer *src_buf, *snk_buf;
	size_t frame_bytes;
	size_t src_buf_size;
	size_t snk_buf_size;

	LOG_INF_COMP(dev, "entry");

	if (num_of_sources != 1 || num_of_sinks != 1) {
		LOG_ERR_COMP(dev, "expected 1 source and 1 sink, got %d sources and %d sinks",
			 num_of_sources, num_of_sinks);
		return -ENOTCONN;
	}

	ipc4_update_source_format(sources[0], audio_fmt);
	ipc4_update_sink_format(sinks[0], audio_fmt);
	source_set_alignment_constants(sources[0], SOF_FRAME_BYTE_ALIGN, SOF_FRAME_COUNT_ALIGN);

	if (source_get_valid_fmt(sources[0]) != SOF_IPC_FRAME_S24_4LE ||
	    sink_get_valid_fmt(sinks[0]) != SOF_IPC_FRAME_S24_4LE) {
		LOG_ERR_COMP(dev, "format is not supported");
		return -EINVAL;
	}

	/* The get_data paths bound each chunk by the distance to the sink
	 * buffer end in samples but write whole frames, and the HiFi5 path
	 * wraps both buffers with hardware circular addressing, so a buffer
	 * that is not a whole number of frames would be overrun at its end.
	 */
	frame_bytes = source_get_frame_bytes(sources[0]);
	src_buf = comp_dev_get_first_data_producer(dev);
	snk_buf = comp_dev_get_first_data_consumer(dev);
	if (!src_buf || !snk_buf || !frame_bytes) {
		LOG_ERR_COMP(dev, "source and sink buffers must hold whole %zu byte frames",
			     frame_bytes);
		return -EINVAL;
	}

	src_buf_size = audio_stream_get_size(&src_buf->stream);
	if (!src_buf_size) {
		const void *ptr, *start;

		if (source_get_data(sources[0], 0, &ptr, &start, &src_buf_size) == 0)
			source_release_data(sources[0], 0);
	}

	snk_buf_size = audio_stream_get_size(&snk_buf->stream);
	if (!snk_buf_size) {
		void *ptr, *start;

		if (sink_get_buffer(sinks[0], 0, &ptr, &start, &snk_buf_size) == 0)
			sink_commit_buffer(sinks[0], 0);
	}

	if (!src_buf_size || !snk_buf_size ||
	    src_buf_size % frame_bytes ||
	    snk_buf_size % frame_bytes) {
		LOG_ERR_COMP(dev, "source and sink buffers must hold whole %zu byte frames",
			     frame_bytes);
		return -EINVAL;
	}

	if (dev->state == COMP_STATE_ACTIVE) {
		LOG_INF_COMP(dev, "Component is in active state.");
		return 0;
	}

	cd->aria_get_data = aria_algo_get_data_func(mod);

	return 0;
}

static int aria_reset(struct processing_module *mod)
{
	struct comp_dev *dev = mod->dev;
	struct aria_data *cd = module_get_private_data(mod);
	int idx;

	LOG_INF_COMP(dev, "entry");

	if (dev->state == COMP_STATE_ACTIVE) {
		LOG_INF_COMP(dev, "aria module is in active state. Ignore resetting");
		return 0;
	}

	for (idx = 0; idx < ARIA_MAX_GAIN_STATES; ++idx)
		cd->gains[idx] = (1ULL << (32 - cd->att - 1)) - 1;

	memset(cd->data_addr, 0, sizeof(int32_t) * cd->buff_size);
	cd->gain_state = 0;

	return 0;
}


static int aria_process(struct processing_module *mod,
			struct sof_source **sources, int num_of_sources,
			struct sof_sink **sinks, int num_of_sinks)
{
	/* Aria algo supports only 4-bytes containers */
	struct aria_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct sof_source *source = sources[0];
	struct sof_sink *sink = sinks[0];
	const size_t frame_bytes = source_get_frame_bytes(source);
	struct cir_buf_source src_desc;
	struct cir_buf_sink snk_desc;
	size_t src_size, snk_size;
	size_t copy_bytes;
	size_t frames;
	int ret;

	LOG_DBG_COMP(dev, "entry");

	frames = source_get_data_frames_available(source);
	frames = MIN(frames, sink_get_free_frames(sink));
	frames = MIN(frames, cd->smpl_group_cnt);

	/* Aria won't change the stream format and channels, so sink and source
	 * has the same bytes to produce and consume.
	 */
	copy_bytes = frames * frame_bytes;
	if (copy_bytes == 0)
		return 0;

	ret = source_get_data(source, copy_bytes, &src_desc.ptr, &src_desc.buf_start, &src_size);
	if (ret)
		return ret;

	ret = sink_get_buffer(sink, copy_bytes, &snk_desc.ptr, &snk_desc.buf_start, &snk_size);
	if (ret) {
		source_release_data(source, 0);
		return ret;
	}

	src_desc.buf_end = (const char *)src_desc.buf_start + src_size;
	snk_desc.buf_end = (char *)snk_desc.buf_start + snk_size;

	aria_process_data(mod, &src_desc, &snk_desc, frames, frame_bytes);

	source_release_data(source, copy_bytes);
	sink_commit_buffer(sink, copy_bytes);

	return 0;
}

static int aria_set_config(struct processing_module *mod, uint32_t param_id,
			   enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			   const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			   size_t response_size)
{
	struct aria_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	LOG_INF_COMP(dev, "entry");
	if (param_id == ARIA_SET_ATTENUATION) {
		if (fragment_size != sizeof(uint32_t)) {
			LOG_ERR_COMP(dev, "Illegal fragment_size = %d", fragment_size);
			return -EINVAL;
		}
		memcpy_s(&cd->att, sizeof(uint32_t), fragment, sizeof(uint32_t));
		if (cd->att > ARIA_MAX_ATT) {
			LOG_WRN_COMP(dev,
				  "Attenuation parameter %d is limited to %d",
				  cd->att, ARIA_MAX_ATT);
			cd->att = ARIA_MAX_ATT;
		}
		aria_set_gains(cd);
	} else {
		LOG_ERR_COMP(dev, "Illegal param_id = %d", param_id);
		return -EINVAL;
	}

	return 0;
}

static const struct module_interface aria_interface = {
	.init = aria_init,
	.prepare = aria_prepare,
	.process = aria_process,
	.reset = aria_reset,
	.free = aria_free,
	.set_configuration = aria_set_config,
};

#if CONFIG_COMP_ARIA_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("ARIA", &aria_interface, 1, SOF_REG_UUID(aria), 8);

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_MODULE_ADAPTER(aria_interface, aria_uuid, aria_comp_tr);
SOF_MODULE_INIT(aria, sys_comp_module_aria_interface_init);

#endif
