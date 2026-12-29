// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2016 Intel Corporation. All rights reserved.
//
// Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
//         Keyon Jie <yang.jie@linux.intel.com>

#include <sof/audio/buffer.h>
#include <sof/audio/audio_stream_hw.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/pcm_converter.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/ipc-config.h>
#include <sof/common.h>
#include <zephyr/kernel.h>
#include <sof/ipc/msg.h>
#include <rtos/alloc.h>
#include <module/module/init.h>
#include <sof/lib/dma.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/uuid.h>
#include <zephyr/sys/dlist.h>
#include <sof/math/numbers.h>
#include <rtos/string.h>
#include <sof/ut.h>
#include <zephyr/logging/log.h>
#include <sof/debug/telemetry/performance_monitor.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/schedule/ll_schedule_domain.h> /* zephyr_ll_user_heap() */
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <user/trace.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if CONFIG_XRUN_NOTIFICATIONS_ENABLE
#include <ipc4/notification.h>
#endif

#include "copier/copier.h"
#include "copier/host_copier.h"

LOG_MODULE_REGISTER(host_comp, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(host);

static inline struct dma_sg_elem *next_buffer(struct hc_buf *hc)
{
	if (!hc->elem_array.elems || !hc->elem_array.count)
		return NULL;
	if (++hc->current == hc->elem_array.count)
		hc->current = 0;
	return hc->elem_array.elems + hc->current;
}

static uint32_t host_dma_get_split(struct host_data *hd, uint32_t bytes)
{
	struct dma_sg_elem *local_elem = hd->config.elem_array.elems;
	uint32_t split_src = 0;
	uint32_t split_dst = 0;

	if (local_elem->src + bytes > hd->source->current_end)
		split_src = bytes -
			(hd->source->current_end - local_elem->src);

	if (local_elem->dest + bytes > hd->sink->current_end)
		split_dst = bytes -
			(hd->sink->current_end - local_elem->dest);

	/* get max split, so the current copy will be minimum */
	return MAX(split_src, split_dst);
}

#if CONFIG_FORCE_DMA_COPY_WHOLE_BLOCK

static int host_dma_set_config_and_copy(struct host_data *hd, struct comp_dev *dev, uint32_t bytes,
					copy_callback_t cb)
{
	struct dma_sg_elem *local_elem = hd->config.elem_array.elems;
	int ret;

	local_elem->size = bytes;

	/* reconfigure transfer */
	ret = sof_dma_config(hd->dma, hd->chan_index, &hd->z_config);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "dma_config() failed, ret = %d",
			 ret);
		return ret;
	}

	cb(dev, bytes);

	ret = sof_dma_reload(hd->dma, hd->chan_index, bytes);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "dma_reload() failed, ret = %d",
			 ret);
		return ret;
	}

	return ret;
}

/**
 * Calculates bytes to be copied in one shot mode.
 * @param dev Host component device.
 * @return Bytes to be copied.
 */
static uint32_t host_get_copy_bytes_one_shot(struct host_data *hd)
{
	struct comp_buffer *buffer = hd->local_buffer;
	uint32_t copy_bytes;

	/* calculate minimum size to copy */
	if (hd->ipc_host.direction == SOF_IPC_STREAM_PLAYBACK)
		copy_bytes = audio_stream_get_free_bytes(&buffer->stream);
	else
		copy_bytes = audio_stream_get_avail_bytes(&buffer->stream);

	/* copy_bytes should be aligned to minimum possible chunk of
	 * data to be copied by dma.
	 */
	return ROUND_DOWN(copy_bytes, hd->dma_copy_align);
}

/**
 * Performs copy operation for host component working in one shot mode.
 * It means DMA needs to be reconfigured after every transfer.
 * @param dev Host component device.
 * @return 0 if succeeded, error code otherwise.
 */
static int host_copy_one_shot(struct host_data *hd, struct comp_dev *dev, copy_callback_t cb)
{
	uint32_t copy_bytes;
	uint32_t split_value;
	int ret = 0;

	LOG_DBG_COMP(dev, "entry");

	copy_bytes = host_get_copy_bytes_one_shot(hd);
	if (!copy_bytes) {
		LOG_INF_COMP(dev, "no bytes to copy");
		return ret;
	}

	while (copy_bytes) {
		/* get split value */
		split_value = host_dma_get_split(hd, copy_bytes);
		copy_bytes -= split_value;

		ret = host_dma_set_config_and_copy(hd, dev, copy_bytes, cb);
		if (ret < 0)
			return ret;

		/* update copy bytes */
		copy_bytes = split_value;
	}

	return ret;
}

#else /* CONFIG_FORCE_DMA_COPY_WHOLE_BLOCK */

/**
 * Calculates bytes to be copied in one shot mode.
 * @param dev Host component device.
 * @return Bytes to be copied.
 */
static uint32_t host_get_copy_bytes_one_shot(struct host_data *hd)
{
	struct dma_sg_elem *local_elem = hd->config.elem_array.elems;
	struct comp_buffer *buffer = hd->local_buffer;
	uint32_t copy_bytes;
	uint32_t split_value;

	/* calculate minimum size to copy */
	if (hd->ipc_host.direction == SOF_IPC_STREAM_PLAYBACK)
		copy_bytes = audio_stream_get_free_bytes(&buffer->stream);
	else
		copy_bytes = audio_stream_get_avail_bytes(&buffer->stream);

	/* copy_bytes should be aligned to minimum possible chunk of
	 * data to be copied by dma.
	 */
	copy_bytes = ROUND_DOWN(copy_bytes, hd->dma_copy_align);

	split_value = host_dma_get_split(hd, copy_bytes);
	if (split_value)
		copy_bytes -= split_value;

	local_elem->size = copy_bytes;

	return copy_bytes;
}

/**
 * Performs copy operation for host component working in one shot mode.
 * It means DMA needs to be reconfigured after every transfer.
 * @param dev Host component device.
 * @return 0 if succeeded, error code otherwise.
 */
static int host_copy_one_shot(struct host_data *hd, struct comp_dev *dev, copy_callback_t cb)
{
	uint32_t copy_bytes;
	struct dma_sg_elem *local_elem = hd->config.elem_array.elems;
	int ret = 0;

	LOG_DBG_COMP(dev, "entry");

	copy_bytes = host_get_copy_bytes_one_shot(hd);
	if (!copy_bytes) {
		LOG_INF_COMP(dev, "no bytes to copy");
		return ret;
	}

	/* SRC/DEST addresses have changed so the DMAC needs
	 * to be re-configured.
	 */
	hd->z_config.head_block->source_address = local_elem->src;
	hd->z_config.head_block->dest_address = local_elem->dest;
	hd->z_config.head_block->block_size = local_elem->size;

	/* reconfigure transfer */
	ret = sof_dma_config(hd->dma, hd->chan_index, &hd->z_config);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "dma_config() failed, ret = %d", ret);
		return ret;
	}

	cb(dev, copy_bytes);

	ret = sof_dma_reload(hd->dma, hd->chan_index, copy_bytes);
	if (ret < 0)
		LOG_ERR_COMP(dev, "dma_reload() failed, ret = %d", ret);

	return ret;
}
#endif

void host_common_update(struct host_data *hd, struct comp_dev *dev, uint32_t bytes)
{
	struct comp_buffer *source;
	struct comp_buffer *sink;
	int ret;
	bool update_mailbox = false;
#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
	bool send_ipc = false;
#endif

	if (dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		uint32_t copy_bytes = bytes;

		/*
		 * During a compress drain (expect_eos), host_get_copy_bytes_normal()
		 * rounds the final DMA chunk up to hd->dma_copy_align so the DMA
		 * reload remains aligned. Clamp copy_bytes to the actual committed
		 * payload remainder (aligned to sample width) so stale HDA bytes past
		 * drain_bytes are not published to the decoder, and discard the
		 * trailing DMA alignment padding from the source DMA buffer.
		 */
		if (dev->expect_eos && hd->drain_bytes &&
		    hd->total_data_processed < hd->drain_bytes) {
			uint64_t remaining = hd->drain_bytes - hd->total_data_processed;

			if (remaining < (uint64_t)copy_bytes) {
				uint32_t rem_aligned = ROUND_UP((uint32_t)remaining,
								hd->config.src_width);

				if (rem_aligned < copy_bytes)
					copy_bytes = rem_aligned;
			}
		}

		source = hd->dma_buffer;
		sink = hd->local_buffer;
		ret = dma_buffer_copy_from(source, sink, hd->process, copy_bytes, DUMMY_CHMAP);
		if (ret >= 0 && bytes > copy_bytes)
			audio_stream_consume(&source->stream, bytes - copy_bytes);
		bytes = copy_bytes;
	} else {
		source = hd->local_buffer;
		sink = hd->dma_buffer;
		ret = dma_buffer_copy_to(source, sink, hd->process, bytes, DUMMY_CHMAP);
	}

	if (ret < 0) {
		LOG_ERR_COMP(dev, "copy failed, dir %d bytes %d  return: %d",
			 dev->direction, bytes, ret);
		return;
	}

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	io_perf_monitor_update_data(hd->io_perf_host_byte_count, bytes);
#endif

	hd->total_data_processed += bytes;
	telemetry_update_host_hot(hd, dev);

	/* new local period, update host buffer position blks
	 * local_pos is queried by the ops.position() API
	 */
	hd->local_pos += bytes;

	/* buffer overlap, hardcode host buffer size at the moment */
	if (hd->local_pos >= hd->host_size)
#if CONFIG_WRAP_ACTUAL_POSITION
		hd->local_pos %= hd->host_size;
#else
		hd->local_pos = 0;
#endif
	if (hd->cont_update_posn)
		update_mailbox = true;

#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
	/* Don't send stream position if no_stream_position == 1 */
	if (!hd->no_stream_position) {
		hd->report_pos += bytes;

		/* host_period_bytes is set to zero to disable position update
		 * by IPC for FW version before 3.11, so send IPC message to
		 * driver according to this condition and report_pos.
		 */
		if (hd->host_period_bytes != 0 &&
		    hd->report_pos >= hd->host_period_bytes) {
			hd->report_pos = 0;

			/* send timestamped position to host
			 * (updates position first, by calling ops.position())
			 */
			update_mailbox = true;
			send_ipc = true;
		}
	}
#endif

	if (update_mailbox) {
		pipeline_get_timestamp(dev->pipeline, dev, &hd->posn);
		mailbox_stream_write(dev->pipeline->posn_offset,
				     &hd->posn, sizeof(hd->posn));
#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
		if (send_ipc)
			ipc_msg_send(hd->msg, &hd->posn, false);
#endif
	}
}

/* The host memory is not guaranteed to be continuous and also not guaranteed
 * to have a period/buffer size that is a multiple of the DSP period size.
 * This means we must check we do not overflow host period/buffer/page
 * boundaries on each transfer and split the DMA transfer if we do overflow.
 */
void host_common_one_shot(struct host_data *hd, uint32_t bytes)
{
	struct dma_sg_elem *local_elem = hd->config.elem_array.elems;
	struct dma_sg_elem *source_elem;
	struct dma_sg_elem *sink_elem;

	/* update src and dest positions and check for overflow */
	local_elem->src += bytes;
	local_elem->dest += bytes;

	if (local_elem->src == hd->source->current_end) {
		/* end of element, so use next */
		source_elem = next_buffer(hd->source);
		if (source_elem) {
			hd->source->current_end = source_elem->src +
				source_elem->size;
			local_elem->src = source_elem->src;
		}
	}

	if (local_elem->dest == hd->sink->current_end) {
		/* end of element, so use next */
		sink_elem = next_buffer(hd->sink);
		if (sink_elem) {
			hd->sink->current_end = sink_elem->dest +
				sink_elem->size;
			local_elem->dest = sink_elem->dest;
		}
	}
}

#if CONFIG_IPC_MAJOR_3
static const struct comp_driver comp_host;

/* This is called by DMA driver every time when DMA completes its current
 * transfer between host and DSP.
 */
static void host_dma_cb(struct comp_dev *dev, size_t bytes)
{
	struct host_data *hd = comp_get_drvdata(dev);

	LOG_DBG("%p", &comp_host);

	/* update position */
	host_common_update(hd, dev, bytes);

	/* callback for one shot copy */
	if (hd->copy_type == COMP_COPY_ONE_SHOT)
		host_common_one_shot(hd, bytes);
}
#endif

/* get status from dma and check for xrun */
static int host_get_status(struct comp_dev *dev, struct host_data *hd, struct dma_status *stat)
{
	int ret = sof_dma_get_status(hd->dma, hd->chan_index, stat);
#if CONFIG_XRUN_NOTIFICATIONS_ENABLE
	if (ret == -EPIPE && !hd->xrun_notification_sent) {
		hd->xrun_notification_sent = send_copier_gateway_xrun_notif_msg
			(dev->pipeline->pipeline_id, dev->direction);
	} else if (!ret) {
		hd->xrun_notification_sent = false;
	}
#endif
	return ret;
}

/* Minimum time between 2 consecutive "no bytes to copy" messages in milliseconds */
#define SOF_MIN_NO_BYTES_INTERVAL_MS 20

static inline bool host_handle_eos(struct host_data *hd, struct comp_dev *dev,
				   uint32_t avail_samples)
{
	struct sof_audio_buffer *buffer = &hd->local_buffer->audio_buffer;
	enum sof_audio_buffer_state state = audio_buffer_get_state(buffer);

	if (!dev->expect_eos)
		return false;

	/*
	 * Compress drain over a free-running HDA gateway: the write pointer never
	 * settles so avail_samples cannot reach 0. The host instead tells us the
	 * committed byte total (drain_bytes); once we have delivered that many
	 * bytes downstream the real input is exhausted - flag end-of-stream.
	 */
	if (hd->drain_bytes && hd->total_data_processed >= hd->drain_bytes) {
		if (state != AUDIOBUF_STATE_END_OF_STREAM) {
			audio_buffer_set_eos(buffer);
			LOG_INF_COMP(dev, "- EOS detected (drain %u bytes)",
				  (uint32_t)hd->drain_bytes);
		}
		return true;
	}

	if (!avail_samples) {
		/* EOS is detected, so we need to set the sink
		 * state to AUDIOBUF_STATE_END_OF_STREAM.
		 */
		if (state != AUDIOBUF_STATE_END_OF_STREAM) {
			audio_buffer_set_eos(buffer);
			LOG_INF_COMP(dev, "- EOS detected");
		}
		return true;
	}

	if (state == AUDIOBUF_STATE_END_OF_STREAM)
		LOG_WRN_COMP(dev, "Data available after reporting end of stream!");

	return false;
}

/**
 * Calculates bytes to be copied in normal mode.
 * @param dev Host component device.
 * @return Bytes to be copied.
 */
static uint32_t host_get_copy_bytes_normal(struct host_data *hd, struct comp_dev *dev)
{
	struct comp_buffer *buffer = hd->local_buffer;
	struct dma_status dma_stat;
	uint32_t avail_samples;
	uint32_t free_samples;
	uint32_t dma_sample_bytes;
	uint32_t dma_copy_bytes;
	int ret;

#if CONFIG_SOF_HOST_DMA_IDLE_LTR
	hd->nothing_to_send = false;
#endif

	/* get data sizes from DMA */
	ret = host_get_status(dev, hd, &dma_stat);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "dma_get_status() failed, ret = %d",
			 ret);
		/* return 0 copy_bytes in case of error to skip DMA copy */
		return 0;
	}

	/* HDA DMA Write and Read Position registers are not cleared by hardware on
	 * dma_stop() or dma_start(). However, the dma_buffer is recreated after a reset
	 * with its w_ptr and r_ptr set to NULL. The w_ptr and r_ptr must be kept in sync
	 * with the hardware DMA Write and Read Positions.
	 * Other types of DMA clear their hardware Read/Write Positions upon dma_stop()
	 * or dma_start(). Additionally, some DMAs, such as GPDMA, do not populate
	 * dma_status::write_position and read_position. Therefore, synchronization is
	 * done here only for HDA DMA.
	 *
	 * For deep buffers, dma_reload() is called less frequently than consume/produce
	 * on dma_buffer. Replicate the hardware state of the DMA buffer to the dma_buffer
	 * struct only when no consume/produce operations on dma_buffer have been called
	 * since the last dma_reload() (hence hd->partial_size == 0 check here).
	 */
	if ((hd->dma->plat_data.caps & SOF_DMA_CAP_HDA) && hd->partial_size == 0)
		audio_stream_sync_to_hw(&hd->dma_buffer->stream, &dma_stat);

	dma_sample_bytes = hd->config.src_width;

	/* calculate minimum size to copy */
	if (dev->direction == SOF_IPC_STREAM_PLAYBACK) {
		avail_samples = (dma_stat.pending_length - hd->partial_size) / dma_sample_bytes;
		free_samples = audio_stream_get_free_samples(&buffer->stream);

		if (host_handle_eos(hd, dev, avail_samples))
			return 0;
	} else {
		avail_samples = audio_stream_get_avail_samples(&buffer->stream);
		free_samples = (dma_stat.free - hd->partial_size) / dma_sample_bytes;
#if CONFIG_SOF_HOST_DMA_IDLE_LTR
		hd->nothing_to_send = !avail_samples && !dma_stat.pending_length &&
				      !hd->partial_size;
#endif
	}

	dma_copy_bytes = MIN(avail_samples, free_samples) * dma_sample_bytes;

	/*
	 * Clamp playback copy bytes to remaining committed drain bytes so we do not
	 * enqueue stale free-running HDA gateway data past the committed file boundary.
	 * Bound the 64-bit remainder against the current copy size before narrowing to uint32_t.
	 */
	if (dev->direction == SOF_IPC_STREAM_PLAYBACK && dev->expect_eos && hd->drain_bytes) {
		if (hd->total_data_processed < hd->drain_bytes) {
			uint64_t remaining = hd->drain_bytes - hd->total_data_processed;

			if (remaining < (uint64_t)dma_copy_bytes) {
				uint32_t align = MAX((uint32_t)dma_sample_bytes,
						     hd->dma_copy_align);
				uint32_t rem_aligned = ROUND_UP((uint32_t)remaining, align);

				if (rem_aligned < dma_copy_bytes)
					dma_copy_bytes = rem_aligned;
			}
		}
	}

	/* limit bytes per copy to one period for the whole pipeline
	 * in order to avoid high load spike
	 * if FAST_MODE is enabled, then one period limitation is omitted
	 */
	if (!(hd->ipc_host.feature_mask & BIT(IPC4_COPIER_FAST_MODE))) {
		const uint64_t now = k_uptime_get();
		const uint64_t delta = now - hd->nobytes_last_logged;
		const bool reset_skipped = delta > SOF_MIN_NO_BYTES_INTERVAL_MS;

		dma_copy_bytes = MIN(hd->period_bytes, dma_copy_bytes);

		if (hd->n_skipped > 1 && (dma_copy_bytes || reset_skipped)) {
			LOG_WRN_COMP(dev,
				  "Skipped %u no-bytes events in last %llu ms, bytes %u",
				  hd->n_skipped - 1, delta, dma_copy_bytes);
			hd->n_skipped = 0;
		}

		if (!dma_copy_bytes) {
			if (!hd->n_skipped || reset_skipped) {
				hd->nobytes_last_logged = now;
				hd->n_skipped = 0;
				LOG_WRN_COMP(dev,
					  "no bytes to copy, available samples: %u, free_samples: %u",
					  avail_samples, free_samples);
			}
			hd->n_skipped++;
			telemetry_notify_host_skip(hd);
			telemetry_update_host_hot(hd, dev);
		}
	}

	/* dma_copy_bytes should be aligned to minimum possible chunk of
	 * data to be copied by dma.
	 *
	 * FIXME: WARNING: For some frame sizes, this can lead to a split first and/or last frame:
	 * one part of the frame is processed during one LL cycle, while the remaining portion
	 * is processed in the subsequent LL cycle. This could be a problem for components
	 * that assume the first sample in the buffer belongs to the first channel. Even
	 * if such components consume full frames, they could be bound on a fly as additional
	 * copier sinks or additional mixin sources or sinks, causing them to start processing
	 * from the wrong channel.
	 */
	return ROUND_DOWN(dma_copy_bytes, hd->dma_copy_align);
}

#if CONFIG_HOST_DMA_STREAM_SYNCHRONIZATION
static inline bool stream_sync(struct host_data *hd, struct comp_dev *dev)
{
	if (!hd->is_grouped)
		return true;

	uint64_t current_time = k_cycle_get_64();

	if (current_time >= hd->next_sync) {
		hd->next_sync = current_time + hd->period_in_cycles;
		LOG_DBG_COMP(dev, "hd(%p) next sync = %llu", hd, hd->next_sync);
		return true;
	}

	return false;
}
#else
static inline bool stream_sync(struct host_data *hd, struct comp_dev *dev)
{
	return true;
}
#endif

#if CONFIG_SOF_HOST_DMA_IDLE_LTR
/* copies in a row with nothing to send before a capture host DMA is idle */
#define HOST_DMA_IDLE_COPIES	10

/*
 * Mark the capture host DMA idle while there is nothing to send, so that its
 * latency tolerance can be relaxed, and busy again before writing data for it.
 */
static void host_dma_idle_update(struct host_data *hd, struct comp_dev *dev, bool busy)
{
	if (dev->direction != SOF_IPC_STREAM_CAPTURE)
		return;

	if (busy) {
		hd->idle_copies = 0;
		if (hd->dma_idle) {
			hd->dma_idle = false;
			sof_dma_idle(hd->dma, hd->chan_index, false);
		}
		return;
	}

	if (hd->dma_idle || ++hd->idle_copies < HOST_DMA_IDLE_COPIES)
		return;

	hd->idle_copies = 0;
	hd->dma_idle = !sof_dma_idle(hd->dma, hd->chan_index, true);
}

static void host_dma_idle_reset(struct host_data *hd)
{
	hd->idle_copies = 0;
	hd->dma_idle = false;
}

/* no source data, no data waiting for a reload and none pending in the DMA */
static bool host_dma_nothing_to_send(struct host_data *hd)
{
	return hd->nothing_to_send && !hd->partial_size;
}
#else
static inline void host_dma_idle_update(struct host_data *hd, struct comp_dev *dev, bool busy) { }
static inline void host_dma_idle_reset(struct host_data *hd) { }
static inline bool host_dma_nothing_to_send(struct host_data *hd) { return false; }
#endif

/**
 * Performs copy operation for host component working in normal mode.
 * It means DMA works continuously and doesn't need reconfiguration.
 * @param dev Host component device.
 * @return 0 if succeeded, error code otherwise.
 */
static int host_copy_normal(struct host_data *hd, struct comp_dev *dev, copy_callback_t cb)
{
	uint32_t copy_bytes;
	const unsigned int threshold =
#if CONFIG_HOST_DMA_RELOAD_DELAY_ENABLE
		CONFIG_HOST_DMA_RELOAD_THRESHOLD +
#endif
		0;
	int ret = 0;

	LOG_DBG_COMP(dev, "entry");

	copy_bytes = host_get_copy_bytes_normal(hd, dev);
	if (!copy_bytes) {
		if (hd->partial_size != 0) {
			if (stream_sync(hd, dev)) {
				ret = sof_dma_reload(hd->dma, hd->chan_index,
						     hd->partial_size);
				if (ret < 0)
					LOG_ERR_COMP(dev, "dma_reload() failed, ret = %d", ret);

				hd->partial_size = 0;
			}
		}

		host_dma_idle_update(hd, dev, !host_dma_nothing_to_send(hd));

		return 0;
	}

	host_dma_idle_update(hd, dev, true);
	cb(dev, copy_bytes);

	hd->partial_size += copy_bytes;

	/*
	 * On large buffers we don't need to reload DMA on every period. When
	 * CONFIG_HOST_DMA_RELOAD_DELAY_ENABLE is selected on buffers, larger
	 * than 8 periods, only do that when the threshold is reached, while
	 * also adding a 2ms safety margin.
	 */
	if (!IS_ENABLED(CONFIG_HOST_DMA_RELOAD_DELAY_ENABLE) ||
	    hd->dma_buffer_size < hd->period_bytes << 3 ||
	    hd->dma_buffer_size - hd->partial_size <=
	    (2 + threshold) * hd->period_bytes) {
		if (stream_sync(hd, dev)) {
			ret = sof_dma_reload(hd->dma, hd->chan_index,
					     hd->partial_size);
			if (ret < 0)
				LOG_ERR_COMP(dev, "dma_reload() failed, ret = %d", ret);

			hd->partial_size = 0;
		}
	}
	return ret;
}

static int create_local_elems(struct host_data *hd, struct comp_dev *dev,
			      uint32_t buffer_count, uint32_t buffer_bytes,
			      uint32_t direction)
{
	struct dma_sg_elem_array *elem_array;
	uint32_t dir;
	int err;

	dir = direction == SOF_IPC_STREAM_PLAYBACK ?
		SOF_DMA_DIR_HMEM_TO_LMEM : SOF_DMA_DIR_LMEM_TO_HMEM;

	/* if host buffer set we need to allocate local buffer */
	if (hd->host.elem_array.count) {
		elem_array = &hd->local.elem_array;

		/* config buffer will be used as proxy */
		err = dma_sg_alloc(hd->alloc_ctx.heap, &hd->config.elem_array, SOF_MEM_FLAG_USER,
				   dir, 1, 0, 0, 0);
		if (err < 0) {
			LOG_ERR_COMP(dev, "dma_sg_alloc() failed");
			return err;
		}
	} else {
		elem_array = &hd->config.elem_array;
	}

	err = dma_sg_alloc(hd->alloc_ctx.heap, elem_array, SOF_MEM_FLAG_USER, dir, buffer_count,
			   buffer_bytes,
			   (uintptr_t)audio_stream_get_addr(&hd->dma_buffer->stream), 0);
	if (err < 0) {
		LOG_ERR_COMP(dev, "dma_sg_alloc() failed");
		return err;
	}

	return 0;
}

/**
 * \brief Command handler.
 * \param[in,out] dev Device
 * \param[in] cmd Command
 * \return 0 if successful, error code otherwise.
 *
 * Used to pass standard and bespoke commands (with data) to component.
 * This function is common for all dma types, with one exception:
 * dw-dma is run on demand, so no start()/stop() is issued.
 */
int host_common_trigger(struct host_data *hd, struct comp_dev *dev, int cmd)
{
	int ret = 0;

	/* we should ignore any trigger commands besides start
	 * when doing one shot, because transfers will stop automatically
	 */
	if (cmd != COMP_TRIGGER_START && hd->copy_type == COMP_COPY_ONE_SHOT)
		return ret;

	if (hd->chan_index < 0) {
		LOG_ERR_COMP(dev, "no dma channel configured");
		return -EINVAL;
	}

	switch (cmd) {
	case COMP_TRIGGER_START:
		hd->partial_size = 0;
		host_dma_idle_reset(hd);
		ret = sof_dma_start(hd->dma, hd->chan_index);
		if (ret < 0)
			LOG_ERR_COMP(dev, "dma_start() failed, ret = %d",
				 ret);
		break;
	case COMP_TRIGGER_STOP:
	case COMP_TRIGGER_XRUN:
		host_dma_idle_reset(hd);
		ret = sof_dma_stop(hd->dma, hd->chan_index);
		if (ret < 0)
			LOG_ERR_COMP(dev, "dma stop failed: %d",
				 ret);
		break;
	default:
		break;
	}

	if (!ret)
		telemetry_update_host_hot(hd, dev);

	return ret;
}

#if CONFIG_IPC_MAJOR_3
static int host_trigger(struct comp_dev *dev, int cmd)
{
	struct host_data *hd = comp_get_drvdata(dev);
	int ret;

	LOG_DBG_COMP(dev, "entry");

	ret = comp_set_state(dev, cmd);
	if (ret < 0)
		return ret;

	if (ret == COMP_STATUS_STATE_ALREADY_SET)
		return PPL_STATUS_PATH_STOP;

	return host_common_trigger(hd, dev, cmd);
}
#endif

__cold int host_common_new(struct host_data *hd, struct comp_dev *dev,
			   const struct ipc_config_host *ipc_host, uint32_t config_id)
{
	uint32_t dir;

	assert_can_be_cold();

	hd->ipc_host = *ipc_host;
	/* request HDA DMA with shared access privilege */
	dir = hd->ipc_host.direction == SOF_IPC_STREAM_PLAYBACK ?
		SOF_DMA_DIR_HMEM_TO_LMEM : SOF_DMA_DIR_LMEM_TO_HMEM;

	hd->dma = sof_dma_get(dir, 0, SOF_DMA_DEV_HOST, SOF_DMA_ACCESS_SHARED);
	if (!hd->dma) {
		LOG_ERR_COMP(dev, "dma_get() returned NULL");
		return -ENODEV;
	}

	/* init buffer elems */
	dma_sg_init(&hd->config.elem_array);
	dma_sg_init(&hd->host.elem_array);
	dma_sg_init(&hd->local.elem_array);

	ipc_build_stream_posn(&hd->posn, SOF_IPC_STREAM_POSITION, config_id);

#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
	hd->msg = ipc_msg_init(NULL, hd->posn.rhdr.hdr.cmd, sizeof(hd->posn));
	if (!hd->msg) {
		LOG_ERR_COMP(dev, "ipc_msg_init failed");
		sof_dma_put(hd->dma);
		return -ENOMEM;
	}
#endif
	hd->chan_index = -EINVAL;
	hd->copy_type = COMP_COPY_NORMAL;

#ifdef CONFIG_SOF_USERSPACE_LL
	/*
	 * copier_host_create() uses mod_zalloc() to allocate
	 * the 'hd' host data object and does not set hd->alloc_ctx.
	 * If LL is run in user-space, assign the 'heap' here.
	 */
	hd->alloc_ctx.heap = zephyr_ll_user_heap();
#else
	hd->alloc_ctx.heap = NULL;
#endif

	return 0;
}

#if CONFIG_IPC_MAJOR_3
__cold static struct comp_dev *host_new(const struct comp_driver *drv,
					const struct comp_ipc_config *config,
					const void *spec)
{
	struct comp_dev *dev;
	struct host_data *hd;
	const struct ipc_config_host *ipc_host = spec;
	struct k_heap *heap = NULL;
	int ret;

	assert_can_be_cold();

	LOG_DBG("host_new()");

	dev = comp_alloc(drv, sizeof(*dev));
	if (!dev)
		return NULL;
	dev->ipc_config = *config;

	hd = sof_heap_alloc(heap, SOF_MEM_FLAG_USER, sizeof(*hd), 0);
	if (!hd)
		goto e_data;

	memset(hd, 0, sizeof(*hd));

	hd->nobytes_last_logged = k_uptime_get();
	comp_set_drvdata(dev, hd);

	ret = host_common_new(hd, dev, ipc_host, dev->ipc_config.id);
	if (ret)
		goto e_dev;

	dev->state = COMP_STATE_READY;

	return dev;

e_dev:
	sof_heap_free(heap, hd);
e_data:
	comp_free_device(dev);
	return NULL;
}
#endif

__cold void host_common_free(struct host_data *hd)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	/* Check for NULL just in case the params() step is omitted */
	if (hd->io_perf_host_byte_count) {
		io_perf_monitor_release_slot(hd->io_perf_host_byte_count);
		hd->io_perf_host_byte_count = NULL;
	}
#endif
	telemetry_unregister_host(hd);

	/* release DMA channel if not already done by reset */
	if (hd->chan_index >=  0) {
		sof_dma_stop(hd->dma, hd->chan_index);
		sof_dma_release_channel(hd->dma, hd->chan_index);
		hd->chan_index = -EINVAL;
	}

	sof_dma_put(hd->dma);

#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
	ipc_msg_free(hd->msg);
#endif
	dma_sg_free(hd->alloc_ctx.heap, &hd->config.elem_array);
}

#if CONFIG_IPC_MAJOR_3
__cold static void host_free(struct comp_dev *dev)
{
	struct host_data *hd = comp_get_drvdata(dev);

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "entry");
	host_common_free(hd);
	/* NULL heap passed in host_new(), must match! */
	sof_heap_free(NULL, hd);
	comp_free_device(dev);
}
#endif

static int host_elements_reset(struct host_data *hd, int direction)
{
	struct dma_sg_elem *source_elem;
	struct dma_sg_elem *sink_elem;
	struct dma_sg_elem *local_elem;

	/* setup elem to point to first source elem */
	source_elem = hd->source->elem_array.elems;
	if (source_elem) {
		hd->source->current = 0;
		hd->source->current_end = source_elem->src + source_elem->size;
	}

	/* setup elem to point to first sink elem */
	sink_elem = hd->sink->elem_array.elems;
	if (sink_elem) {
		hd->sink->current = 0;
		hd->sink->current_end = sink_elem->dest + sink_elem->size;
	}

	/* local element */
	if (source_elem && sink_elem) {
		local_elem = hd->config.elem_array.elems;
		local_elem->dest = sink_elem->dest;
		local_elem->size =
			direction == SOF_IPC_STREAM_PLAYBACK ?
			sink_elem->size : source_elem->size;
		local_elem->src = source_elem->src;
	}

	return 0;
}

#if CONFIG_IPC_MAJOR_3
static int host_verify_params(struct comp_dev *dev,
			      struct sof_ipc_stream_params *params)
{
	int ret;

	LOG_DBG_COMP(dev, "entry");

	ret = comp_verify_params(dev, 0, params);
	if (ret < 0) {
		LOG_ERR_COMP(dev, "comp_verify_params() failed");
		return ret;
	}

	return 0;
}
#endif

/* configure the DMA params and descriptors for host buffer IO */
/**
 * @brief Configure host DMA, limiting HDA buffers to the 16-bit DGMBS range.
 */
int host_common_params(struct host_data *hd, struct comp_dev *dev,
		       struct sof_ipc_stream_params *params, notifier_callback_t cb)
{
	struct dma_sg_config *config = &hd->config;
	struct dma_sg_elem *sg_elem;
	struct dma_config *dma_cfg = &hd->z_config;
	struct dma_block_config *dma_block_cfg;
	uint32_t period_count;
	uint32_t period_bytes;
	uint32_t buffer_size;
	uint32_t buffer_size_preferred;
	uint32_t addr_align;
	uint32_t align = 0;
	int i, err;
	bool is_scheduling_source = dev == dev->pipeline->sched_comp;
	uint32_t round_up_size;

	/* host params always installed by pipeline IPC */
	hd->host_size = params->buffer.size;
	hd->stream_tag = params->stream_tag;
	hd->no_stream_position = params->no_stream_position;
	hd->host_period_bytes = params->host_period_bytes;
	hd->cont_update_posn = params->cont_update_posn;

	/* retrieve DMA buffer address alignment */
	err = sof_dma_get_attribute(hd->dma, DMA_ATTR_BUFFER_ADDRESS_ALIGNMENT,
				    &addr_align);
	if (err < 0) {
		LOG_ERR_COMP(dev, "could not get dma buffer address alignment, err = %d",
			 err);
		return err;
	}

	/* retrieve DMA buffer size alignment */
	err = sof_dma_get_attribute(hd->dma, DMA_ATTR_BUFFER_SIZE_ALIGNMENT, &align);
	if (err < 0 || !align) {
		LOG_ERR_COMP(dev, "could not get valid dma buffer alignment, err = %d, align = %u",
			 err, align);
		return -EINVAL;
	}

	/* retrieve DMA buffer period count */
	period_count = hd->dma->plat_data.period_count;
	if (!period_count) {
		LOG_ERR_COMP(dev, "could not get valid dma buffer period count");
		return -EINVAL;
	}

	if (params->direction == SOF_IPC_STREAM_PLAYBACK)
		hd->local_buffer = comp_dev_get_first_data_consumer(dev);
	else
		hd->local_buffer = comp_dev_get_first_data_producer(dev);

	if (!hd->local_buffer) {
		LOG_ERR_COMP(dev, "no local buffer found");
		return -EINVAL;
	}

	period_bytes = dev->frames * get_frame_bytes(params->frame_fmt, params->channels);

	if (!period_bytes) {
		LOG_ERR_COMP(dev, "invalid period_bytes");
		return -EINVAL;
	}

	/* determine source and sink buffer elements */
	if (params->direction == SOF_IPC_STREAM_PLAYBACK) {
		config->direction = SOF_DMA_DIR_HMEM_TO_LMEM;
		hd->source = &hd->host;
		hd->sink = &hd->local;
	} else {
		config->direction = SOF_DMA_DIR_LMEM_TO_HMEM;
		hd->source = &hd->local;
		hd->sink = &hd->host;
	}

	/* TODO: should be taken from DMA */
	if (hd->host.elem_array.count) {
		period_bytes *= period_count;
		period_count = 1;
	}

	/* calculate DMA buffer size */
	round_up_size = (params->frame_fmt == SOF_IPC_FRAME_S24_3LE) ? (3 * align) : align;
	buffer_size = ROUND_UP(period_bytes, round_up_size) * period_count;
	buffer_size_preferred = buffer_size;
	if (hd->ipc_host.dma_buffer_size != 0)
		buffer_size_preferred = ROUND_UP(hd->ipc_host.dma_buffer_size, buffer_size);

	/* Keep deep buffers within the 16-bit HDA DGMBS limit and whole allocation units. */
	if (hd->dma->plat_data.caps & SOF_DMA_CAP_HDA) {
		uint32_t max_buffer_size = ROUND_DOWN(UINT16_MAX, buffer_size);

		if (!max_buffer_size) {
			LOG_ERR_COMP(dev, "HDA DMA minimum buffer size %u exceeds 16-bit limit",
				 buffer_size);
			return -EINVAL;
		}
		buffer_size_preferred = MIN(buffer_size_preferred, max_buffer_size);
	}

	/* alloc DMA buffer or change its size if exists */
	/*
	 * Host DMA buffer cannot be shared. So we actually don't need to lock,
	 * but we have to write back caches after we finish anywae
	 */
	if (hd->dma_buffer) {
		err = buffer_set_size_range(hd->dma_buffer, buffer_size_preferred, buffer_size,
					    addr_align);
		if (err < 0) {
			LOG_ERR_COMP(dev, "buffer_set_size() failed, buffer_size = %u",
				 buffer_size);
			return err;
		}
	} else {
		/* allocate not shared buffer */
		hd->dma_buffer = buffer_alloc_range(&hd->alloc_ctx, buffer_size_preferred, buffer_size,
						    SOF_MEM_FLAG_USER | SOF_MEM_FLAG_DMA,
						    addr_align, BUFFER_USAGE_NOT_SHARED);
		if (!hd->dma_buffer) {
			LOG_ERR_COMP(dev, "failed to alloc dma buffer");
			return -ENOMEM;
		}

		buffer_set_params(hd->dma_buffer, params, BUFFER_UPDATE_FORCE);

		/* set processing function */
		if (params->direction == SOF_IPC_STREAM_CAPTURE)
			hd->process = pcm_get_conversion_function(
				audio_stream_get_frm_fmt(&hd->local_buffer->stream),
				audio_stream_get_frm_fmt(&hd->dma_buffer->stream));
		else
			hd->process = pcm_get_conversion_function(
				audio_stream_get_frm_fmt(&hd->dma_buffer->stream),
				audio_stream_get_frm_fmt(&hd->local_buffer->stream));

		config->src_width = audio_stream_sample_bytes(&hd->dma_buffer->stream);
		config->dest_width = config->src_width;
		hd->dma_buffer_size = audio_stream_get_size(&hd->dma_buffer->stream);
	}
	buffer_size = audio_stream_get_size(&hd->dma_buffer->stream);

	/* create SG DMA elems for local DMA buffer */
	err = create_local_elems(hd, dev, period_count, buffer_size / period_count,
				 params->direction);
	if (err < 0)
		return err;

	/* set up DMA configuration - copy in sample bytes. */
	config->cyclic = 0;
	config->irq_disabled = pipeline_is_timer_driven(dev->pipeline);
	config->is_scheduling_source = is_scheduling_source;
	config->period = dev->pipeline->period;

	host_elements_reset(hd, params->direction);

	hd->stream_tag -= 1;
	uint32_t hda_chan = hd->stream_tag;
	/* get DMA channel from DMAC
	 * note: stream_tag is ignored by dw-dma
	 */
	hd->chan_index = sof_dma_request_channel(hd->dma, hda_chan);
	if (hd->chan_index < 0) {
		LOG_ERR_COMP(dev, "requested channel %d is busy", hda_chan);
		return -ENODEV;
	}

	uint32_t buffer_addr = 0;
	uint32_t buffer_bytes = 0;
	uint32_t addr;

	memset(dma_cfg, 0, sizeof(*dma_cfg));

	dma_block_cfg = sof_heap_alloc(hd->alloc_ctx.heap, SOF_MEM_FLAG_USER,
				       sizeof(*dma_block_cfg), 0);

	if (!dma_block_cfg) {
		LOG_ERR_COMP(dev, "dma_block_config allocation failed");
		err = -ENOMEM;
		goto err_release_channel;
	}

	memset(dma_block_cfg, 0, sizeof(*dma_block_cfg));

	dma_cfg->block_count = 1;
	dma_cfg->source_data_size = config->src_width;
	dma_cfg->dest_data_size = config->dest_width;
	dma_cfg->head_block  = dma_block_cfg;

	for (i = 0; i < config->elem_array.count; i++) {
		sg_elem = config->elem_array.elems + i;

		if (config->direction == SOF_DMA_DIR_HMEM_TO_LMEM ||
		    config->direction == SOF_DMA_DIR_DEV_TO_MEM)
			addr = sg_elem->dest;
		else
			addr = sg_elem->src;

		buffer_bytes += sg_elem->size;

		if (buffer_addr == 0)
			buffer_addr = addr;
	}

	dma_block_cfg->block_size = buffer_bytes;

	switch (config->direction) {
	case SOF_DMA_DIR_LMEM_TO_HMEM:
		dma_cfg->channel_direction = MEMORY_TO_HOST;
		dma_block_cfg->source_address = buffer_addr;
		dma_block_cfg->dest_address = hd->config.elem_array.elems[0].dest;
		break;
	case SOF_DMA_DIR_HMEM_TO_LMEM:
		dma_cfg->channel_direction = HOST_TO_MEMORY;
		dma_block_cfg->dest_address = buffer_addr;
		dma_block_cfg->source_address = hd->config.elem_array.elems[0].src;
		break;
	}

	err = sof_dma_config(hd->dma, hd->chan_index, dma_cfg);
	if (err < 0) {
		LOG_ERR_COMP(dev, "dma_config() failed");
		goto err_free_block_cfg;
	}

	err = sof_dma_get_attribute(hd->dma, DMA_ATTR_COPY_ALIGNMENT,
				    &hd->dma_copy_align);

	if (err < 0) {
		LOG_ERR_COMP(dev, "dma_get_attribute() failed");
		goto err_free_block_cfg;
	}

	/* minimal copied data shouldn't be less than alignment */
	if (params->frame_fmt != SOF_IPC_FRAME_S24_3LE)
		hd->period_bytes = ROUND_UP(period_bytes, hd->dma_copy_align);
	else
		hd->period_bytes = period_bytes;

	/* set copy function */
	hd->copy = hd->copy_type == COMP_COPY_ONE_SHOT ? host_copy_one_shot :
		host_copy_normal;

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	if (!hd->io_perf_host_byte_count) {
		/* On the Host side, unlike the DAI side, the port direction values (INPUT/OUTPUT)
		 * match the stream direction enum values (CAPTURE/PLAYBACK), so we can directly
		 * use params->direction here.
		 */
		struct io_perf_data_item init_data = {
			IO_PERF_HDA_ID,
			hd->chan_index,
			params->direction,
			IO_PERF_POWERED_UP_ENABLED,
			IO_PERF_D0IX_POWER_MODE,
			0, 0, 0
		};
		io_perf_monitor_init_data(&hd->io_perf_host_byte_count, &init_data);
	}
#endif
	telemetry_register_host(hd, dev);

	return 0;

err_free_block_cfg:
	dma_cfg->head_block = NULL;
	sof_heap_free(hd->alloc_ctx.heap, dma_block_cfg);
err_release_channel:
	sof_dma_release_channel(hd->dma, hd->chan_index);
	hd->chan_index = -EINVAL;

	return err;
}

#if CONFIG_IPC_MAJOR_3
static int host_params(struct comp_dev *dev,
		       struct sof_ipc_stream_params *params)
{
	struct host_data *hd = comp_get_drvdata(dev);
	int err;

	LOG_DBG_COMP(dev, "entry");

	err = host_verify_params(dev, params);
	if (err < 0) {
		LOG_ERR_COMP(dev, "pcm params verification failed.");
		return err;
	}

	return host_common_params(hd, dev, params, NULL);
}
#endif

int host_common_prepare(struct host_data *hd)
{
	buffer_zero(hd->dma_buffer);
	telemetry_update_host_hot(hd, NULL);
	return 0;
}

#if CONFIG_IPC_MAJOR_3
static int host_prepare(struct comp_dev *dev)
{
	struct host_data *hd = comp_get_drvdata(dev);
	int ret;

	LOG_DBG_COMP(dev, "entry");

	ret = comp_set_state(dev, COMP_TRIGGER_PREPARE);
	if (ret < 0)
		return ret;

	if (ret == COMP_STATUS_STATE_ALREADY_SET)
		return PPL_STATUS_PATH_STOP;

	return host_common_prepare(hd);
}

static int host_position(struct comp_dev *dev,
			 struct sof_ipc_stream_posn *posn)
{
	struct host_data *hd = comp_get_drvdata(dev);

	/* TODO: improve accuracy by adding current DMA position */
	posn->host_posn = hd->local_pos;

	return 0;
}
#endif

void host_common_reset(struct host_data *hd, uint16_t state)
{
	if (hd->chan_index >= 0) {
		sof_dma_stop(hd->dma, hd->chan_index);
		sof_dma_release_channel(hd->dma, hd->chan_index);
		hd->chan_index = -EINVAL;
	}

	/* free all DMA elements */
	dma_sg_free(hd->alloc_ctx.heap, &hd->host.elem_array);
	dma_sg_free(hd->alloc_ctx.heap, &hd->local.elem_array);
	dma_sg_free(hd->alloc_ctx.heap, &hd->config.elem_array);

	/* free DMA buffer */
	if (hd->dma_buffer) {
		buffer_free(hd->dma_buffer);
		hd->dma_buffer = NULL;
	}

	/* free DMA block configuration */
	if (hd->z_config.head_block)
		sof_heap_free(hd->alloc_ctx.heap, hd->z_config.head_block);

	/* reset buffer pointers */
	hd->local_pos = 0;
#if CONFIG_HOST_DMA_IPC_POSITION_UPDATES
	hd->report_pos = 0;
#endif
	hd->total_data_processed = 0;
	hd->drain_bytes = 0;

	hd->copy_type = COMP_COPY_NORMAL;
	hd->source = NULL;
	hd->sink = NULL;
	telemetry_update_host_hot(hd, NULL);
}

#if CONFIG_IPC_MAJOR_3
static int host_reset(struct comp_dev *dev)
{
	struct host_data *hd = comp_get_drvdata(dev);

	LOG_DBG_COMP(dev, "entry");

	host_common_reset(hd, dev->state);
	dev->state = COMP_STATE_READY;

	return 0;
}

static int host_copy(struct comp_dev *dev)
{
	struct host_data *hd = comp_get_drvdata(dev);

	if (dev->state != COMP_STATE_ACTIVE)
		return 0;

	return host_common_copy(hd, dev, host_dma_cb);
}

__cold static int host_get_attribute(struct comp_dev *dev, uint32_t type,
				     void *value)
{
	struct host_data *hd = comp_get_drvdata(dev);

	assert_can_be_cold();

	switch (type) {
	case COMP_ATTR_COPY_TYPE:
		*(enum comp_copy_type *)value = hd->copy_type;
		break;
	case COMP_ATTR_COPY_DIR:
		*(uint32_t *)value = hd->ipc_host.direction;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

__cold static int host_set_attribute(struct comp_dev *dev, uint32_t type,
				     void *value)
{
	struct host_data *hd = comp_get_drvdata(dev);

	assert_can_be_cold();

	switch (type) {
	case COMP_ATTR_COPY_TYPE:
		hd->copy_type = *(enum comp_copy_type *)value;
		break;
	case COMP_ATTR_HOST_BUFFER:
		hd->host.elem_array = *(struct dma_sg_elem_array *)value;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static uint64_t host_get_processed_data(struct comp_dev *dev, uint32_t stream_no, bool input)
{
	struct host_data *hd = comp_get_drvdata(dev);
	uint64_t ret = 0;
	bool source = dev->direction == SOF_IPC_STREAM_PLAYBACK;

	/* Return value only if direction and stream number match.
	 * The host supports only one stream.
	 */
	if (stream_no == 0 && source == input)
		ret = hd->total_data_processed;

	return ret;
}

/* unused with Zephyr, generates no output */

static const struct comp_driver comp_host = {
	.type	= SOF_COMP_HOST,
	.uid	= SOF_RT_UUID(host_uuid),
	.ops	= {
		.create				= host_new,
		.free				= host_free,
		.params				= host_params,
		.reset				= host_reset,
		.trigger			= host_trigger,
		.copy				= host_copy,
		.prepare			= host_prepare,
		.position			= host_position,
		.get_attribute			= host_get_attribute,
		.set_attribute			= host_set_attribute,
		.get_total_data_processed	= host_get_processed_data,
	},
};

static struct comp_driver_info comp_host_info = {
	.drv = &comp_host,
};

UT_STATIC int sys_comp_host_init(void)
{
	return comp_register(&comp_host_info);
}

DECLARE_MODULE(sys_comp_host_init);
SOF_MODULE_INIT(host, sys_comp_host_init);
#endif
