// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation. All rights reserved.

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/component.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/ipc-config.h>
#include <sof/audio/kpb.h>
#include <sof/ipc/msg.h>
#include <sof/lib/memory.h>
#include <sof/lib/uuid.h>
#include <sof/math/numbers.h>
#include <sof/trace/trace.h>
#include <ipc/control.h>
#include <ipc/stream.h>
#include <ipc/topology.h>
#include <module/module/llext.h>
#include <rtos/cache.h>
#include <rtos/init.h>
#include <rtos/panic.h>
#include <rtos/string.h>
#include <sof/common.h>
#include <sof/list.h>
#include <sof/platform.h>
#include <sof/ut.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <ipc4/base-config.h>
#include <ipc4/header.h>
#include <ipc4/module.h>
#include <ipc4/notification.h>
#include <kernel/abi.h>
#include <kernel/header.h>

#include <sof/audio/mfcc/mfcc_comp.h>
#include <user/mww.h>
#include "mww_model.h"

#include <stdarg.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* TFLM error strings land here. Route to printk/mtrace so AllocateTensors()
 * and Invoke() failures print their real reason instead of vanishing.
 */
void DebugLog(const char *format, va_list args)
{
	vprintk(format, args);
}

int DebugVsnprintf(char *buffer, size_t buf_size, const char *format,
		   va_list vlist)
{
	return vsnprintk(buffer, buf_size, format, vlist);
}

void __assert_func(const char *file, int line, const char *func,
		   const char *failedexpr)
{
	(void)file;
	(void)line;
	(void)func;
	(void)failedexpr;
	sof_panic(0);
}

#include <sof/lib/notifier.h>
#include <sof/audio/wov_arbiter.h>

#if CONFIG_AMS
#include <sof/lib/ams.h>
#include <sof/lib/ams_msg.h>
#include <ipc4/ams_helpers.h>
#endif

/* int8 Mel features from MFCC (PCAN): 24-byte header + 40 mel bins * 1 byte */
#define MWW_HOP_BYTES (sizeof(struct mfcc_data_header) + MWW_FEATURE_SIZE * sizeof(int8_t))

/* Pre-roll history in ms that KPB drains to host on wake-word trigger. */
#define MWW_KPB_DRAIN_REQ_MS 2000

/* MFCC delivers one hop every 10 ms; MWW processes 3 hops per inference. */
#define MWW_MFCC_HOP_MS 10

/* Detect when the average probability of the last MWW_DETECT_AVG_LEN inferences
 * reaches the threshold; single inferences fluctuate strongly during a keyword.
 * These are the defaults for models without struct sof_mww_model_hdr.
 */
#define MWW_DETECT_THRESHOLD_Q8 128 /* 0.5 */
#define MWW_DETECT_AVG_LEN 4
#define MWW_DETECT_AVG_MAX 16

/* The tune scripts write a 64-byte header, which keeps the model 16-byte aligned */
STATIC_ASSERT(sizeof(struct sof_mww_model_hdr) == 64, mww_model_hdr_size);
STATIC_ASSERT(SOF_MWW_MODEL_NAME_LEN == MWW_MODEL_NAME_LEN, mww_model_name_len);

/** Number of startup inferences before triggers are enabled (1.5 s). The model
 *  state starts zeroed and can drive the output high until the 149-hop receptive
 *  field (50 inferences of 3 hops) is filled with real features. The warmup
 *  outputs are not added to the probability history.
 */
#define MWW_WARMUP_INFERENCES 50

/** VAD speech activity hold window in hops (100 hops @ 10 ms = 1000 ms = 1.0 s).
 *  Keeps detection active across unvoiced keyword segments and brief speech pauses.
 */
#define MWW_VAD_HOLD_HOPS 100

/* Hop interval for live scoring kcontrol updates (50 hops @ 10ms = 500 ms = 2 Hz). */
#define MWW_SCORE_UPDATE_HOPS 50

/* Fake wake timer delay when wovdebug kcontrol is armed (default 5000 ms = 5 sec). */
#if CONFIG_COMP_MWW_FAKE_WAKE_MS > 0
#define MWW_FAKE_WAKE_DELAY_MS CONFIG_COMP_MWW_FAKE_WAKE_MS
#else
#define MWW_FAKE_WAKE_DELAY_MS 5000
#endif

SOF_DEFINE_REG_UUID(mww);
LOG_MODULE_REGISTER(mww, CONFIG_SOF_LOG_LEVEL);
#if CONFIG_COMP_MWW_MODULE
EXPORT_SYMBOL(mww_uuid);
EXPORT_SYMBOL(log_const_mww);
#endif

#if CONFIG_AMS
/* Key-phrase detected message, shared with src/samples/audio/detect_test.c
 * and consumed by kpb.c's AMS-consumer branch -- no kpb.c changes needed.
 */
static const ams_uuid_t ams_kpd_msg_uuid = AMS_KPD_MSG_UUID;
#endif

struct mww_comp_data {
	struct comp_data_blob_handler *model_handler;
	struct mww_classify mwc;
	struct kpb_client client_data;
	uint32_t drain_req_ms;
	uint8_t wov_slot_id;
	bool paused;
#if CONFIG_AMS
	uint32_t kpd_uuid_id;
#else
	struct kpb_event_data event_data;
#endif
	bool initialized;
#if CONFIG_IPC_MAJOR_4
	/* Control notification messages, allocated on first use and reused */
	struct ipc_msg *wovdebug_msg;
	struct ipc_msg *score_msg;
#endif
	int8_t feature_buf[MWW_FEATURE_ELEM_COUNT];
	int feature_slices_filled;

	/* Bitmask of VAD flags for the MWW_FEATURE_SLICE_COUNT frames */
	uint32_t vad_history;
	/** Remaining hops of speech activity hold window */
	uint32_t vad_active_hops;

	/* Hop buffer for assembling contiguous data when circular buffer wraps */
	uint8_t hop_buf[MWW_HOP_BYTES] __aligned(4);

#if CONFIG_COMP_MWW_DEBUG_TRACE
	uint32_t dbg_hop_count;
	uint32_t dbg_active_hops;
	int32_t dbg_max_f_max;
	int32_t dbg_max_energy; /**< Max VAD energy in Q9.23, negative with PCAN */
	int32_t dbg_peak_prob;
#endif

	/* Probabilities (Q0.8) of the last detect_avg_len inferences, circular */
	int32_t prob_hist[MWW_DETECT_AVG_MAX];
	uint32_t prob_hist_idx;
	int32_t detect_threshold_q8;
	int32_t detect_avg_len;

	/* Live scoring tracking (twice a second = 50 hops @ 10ms) */
	int32_t window_peak_prob;
	uint8_t current_score_idx;
	uint8_t last_notified_score_idx;
	uint16_t score_hop_counter;

	/* Telemetry counters */
	uint32_t total_inferences;
	uint32_t vad_gated_inferences;
	uint32_t detections;
	uint32_t kpb_trigger_events;

	/* D0ix power state: true when host is in D0i3 (sleeping), false in D0i0 */
	bool in_d0ix;

	/* wovdebug volatile switch kcontrol and fake wake test timer.
	 * Armed when wovdebug mixer switch is set to 1; fires fake wake
	 * after pipeline is active/triggered, then auto-clears to 0 and
	 * notifies host via ALSA control change event.
	 */
	uint32_t wovdebug;
	uint16_t wovdebug_ctl_id;
	bool fake_wake_armed;
	int64_t fake_wake_deadline_ms;
} __attribute__((aligned(8)));

#if CONFIG_AMS
static int mww_notify_kpb(struct processing_module *mod)
{
	struct mww_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	struct ams_message_payload ams_payload;

	comp_info(dev, "MWW keyword trigger -> notifying KPB to begin draining");

	cd->client_data.r_ptr = NULL;
	cd->client_data.sink = NULL;
	cd->client_data.id = 0; /**< TODO: acquire proper id from kpb */
	cd->client_data.drain_req = cd->drain_req_ms;

	dcache_writeback_region(&cd->client_data, sizeof(cd->client_data));

	ams_helper_prepare_payload(dev, &ams_payload, cd->kpd_uuid_id,
				   (uint8_t *)&cd->client_data,
				   sizeof(struct kpb_client));

	return ams_send(&ams_payload);
}
#else
static int mww_notify_kpb(struct processing_module *mod)
{
	struct mww_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;

	comp_info(dev, "MWW keyword trigger -> notifying KPB to begin draining");

	cd->client_data.r_ptr = NULL;
	cd->client_data.sink = NULL;
	cd->client_data.id = 0;
	cd->client_data.drain_req = cd->drain_req_ms;
	cd->event_data.event_id = KPB_EVENT_BEGIN_DRAINING;
	cd->event_data.client_data = &cd->client_data;

	/* notifier only writes back event_data, not the nested client_data */
	dcache_writeback_region((__sparse_force void __sparse_cache *)&cd->client_data,
				sizeof(cd->client_data));

	notifier_event(dev, NOTIFIER_ID_KPB_CLIENT_EVT,
		       NOTIFIER_TARGET_CORE_ALL_MASK, &cd->event_data,
		       sizeof(cd->event_data));
	return 0;
}
#endif /* CONFIG_AMS */

/* Notifier callback: arbiter is broadcasting a PAUSE or RESUME command. */
static void on_wov_ctrl(void *arg, enum notify_id id, void *data)
{
	struct comp_dev *dev = arg;
	struct processing_module *mod = comp_mod(dev);
	struct mww_comp_data *cd = module_get_private_data(mod);
	const struct wov_ctrl_notif *n = data;

	if (n->cmd == WOV_ARB_CMD_PAUSE) {
		if (n->slot_id != cd->wov_slot_id) {
			comp_info(dev, "mww slot %u: paused (slot %u active)", cd->wov_slot_id, n->slot_id);
			cd->paused = true;
			cd->fake_wake_armed = false;
			cd->wovdebug = 0;
		}
	} else if (n->cmd == WOV_ARB_CMD_RESUME) {
		comp_info(dev, "mww slot %u: resumed by arbiter", cd->wov_slot_id);
		cd->paused = false;
		cd->vad_active_hops = 0;
		memset(cd->prob_hist, 0, sizeof(cd->prob_hist));
		MWW_Reset(&cd->mwc);
	}
}

/* Raise exactly what a real detection raises: drain the KPB history, then tell
 * the arbiter, which notifies the host and pauses the sibling slots. Called
 * directly from mww_set_config() when host triggers test switch kcontrol.
 */
static void mww_fake_wake_fire(struct processing_module *mod, struct comp_dev *dev,
				struct mww_comp_data *cd)
{
	struct wov_detect_notif payload = { .slot_id = cd->wov_slot_id };

	comp_info(dev, "mww slot %u: test trigger wake fired", cd->wov_slot_id);

	cd->paused = false;
	cd->detections++;
	cd->kpb_trigger_events++;
	/* arbiter discards KPB output until a slot is active, so activate it first */
	notifier_event(dev, NOTIFIER_ID_WOV_DETECT, NOTIFIER_TARGET_CORE_ALL_MASK,
		       &payload, sizeof(payload));
	mww_notify_kpb(mod);
}

#if CONFIG_IPC_MAJOR_4
/* Allocate on first use a control change notification for this module */
static struct ipc_msg *mww_ctl_msg_get(const struct comp_dev *dev, struct ipc_msg **msgp,
				       uint32_t param_id)
{
	struct sof_ipc4_notify_module_data *msg_module_data;
	uint32_t data_size = sizeof(struct sof_ipc4_notify_module_data) +
			     sizeof(struct sof_ipc4_control_msg_payload) +
			     sizeof(struct sof_ipc4_ctrl_value_chan);
	struct ipc4_voice_cmd_notification notif;

	if (*msgp)
		return *msgp;

	memset_s(&notif, sizeof(notif), 0, sizeof(notif));
	notif.primary.r.notif_type = SOF_IPC4_MODULE_NOTIFICATION;
	notif.primary.r.type = SOF_IPC4_GLB_NOTIFICATION;
	notif.primary.r.rsp = SOF_IPC4_MESSAGE_DIR_MSG_REQUEST;
	notif.primary.r.msg_tgt = SOF_IPC4_MESSAGE_TARGET_FW_GEN_MSG;

	*msgp = ipc_msg_w_ext_init(NULL, notif.primary.dat, 0, data_size);
	if (!*msgp)
		return NULL;

	msg_module_data = (struct sof_ipc4_notify_module_data *)(*msgp)->tx_data;
	msg_module_data->instance_id = IPC4_INST_ID(dev->ipc_config.id);
	msg_module_data->module_id = IPC4_MOD_ID(dev->ipc_config.id);
	msg_module_data->event_id = SOF_IPC4_NOTIFY_MODULE_EVENTID_ALSA_MAGIC_VAL | param_id;
	msg_module_data->event_data_size = sizeof(struct sof_ipc4_control_msg_payload) +
					   sizeof(struct sof_ipc4_ctrl_value_chan);
	return *msgp;
}

static void mww_notify_wovdebug(const struct comp_dev *dev, struct mww_comp_data *cd, uint32_t val)
{
	struct sof_ipc4_notify_module_data *msg_module_data;
	struct sof_ipc4_control_msg_payload *msg_payload;
	struct ipc_msg *msg;

	msg = mww_ctl_msg_get(dev, &cd->wovdebug_msg, SOF_IPC4_SWITCH_CONTROL_PARAM_ID);
	if (!msg)
		return;

	msg_module_data = (struct sof_ipc4_notify_module_data *)msg->tx_data;
	msg_payload = (struct sof_ipc4_control_msg_payload *)msg_module_data->event_data;
	msg_payload->id = cd->wovdebug_ctl_id;
	msg_payload->num_elems = 1;
	msg_payload->chanv[0].channel = 0;
	msg_payload->chanv[0].value = val;

	ipc_msg_send(msg, NULL, true);
}
#endif

static void on_d0ix_state(void *arg, enum notify_id id, void *data)
{
	struct comp_dev *dev = arg;
	struct processing_module *mod = comp_mod(dev);
	struct mww_comp_data *cd = module_get_private_data(mod);
	const struct d0ix_state_notif *notif = data;

	cd->in_d0ix = notif->entering;
	comp_info(dev, "MWW slot %u: D0ix state %s", cd->wov_slot_id,
		  notif->entering ? "entering (D0i3)" : "exiting (D0i0)");

	if (notif->entering && cd->fake_wake_armed) {
		cd->fake_wake_deadline_ms = k_uptime_get() + MWW_FAKE_WAKE_DELAY_MS;
		comp_info(dev, "MWW slot %u: test trigger re-armed for %d ms from D0i3 entry",
			  cd->wov_slot_id, (int)MWW_FAKE_WAKE_DELAY_MS);
	}
}

__cold static void mww_log_summary_at_shutdown(struct processing_module *mod)
{
	struct mww_comp_data *cd = mod ? module_get_private_data(mod) : NULL;
	struct comp_dev *dev = mod ? mod->dev : NULL;
	char summary_buf[256];

	if (!cd)
		return;

	snprintk(summary_buf, sizeof(summary_buf),
		 "[MWW STREAM SHUTDOWN SUMMARY] Total Inferences=%u | VAD Gated=%u | Detections=%u | KPB Triggers=%u | Arena Used=%zu/%zu B (slot %u)",
		 cd->total_inferences, cd->vad_gated_inferences,
		 cd->detections, cd->kpb_trigger_events,
		 MWW_ArenaUsedBytes(&cd->mwc), MWW_ArenaCapacity(&cd->mwc),
		 cd->wov_slot_id);

	if (dev)
		comp_info(dev, "%s", summary_buf);
	printk("%s\n", summary_buf);

#if CONFIG_COMP_MWW_DEBUG_TRACE
	char stats_buf[256];

	snprintk(stats_buf, sizeof(stats_buf),
		 "[MWW STATS Slot %u] total_hops=%u active_hops=%u max_f_max=%d max_E=%d peak_prob=%d%%",
		 cd->wov_slot_id, cd->dbg_hop_count, cd->dbg_active_hops,
		 cd->dbg_max_f_max, cd->dbg_max_energy, cd->dbg_peak_prob);

	if (dev)
		comp_info(dev, "%s", stats_buf);
	printk("%s\n", stats_buf);
#endif

#if CONFIG_COMP_MWW_PROFILE
	const char *tag;
	uint32_t avg, total = 0, n = 0, k;
	size_t len = 0;
	int i;

	/* Several ops per line, a line per op overflows the mtrace buffer */
	for (i = 0; (k = MWW_ProfileGet(&cd->mwc, i, &tag, &avg)) > 0; i++) {
		n = k;
		total += avg;
		if (!len)
			len = snprintk(summary_buf, sizeof(summary_buf),
				       "[MWW PROFILE Slot %u]", cd->wov_slot_id);
		len += snprintk(summary_buf + len, sizeof(summary_buf) - len,
				" %d:%s=%u", i, tag, avg);
		if ((i % 6) == 5) {
			if (dev)
				comp_info(dev, "%s", summary_buf);
			len = 0;
		}
	}
	if (len && dev)
		comp_info(dev, "%s", summary_buf);
	snprintk(summary_buf, sizeof(summary_buf),
		 "[MWW PROFILE Slot %u] %d ops total avg_ccount=%u over %u inferences",
		 cd->wov_slot_id, i, total, n);
	if (dev)
		comp_info(dev, "%s", summary_buf);
#endif
}

#if CONFIG_IPC_MAJOR_4
static void mww_notify_score(const struct comp_dev *dev, struct mww_comp_data *cd, uint32_t score_idx)
{
	struct sof_ipc4_notify_module_data *msg_module_data;
	struct sof_ipc4_control_msg_payload *msg_payload;
	struct ipc_msg *msg;

	/* Do not send telemetry score notifications to host while host is in D0i3 (suspended),
	 * as any IPC notification would prematurely wake the host up.
	 */
	if (cd->in_d0ix)
		return;

	msg = mww_ctl_msg_get(dev, &cd->score_msg, SOF_IPC4_ENUM_CONTROL_PARAM_ID);
	if (!msg)
		return;

	msg_module_data = (struct sof_ipc4_notify_module_data *)msg->tx_data;
	msg_payload = (struct sof_ipc4_control_msg_payload *)msg_module_data->event_data;
	msg_payload->id = 0; /* Index of the enum control on this widget */
	msg_payload->num_elems = 1;
	msg_payload->chanv[0].channel = 0;
	msg_payload->chanv[0].value = score_idx;

	ipc_msg_send(msg, NULL, false);
}
#endif

__cold static int mww_init(struct processing_module *mod)
{
	struct module_data *md = &mod->priv;
	struct comp_dev *dev = mod->dev;
	struct mww_comp_data *cd;

	assert_can_be_cold();

	comp_info(dev, "entry");

	cd = mod_zalloc(mod, sizeof(*cd));
	if (!cd)
		return -ENOMEM;

	md->private = cd;
	cd->model_handler = mod_data_blob_handler_new(mod);
	if (!cd->model_handler) {
		mod_free(mod, cd);
		return -ENOMEM;
	}

	/* Derive slot_id: e.g. pipeline 101 -> slot 0, 102 -> slot 1, 103 -> slot 2 */
	if (dev->ipc_config.pipeline_id >= 101 && dev->ipc_config.pipeline_id <= 103)
		cd->wov_slot_id = (uint8_t)(dev->ipc_config.pipeline_id - 101);
	else if (dev->ipc_config.pipeline_id >= 111 && dev->ipc_config.pipeline_id <= 113)
		cd->wov_slot_id = (uint8_t)(dev->ipc_config.pipeline_id - 111);
	else
		/* In IPC4, kernel IDA assigns module instance IDs in reverse DAPM
		 * traversal order (mww.103 -> 0, mww.102 -> 1, mww.101 -> 2).
		 * Invert so instance 2 -> slot 0 (Slot 1), instance 1 -> slot 1
		 * (Slot 2), instance 0 -> slot 2 (Slot 3), matching detect_test.c.
		 */
		cd->wov_slot_id = (uint8_t)(2 - (IPC4_INST_ID(dev->ipc_config.id) % 3));

	cd->mwc.slot_id = cd->wov_slot_id;
	cd->paused = false;
	cd->vad_active_hops = 0;
	cd->wovdebug = 0;
	cd->wovdebug_ctl_id = 0;
	cd->fake_wake_armed = false;

	cd->drain_req_ms = MWW_KPB_DRAIN_REQ_MS;
#if CONFIG_COMP_MWW_DEBUG_TRACE
	cd->dbg_hop_count = 0;
	cd->dbg_active_hops = 0;
	cd->dbg_max_f_max = -128;
	cd->dbg_max_energy = INT32_MIN;
	cd->dbg_peak_prob = 0;
#endif
	mod->max_sinks = 0;
	cd->window_peak_prob = 0;
	cd->current_score_idx = 0;
	cd->last_notified_score_idx = 0;
	cd->score_hop_counter = 0;
	cd->detect_threshold_q8 = MWW_DETECT_THRESHOLD_Q8;
	cd->detect_avg_len = MWW_DETECT_AVG_LEN;
#if CONFIG_AMS
	cd->kpd_uuid_id = AMS_INVALID_MSG_TYPE;
#endif

	return 0;
}

/**
 * \brief Validate a model blob and apply its trigger settings.
 *
 * The blob is struct sof_mww_model_hdr followed by the TFLite flatbuffer,
 * or a bare TFLite flatbuffer that uses the default trigger settings.
 *
 * \param[in] mod Module.
 * \param[in] blob Model blob.
 * \param[in] size Blob size in bytes.
 * \param[out] model TFLite flatbuffer in the blob.
 * \param[out] model_size TFLite flatbuffer size in bytes.
 * \return 0 on success, -EINVAL for an invalid or incompatible blob.
 */
static int mww_parse_model(struct processing_module *mod, const uint8_t *blob, size_t size,
			   const uint8_t **model, size_t *model_size)
{
	struct mww_comp_data *cd = module_get_private_data(mod);
	const struct sof_mww_model_hdr *hdr = (const struct sof_mww_model_hdr *)blob;
	struct comp_dev *dev = mod->dev;

	cd->detect_threshold_q8 = MWW_DETECT_THRESHOLD_Q8;
	cd->detect_avg_len = MWW_DETECT_AVG_LEN;

	/* TFLite file identifier is at offset 4 of the flatbuffer */
	if (size >= 8 && !memcmp(blob + 4, "TFL3", 4)) {
		comp_info(dev, "bare TFLite model, size %zu", size);
		*model = blob;
		*model_size = size;
		return 0;
	}

	if (size < sizeof(*hdr) || hdr->magic != SOF_MWW_MODEL_MAGIC ||
	    hdr->version != SOF_MWW_MODEL_VERSION) {
		comp_err(dev, "unknown model blob format, size %zu", size);
		return -EINVAL;
	}

	if (hdr->hdr_size < sizeof(*hdr) || hdr->hdr_size > size ||
	    hdr->model_size > size - hdr->hdr_size) {
		comp_err(dev, "model header size %u or model size %u exceeds blob size %zu",
			 hdr->hdr_size, hdr->model_size, size);
		return -EINVAL;
	}

	if (hdr->num_mels != MWW_FEATURE_SIZE || hdr->hop_ms != MWW_MFCC_HOP_MS ||
	    hdr->slice_hops != MWW_FEATURE_SLICE_COUNT) {
		comp_err(dev, "model features %u mels, %u ms hop, %u hops are not supported",
			 hdr->num_mels, hdr->hop_ms, hdr->slice_hops);
		return -EINVAL;
	}

	if (hdr->threshold_q8 < 1 || hdr->threshold_q8 > 255 ||
	    hdr->avg_len < 1 || hdr->avg_len > MWW_DETECT_AVG_MAX) {
		comp_err(dev, "invalid trigger threshold %d or average length %u",
			 hdr->threshold_q8, hdr->avg_len);
		return -EINVAL;
	}

	if (hdr->arena_size > MWW_ArenaCapacity(&cd->mwc)) {
		comp_err(dev, "model needs %u bytes of arena, have %zu",
			 hdr->arena_size, MWW_ArenaCapacity(&cd->mwc));
		return -EINVAL;
	}

	if (crc32(0, blob + hdr->hdr_size, hdr->model_size) != hdr->model_crc32) {
		comp_err(dev, "model CRC32 mismatch");
		return -EINVAL;
	}

	cd->detect_threshold_q8 = hdr->threshold_q8;
	cd->detect_avg_len = hdr->avg_len;
	*model = blob + hdr->hdr_size;
	*model_size = hdr->model_size;
	comp_info(dev, "model size %u, feature type %u, threshold %d/256, average of %u",
		  hdr->model_size, hdr->feature_type, hdr->threshold_q8, hdr->avg_len);
	return 0;
}

/**
 * \brief Resolve a model selection blob to a built-in model.
 *
 * A selection blob is struct sof_mww_model_hdr with model_size 0. Its name
 * selects the built-in model, so a topology can choose the keyword without
 * the model data.
 *
 * \param[in] mod Module.
 * \param[in,out] blob Control blob, replaced by the built-in model blob.
 * \param[in,out] size Blob size, replaced by the built-in model blob size.
 * \param[out] sel Selection header, or NULL if the blob is not a selection.
 * \return 0 on success, -EINVAL if the selected model is not built in.
 */
static int mww_select_builtin(struct processing_module *mod, const uint8_t **blob,
			      size_t *size, const struct sof_mww_model_hdr **sel)
{
	const struct sof_mww_model_hdr *hdr = (const struct sof_mww_model_hdr *)*blob;
	char name[SOF_MWW_MODEL_NAME_LEN + 1];
	const uint8_t *model;
	size_t model_size;

	*sel = NULL;
	if (*size < sizeof(*hdr) || hdr->magic != SOF_MWW_MODEL_MAGIC ||
	    hdr->version != SOF_MWW_MODEL_VERSION || hdr->model_size)
		return 0;

	memcpy_s(name, sizeof(name), hdr->name, SOF_MWW_MODEL_NAME_LEN);
	name[SOF_MWW_MODEL_NAME_LEN] = '\0';
	model = MWW_GetBuiltinModel(name, &model_size);
	if (!model) {
		comp_err(mod->dev, "model '%s' is not built in", name);
		return -EINVAL;
	}

	comp_info(mod->dev, "MWW: selected built-in model '%s'", name);
	*sel = hdr;
	*blob = model;
	*size = model_size;
	return 0;
}

static int mww_prepare(struct processing_module *mod,
		       struct sof_source **sources, int num_of_sources,
		       struct sof_sink **sinks, int num_of_sinks)
{
	struct mww_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	int ret;

	comp_dbg(dev, "entry slot %u", cd->wov_slot_id);

	/* Sink carries feature frames, so module_adapter can't derive the DP period. */
	dev->period = MWW_MFCC_HOP_MS * 1000;

	if (!cd->initialized) {
		const struct sof_mww_model_hdr *sel = NULL;
		const uint8_t *model_ptr = NULL;
		const uint8_t *tflite;
		size_t blob_size = 0;
		size_t tflite_size;

		model_ptr = comp_get_data_blob(cd->model_handler, &blob_size, NULL);
		if (model_ptr && blob_size > 0) {
			/* If packed behind a struct sof_abi_hdr ('SOF4' / 32 bytes), skip the header */
			if (blob_size >= sizeof(struct sof_abi_hdr)) {
				const struct sof_abi_hdr *hdr = (const struct sof_abi_hdr *)model_ptr;

				if (hdr->magic == SOF_IPC4_ABI_MAGIC || hdr->magic == SOF_ABI_MAGIC) {
					size_t max_len = blob_size - sizeof(struct sof_abi_hdr);
					size_t payload_len = hdr->size ? hdr->size : max_len;

					if (payload_len > max_len) {
						comp_err(dev, "ABI header size %zu exceeds blob payload %zu",
							 payload_len, max_len);
						return -EINVAL;
					}
					model_ptr += sizeof(struct sof_abi_hdr);
					blob_size = payload_len;
				}
			}
			ret = mww_select_builtin(mod, &model_ptr, &blob_size, &sel);
			if (ret < 0)
				return ret;
			if (!sel)
				comp_info(dev, "MWW: loaded model from control blob, size=%zu",
					  blob_size);
		} else {
			model_ptr = MWW_GetDefaultModel(cd->mwc.slot_id, &blob_size);
			if (!model_ptr) {
				comp_err(dev, "no built-in model");
				return -EINVAL;
			}
		}

		ret = mww_parse_model(mod, model_ptr, blob_size, &tflite, &tflite_size);
		if (ret < 0)
			return ret;

		/* Non-zero trigger settings of a selection override the built-in ones */
		if (sel) {
			if (sel->threshold_q8 >= 1 && sel->threshold_q8 <= 255)
				cd->detect_threshold_q8 = sel->threshold_q8;
			if (sel->avg_len >= 1 && sel->avg_len <= MWW_DETECT_AVG_MAX)
				cd->detect_avg_len = sel->avg_len;
			comp_info(dev, "MWW: trigger threshold %d/256, average of %d",
				  cd->detect_threshold_q8, cd->detect_avg_len);
		}

		ret = MWW_SetModel(&cd->mwc, tflite, tflite_size);
		if (ret < 0) {
			comp_err(dev, "MWW_SetModel failed: %d (%s)", ret, cd->mwc.error);
			return ret;
		}

		ret = MWW_InitOps(&cd->mwc);
		if (ret < 0) {
			comp_err(dev, "MWW_InitOps failed: %d (%s)", ret, cd->mwc.error);
			return ret;
		}

#if CONFIG_AMS
		/* Register KD as AMS producer */
		ret = ams_helper_register_producer(dev, &cd->kpd_uuid_id, ams_kpd_msg_uuid);
		if (ret)
			return ret;
#endif

		notifier_register(dev, NULL, NOTIFIER_ID_WOV_CTRL, on_wov_ctrl, 0);
		notifier_register(dev, NULL, NOTIFIER_ID_D0IX_STATE, on_d0ix_state, 0);
		cd->initialized = true;
		comp_info(dev, "MWW slot %u model initialized: arena_used=%zu / capacity=%zu bytes",
			  cd->wov_slot_id, MWW_ArenaUsedBytes(&cd->mwc), MWW_ArenaCapacity(&cd->mwc));
	}

	if (cd->fake_wake_armed) {
		cd->fake_wake_deadline_ms = k_uptime_get() + MWW_FAKE_WAKE_DELAY_MS;
		comp_info(dev, "MWW slot %u: test trigger armed, delay %d ms from prepare",
			  cd->wov_slot_id, (int)MWW_FAKE_WAKE_DELAY_MS);
	} else {
		cd->wovdebug = 0;
		cd->fake_wake_armed = false;
	}

	cd->feature_slices_filled = 0;
	cd->vad_history = 0;
	cd->vad_active_hops = 0;
	memset(cd->prob_hist, 0, sizeof(cd->prob_hist));

	return 0;
}

static int mww_process(struct processing_module *mod,
		       struct sof_source **sources, int num_of_sources,
		       struct sof_sink **sinks, int num_of_sinks)
{
	struct mww_comp_data *cd = module_get_private_data(mod);
	struct comp_dev *dev = mod->dev;
	size_t bytes_to_process;
	const void *data_ptr, *buf_start;
	size_t buf_size;
	int ret = 0;

	if (!cd->initialized) {
		size_t avail = source_get_data_available(sources[0]);

		if (avail > 0) {
			const void *dp, *bs;
			size_t bsz;

			if (source_get_data(sources[0], avail, &dp, &bs, &bsz) == 0)
				source_release_data(sources[0], avail);
		}
		return 0;
	}

	if (cd->fake_wake_armed && !cd->paused && k_uptime_get() >= cd->fake_wake_deadline_ms) {
		comp_info(dev, "MWW slot %u: test trigger timer expired (%d ms), firing detection",
			  cd->wov_slot_id, (int)MWW_FAKE_WAKE_DELAY_MS);
		cd->fake_wake_armed = false;
		cd->wovdebug = 0;
		mww_fake_wake_fire(mod, dev, cd);
#if CONFIG_IPC_MAJOR_4
		mww_notify_wovdebug(dev, cd, 0);
#endif
	}

	if (cd->paused) {
		cd->window_peak_prob = 0;
		cd->score_hop_counter = 0;
		if (cd->current_score_idx != 0) {
			cd->current_score_idx = 0;
			cd->last_notified_score_idx = 0;
#if CONFIG_IPC_MAJOR_4
			mww_notify_score(dev, cd, 0);
#endif
		}
		size_t avail = source_get_data_available(sources[0]);

		if (avail > 0) {
			const void *dp, *bs;
			size_t bsz;

			if (source_get_data(sources[0], avail, &dp, &bs, &bsz) == 0)
				source_release_data(sources[0], avail);
		}
		return 0;
	}

	bytes_to_process = source_get_data_available(sources[0]);

	while (bytes_to_process >= MWW_HOP_BYTES) {
		const struct mfcc_data_header *hdr;
		const uint8_t *hop_src;
		size_t bytes_to_end;
		int8_t *slice;
		int i;

		ret = source_get_data(sources[0], MWW_HOP_BYTES,
				      &data_ptr, &buf_start, &buf_size);
		if (ret != 0 || !data_ptr)
			break;

		/* Assemble hop into contiguous memory if it wraps across the ring buffer boundary */
		bytes_to_end = (const uint8_t *)buf_start + buf_size - (const uint8_t *)data_ptr;
		if (bytes_to_end >= MWW_HOP_BYTES) {
			hop_src = (const uint8_t *)data_ptr;
		} else {
			memcpy(cd->hop_buf, data_ptr, bytes_to_end);
			memcpy(cd->hop_buf + bytes_to_end, buf_start, MWW_HOP_BYTES - bytes_to_end);
			hop_src = cd->hop_buf;
		}

		hdr = (const struct mfcc_data_header *)hop_src;
		slice = &cd->feature_buf[cd->feature_slices_filled * MWW_FEATURE_SIZE];

		/* Update VAD history bitmask across MWW_FEATURE_SLICE_COUNT slices */
		cd->vad_history = ((cd->vad_history << 1) | (hdr->vad_flag ? 1U : 0U)) &
				  ((1U << MWW_FEATURE_SLICE_COUNT) - 1);

		if (hdr->vad_flag)
			cd->vad_active_hops = MWW_VAD_HOLD_HOPS;
		else if (cd->vad_active_hops > 0)
			cd->vad_active_hops--;

		/* MFCC has already normalized and quantized Mel energies to int8_t. */
		memcpy(slice, hop_src + sizeof(struct mfcc_data_header), MWW_FEATURE_SIZE);

#if CONFIG_COMP_MWW_DEBUG_TRACE
		{
			int8_t f_min = slice[0], f_max = slice[0];

			cd->dbg_hop_count++;
			for (i = 1; i < MWW_FEATURE_SIZE; i++) {
				if (slice[i] < f_min) f_min = slice[i];
				if (slice[i] > f_max) f_max = slice[i];
			}

			if (f_max > cd->dbg_max_f_max)
				cd->dbg_max_f_max = f_max;
			if ((int32_t)hdr->energy > cd->dbg_max_energy)
				cd->dbg_max_energy = (int32_t)hdr->energy;
			if (f_max > -128)
				cd->dbg_active_hops++;

			/* Log every hop while VAD reports speech (or features rise
			 * clearly above the noise floor, f_max > 0) so the keyword
			 * window is captured in full. Otherwise log every 32nd hop
			 * (~3 Hz heartbeat) so mtrace does not overflow during the
			 * long listening period before a keyword.
			 */
			if (hdr->vad_flag || f_max > 0 || (cd->dbg_hop_count % 32) == 1) {
				comp_info(dev, "[MWW DBG hop %u] vad=%d E=%d Ne=%d f_min=%d f_max=%d",
					  cd->dbg_hop_count, (int)hdr->vad_flag,
					  (int)hdr->energy, (int)hdr->noise_energy,
					  f_min, f_max);
			}
		}
#endif

		/* Copy source data to sink so downstream stages keep seeing raw MFCC hops */
		if (num_of_sinks > 0 && sinks[0]) {
			void *snk_ptr, *snk_buf_start;
			size_t snk_buf_size;
			int sret = sink_get_buffer(sinks[0], MWW_HOP_BYTES,
						   &snk_ptr, &snk_buf_start, &snk_buf_size);
			if (sret == 0 && snk_ptr) {
				size_t snk_bytes_to_end = (uint8_t *)snk_buf_start +
							  snk_buf_size - (uint8_t *)snk_ptr;
				if (snk_bytes_to_end >= MWW_HOP_BYTES) {
					memcpy(snk_ptr, hop_src, MWW_HOP_BYTES);
				} else {
					memcpy(snk_ptr, hop_src, snk_bytes_to_end);
					memcpy(snk_buf_start,
					       hop_src + snk_bytes_to_end,
					       MWW_HOP_BYTES - snk_bytes_to_end);
				}
				sink_commit_buffer(sinks[0], MWW_HOP_BYTES);
			}
		}

		source_release_data(sources[0], MWW_HOP_BYTES);
		bytes_to_process -= MWW_HOP_BYTES;
		cd->feature_slices_filled++;

		if (cd->feature_slices_filled >= MWW_FEATURE_SLICE_COUNT) {
			cd->feature_slices_filled = 0;

			cd->total_inferences++;
			cd->mwc.audio_features = cd->feature_buf;
			cd->mwc.audio_data_size = MWW_FEATURE_ELEM_COUNT;

#if CONFIG_COMP_MWW_DEBUG_TRACE
			uint32_t c0 = k_cycle_get_32();
#endif
			ret = MWW_ProcessClassify(&cd->mwc);
#if CONFIG_COMP_MWW_DEBUG_TRACE
			uint32_t c1 = k_cycle_get_32();
#endif
			if (ret < 0) {
				comp_err(dev, "MWW_ProcessClassify failed: %d (%s)",
					 ret, cd->mwc.error);
				continue;
			}

#if CONFIG_COMP_MWW_DEBUG_TRACE
			int prob_pct = (cd->mwc.prob_q8 * 100) >> 8;

			if (prob_pct > cd->dbg_peak_prob)
				cd->dbg_peak_prob = prob_pct;

			/* Log every inference whose window saw VAD speech (vad_history != 0)
			 * or scored above 0, so the keyword window is always captured;
			 * otherwise a ~1 Hz heartbeat keeps mtrace from overflowing.
			 */
			if (cd->vad_history || prob_pct > 0 || (cd->total_inferences % 32) == 1) {
				comp_info(dev, "MWW prob=%d%% raw=%d vadh=0x%x in[0..7]=[%d,%d,%d,%d,%d,%d,%d,%d] (cycles=%u)",
					  prob_pct, (int)cd->mwc.raw_output,
					  cd->vad_history,
					  (int)cd->feature_buf[0], (int)cd->feature_buf[1],
					  (int)cd->feature_buf[2], (int)cd->feature_buf[3],
					  (int)cd->feature_buf[4], (int)cd->feature_buf[5],
					  (int)cd->feature_buf[6], (int)cd->feature_buf[7],
					  c1 - c0);
			}
#endif

			int32_t prob_sum = 0;

			if (!cd->vad_active_hops) {
				cd->prob_hist[cd->prob_hist_idx] = 0;
				cd->prob_hist_idx = (cd->prob_hist_idx + 1) % cd->detect_avg_len;
				if (cd->mwc.prob_q8 >= cd->detect_threshold_q8)
					cd->vad_gated_inferences++;
			} else {
				if (cd->mwc.prob_q8 > cd->window_peak_prob)
					cd->window_peak_prob = cd->mwc.prob_q8;

				cd->prob_hist[cd->prob_hist_idx] =
					cd->total_inferences > MWW_WARMUP_INFERENCES ?
					cd->mwc.prob_q8 : 0;
				cd->prob_hist_idx = (cd->prob_hist_idx + 1) % cd->detect_avg_len;
				for (i = 0; i < cd->detect_avg_len; i++)
					prob_sum += cd->prob_hist[i];

				if (cd->total_inferences > MWW_WARMUP_INFERENCES &&
				    prob_sum >= cd->detect_threshold_q8 * cd->detect_avg_len) {
					cd->detections++;
					comp_info(dev, "MWW keyword detected: avg probability=%d pct (slot %u, total=%u)",
						  (prob_sum * 100) / (256 * cd->detect_avg_len),
						  cd->wov_slot_id, cd->detections);
					cd->kpb_trigger_events++;
					struct wov_detect_notif payload = { .slot_id = cd->wov_slot_id };
					/* activate arbiter before KPB drains, see mww_fake_wake_fire() */
					notifier_event(dev, NOTIFIER_ID_WOV_DETECT,
						       NOTIFIER_TARGET_CORE_ALL_MASK,
						       &payload, sizeof(payload));
					mww_notify_kpb(mod);
					memset(cd->prob_hist, 0, sizeof(cd->prob_hist));
				}
			}
		}

		/* Update scoring kcontrol twice a second (every 50 hops = 500 ms @ 10ms/hop) */
		cd->score_hop_counter++;
		if (cd->score_hop_counter >= MWW_SCORE_UPDATE_HOPS) {
			cd->score_hop_counter = 0;
			uint32_t s_idx = (cd->window_peak_prob * 10 + 128) >> 8;
			if (s_idx > 10)
				s_idx = 10;
			cd->current_score_idx = (uint8_t)s_idx;
			cd->window_peak_prob = 0;

#if CONFIG_IPC_MAJOR_4
			if (!cd->in_d0ix && (cd->current_score_idx != cd->last_notified_score_idx || cd->current_score_idx > 0)) {
				cd->last_notified_score_idx = cd->current_score_idx;
				mww_notify_score(dev, cd, cd->current_score_idx);
			}
#endif
		}
	}

	return ret;
}

static int mww_reset(struct processing_module *mod)
{
	struct mww_comp_data *cd = module_get_private_data(mod);

	comp_dbg(mod->dev, "entry slot %u", cd->wov_slot_id);
	mww_log_summary_at_shutdown(mod);
	cd->fake_wake_armed = false;
	cd->wovdebug = 0;
	cd->feature_slices_filled = 0;
	cd->vad_history = 0;
	cd->vad_active_hops = 0;
	memset(cd->prob_hist, 0, sizeof(cd->prob_hist));
	cd->total_inferences = 0;
	cd->score_hop_counter = 0;
	cd->window_peak_prob = 0;
	cd->current_score_idx = 0;
	cd->last_notified_score_idx = 0;
	cd->in_d0ix = false;
#if CONFIG_COMP_MWW_DEBUG_TRACE
	cd->dbg_hop_count = 0;
	cd->dbg_active_hops = 0;
	cd->dbg_max_f_max = -128;
	cd->dbg_max_energy = INT32_MIN;
	cd->dbg_peak_prob = 0;
#endif
	memset(cd->feature_buf, 0, sizeof(cd->feature_buf));
	MWW_Reset(&cd->mwc);
	return 0;
}

__cold static int mww_free(struct processing_module *mod)
{
	struct mww_comp_data *cd = module_get_private_data(mod);

	assert_can_be_cold();

	comp_dbg(mod->dev, "entry slot %u", cd->wov_slot_id);
	mww_log_summary_at_shutdown(mod);

	notifier_unregister(mod->dev, NULL, NOTIFIER_ID_WOV_CTRL);
	notifier_unregister(mod->dev, NULL, NOTIFIER_ID_D0IX_STATE);

	cd->fake_wake_armed = false;
	cd->wovdebug = 0;

#if CONFIG_AMS
	if (cd->kpd_uuid_id != AMS_INVALID_MSG_TYPE) {
		int ret = ams_helper_unregister_producer(mod->dev, cd->kpd_uuid_id);

		if (ret)
			comp_err(mod->dev, "unregister ams error %d", ret);
	}
#endif

	MWW_Free(&cd->mwc);

#if CONFIG_IPC_MAJOR_4
	ipc_msg_free(cd->wovdebug_msg);
	ipc_msg_free(cd->score_msg);
#endif
	mod_data_blob_handler_free(mod, cd->model_handler);
	mod_free(mod, cd);
	return 0;
}

__cold static int mww_set_config(struct processing_module *mod, uint32_t param_id,
	enum module_cfg_fragment_position pos, uint32_t data_offset_size,
	const uint8_t *fragment, size_t fragment_size, uint8_t *response,
	size_t response_size)
{
	struct mww_comp_data *cd = module_get_private_data(mod);

	switch (param_id) {
	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
		/* Score enum is read-only */
		return 0;
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID: {
		const struct sof_ipc4_control_msg_payload *cp =
			(const struct sof_ipc4_control_msg_payload *)fragment;

		if (fragment_size < sizeof(struct sof_ipc4_control_msg_payload) +
				    sizeof(struct sof_ipc4_ctrl_value_chan)) {
			comp_err(mod->dev, "mww_set_config(): invalid switch payload size %zu",
				 fragment_size);
			return -EINVAL;
		}
		if (cp->num_elems < 1)
			return -EINVAL;

		cd->wovdebug_ctl_id = cp->id;
		if (cp->chanv[0].value != 0) {
			cd->wovdebug = 1;
			cd->fake_wake_armed = true;
			cd->fake_wake_deadline_ms = k_uptime_get() + MWW_FAKE_WAKE_DELAY_MS;
			comp_info(mod->dev, "MWW slot %u: test trigger switch activated, armed for %d ms delay",
				  cd->wov_slot_id, (int)MWW_FAKE_WAKE_DELAY_MS);
		} else {
			cd->wovdebug = 0;
			cd->fake_wake_armed = false;
			comp_info(mod->dev, "MWW slot %u: wovdebug disabled", cd->wov_slot_id);
		}
		return 0;
	}
	default:
		if (mod->dev->state != COMP_STATE_INIT && mod->dev->state != COMP_STATE_READY) {
			comp_warn(mod->dev, "mww_set_config(): model update ignored while not idle (state %d)",
				  mod->dev->state);
			return 0;
		}

		return comp_data_blob_set(cd->model_handler, pos, data_offset_size,
					  fragment, fragment_size);
	}
}

__cold static int mww_get_config(struct processing_module *mod,
				  uint32_t config_id, uint32_t *data_offset_size,
				  uint8_t *fragment, size_t fragment_size)
{
	struct sof_ipc_ctrl_data *cdata = (struct sof_ipc_ctrl_data *)fragment;
	struct mww_comp_data *cd = module_get_private_data(mod);
	struct sof_ipc4_control_msg_payload *ctl;

	switch (config_id) {
	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
		ctl = (struct sof_ipc4_control_msg_payload *)fragment;
		if (ctl->id == 0 && ctl->num_elems == 1) {
			ctl->chanv[0].value = cd->current_score_idx;
			*data_offset_size = sizeof(*ctl) + sizeof(ctl->chanv[0]);
			return 0;
		}
		return -EINVAL;
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID: {
		struct sof_ipc4_control_msg_payload *cp =
			(struct sof_ipc4_control_msg_payload *)fragment;
		uint16_t ctl_id = cp->id;
		uint32_t resp_size = sizeof(struct sof_ipc4_control_msg_payload) +
				     sizeof(struct sof_ipc4_ctrl_value_chan);

		if (resp_size > *data_offset_size) {
			comp_err(mod->dev, "wrong switch control response size %u vs %u",
				 resp_size, *data_offset_size);
			return -EINVAL;
		}

		*data_offset_size = resp_size;
		memset_s(cp, resp_size, 0, resp_size);
		cp->id = ctl_id;
		cp->num_elems = 1;
		cp->chanv[0].channel = 0;
		cp->chanv[0].value = cd->wovdebug;
		return 0;
	}
	default:
		return comp_data_blob_get_cmd(cd->model_handler, cdata, fragment_size);
	}
}

static const struct module_interface mww_interface = {
	.init = mww_init,
	.prepare = mww_prepare,
	.process = mww_process,
	.set_configuration = mww_set_config,
	.get_configuration = mww_get_config,
	.reset = mww_reset,
	.free = mww_free
};

/* This controls build of the module. If COMP_MODULE is selected in kconfig
 * this is build as dynamically loadable module.
 */
#if CONFIG_COMP_MWW_MODULE

#include <module/module/api_ver.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest mod_manifest __section(".module") __used =
	SOF_LLEXT_MODULE_MANIFEST("MWW", &mww_interface, 1,
				  SOF_REG_UUID(mww), 40);

SOF_LLEXT_BUILDINFO;

#else

/* Only used for the module adapter trace context, soon to be deprecated */
DECLARE_TR_CTX(mww_tr, SOF_UUID(mww_uuid), LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(mww_interface, mww_uuid, mww_tr);
SOF_MODULE_INIT(mww, sys_comp_module_mww_interface_init);

#endif
