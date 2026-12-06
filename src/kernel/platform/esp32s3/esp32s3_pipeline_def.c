// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026 Sound Open Firmware (SOF) Project
 */

#include <sof/audio/pipeline/static_pipeline.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/component_dai.h>
#include <sof/lib/dai.h>
#include <sof/lib/dai-zephyr.h>
#include <ipc/dai.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dai.h>

/* UUID External Declarations */
#if defined(CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE)
extern const struct sof_uuid ultrasound_tx_uuid;
extern const struct sof_uuid ultrasound_rx_uuid;
#endif
#if defined(CONFIG_COMP_USB_AUDIO) || !defined(CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE)
extern const struct sof_uuid usb_audio_uuid;
#if CONFIG_IPC_MAJOR_4
extern const struct sof_uuid volume4_uuid;
#define volume_uuid volume4_uuid
#else
extern const struct sof_uuid volume_uuid;
#endif
#endif
extern const struct sof_uuid dai_uuid;

/* UAC2 Device Tree Entity IDs */
#define UAC2_STATIC_ENTITY_ID(node) (DT_NODE_CHILD_IDX(node) + 1)
#if DT_NODE_EXISTS(DT_NODELABEL(i2s_fu))
#define PLAYBACK_FU_ID       UAC2_STATIC_ENTITY_ID(DT_NODELABEL(i2s_fu))
#else
#define PLAYBACK_FU_ID       1
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(i2s_in_fu))
#define CAPTURE_FU_ID        UAC2_STATIC_ENTITY_ID(DT_NODELABEL(i2s_in_fu))
#else
#define CAPTURE_FU_ID        2
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(i2s_out_terminal))
#define PLAYBACK_TERM_ID     UAC2_STATIC_ENTITY_ID(DT_NODELABEL(i2s_out_terminal))
#else
#define PLAYBACK_TERM_ID     1
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(i2s_in_terminal))
#define CAPTURE_TERM_ID      UAC2_STATIC_ENTITY_ID(DT_NODELABEL(i2s_in_terminal))
#else
#define CAPTURE_TERM_ID      2
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(us_tx_fu))
#define ULTRASOUND_TX_FU_ID  UAC2_STATIC_ENTITY_ID(DT_NODELABEL(us_tx_fu))
#else
#define ULTRASOUND_TX_FU_ID  0
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(us_rx_fu))
#define ULTRASOUND_RX_FU_ID  UAC2_STATIC_ENTITY_ID(DT_NODELABEL(us_rx_fu))
#else
#define ULTRASOUND_RX_FU_ID  0
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(us_tx_lp_fu))
#define ULTRASOUND_LP_FU_ID  UAC2_STATIC_ENTITY_ID(DT_NODELABEL(us_tx_lp_fu))
#else
#define ULTRASOUND_LP_FU_ID  0
#endif

#if defined(CONFIG_BOARD_ESP32S3_CAM_OV5640_ESP32S3_PROCPU)
#define ESP32S3_I2S_DEFAULT_FORMAT	(SOF_DAI_FMT_I2S | SOF_DAI_FMT_CBC_CFC)
#define ESP32S3_I2S_DEFAULT_MASTER	1
#else
#define ESP32S3_I2S_DEFAULT_FORMAT	SOF_DAI_FMT_I2S
#define ESP32S3_I2S_DEFAULT_MASTER	0
#endif

/* -------------------------------------------------------------------------
 * 1. Component / Module Declarations
 * ------------------------------------------------------------------------- */
#if defined(CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE)
#if defined(CONFIG_COMP_USB_AUDIO)
/*
 * Concurrent UAC2 Speaker Playback + Ultrasonic Gesture & Presence Sensing:
 *   Pipeline 1 (TX): USB_PB (5) -> [buf 1] -> VOL_PB (6) -> [buf 3] ->
 *                    ULTRASOUND_TX (1, additive) -> [buf 4] -> DAI_I2S_PB (2)
 *   Pipeline 2 (RX): DAI_I2S_CAP (3) -> [buf 2] -> ULTRASOUND_RX (4)
 * VOL_PB scales host audio upstream of ULTRASOUND_TX so muting or lowering host
 * playback never disrupts the calibrated ultrasonic carrier or gesture sensing.
 */
static const struct sof_static_comp esp32s3_comps[] = {
	/* --- Playback + Additive Ultrasonic TX Pipeline (Pipeline 1) --- */
	SOF_STATIC_COMP_HOST(
		.id = 5, .pipeline_id = 1, .name = "USB_PB",
		.uuid = &usb_audio_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.usb.terminal_id = PLAYBACK_TERM_ID
	),
	SOF_STATIC_COMP_MODULE(
		.id = 6, .pipeline_id = 1, .name = "VOL_PB",
		.uuid = &volume_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_COMP_MODULE(
		.id = 1, .pipeline_id = 1, .name = "ULTRASOUND_TX",
		.uuid = &ultrasound_tx_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_COMP_DAI(
		.id = 2, .pipeline_id = 1, .name = "DAI_I2S_PB",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),

	/* --- Autonomous Ultrasonic RX Pipeline (Pipeline 2) --- */
	SOF_STATIC_COMP_DAI(
		.id = 3, .pipeline_id = 2, .name = "DAI_I2S_CAP",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),
	SOF_STATIC_COMP_MODULE(
		.id = 4, .pipeline_id = 2, .name = "ULTRASOUND_RX",
		.uuid = &ultrasound_rx_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
};

static const struct sof_static_buffer esp32s3_buffers[] = {
	SOF_STATIC_BUFFER(.id = 1, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 3, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 4, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 2, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
};

static const struct sof_static_route esp32s3_routes[] = {
	/* TX Route: USB_PB (5) -> [1] -> VOL_PB (6) -> [3] -> ULTRASOUND_TX (1) -> [4] -> DAI_I2S_PB (2) */
	SOF_STATIC_ROUTE(.src_comp_id = 5, .buffer_id = 1, .sink_comp_id = 6),
	SOF_STATIC_ROUTE(.src_comp_id = 6, .buffer_id = 3, .sink_comp_id = 1),
	SOF_STATIC_ROUTE(.src_comp_id = 1, .buffer_id = 4, .sink_comp_id = 2),
	/* RX Route: DAI_I2S_CAP (3) -> [2] -> ULTRASOUND_RX (4) */
	SOF_STATIC_ROUTE(.src_comp_id = 3, .buffer_id = 2, .sink_comp_id = 4),
};

static const struct sof_static_pcm esp32s3_pcms[] = {
	SOF_STATIC_PCM(
		.pcm_id = 0,
		.name = "Speaker + Ultrasound TX",
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.pipeline_id = 1,
		.host_comp_id = 5,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_PCM(
		.pcm_id = 1,
		.name = "Ultrasound RX Hostless",
		.direction = SOF_IPC_STREAM_CAPTURE,
		.pipeline_id = 2,
		.host_comp_id = 4,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
};
#else
/*
 * Standalone hostless ultrasonic gesture & presence sensing topology:
 *   Pipeline 1 (TX): ULTRASOUND_TX (1) -> [buf 1] -> DAI_I2S_PB  (2) (ES8311 Speaker)
 *   Pipeline 2 (RX): DAI_I2S_CAP   (3) -> [buf 2] -> ULTRASOUND_RX (4) (ES7210 2x DMIC)
 * Zero host audio streaming; events are signaled over USB HID + CDC-ACM.
 */
static const struct sof_static_comp esp32s3_comps[] = {
	/* --- Autonomous Ultrasonic TX Pipeline (Pipeline 1) --- */
	SOF_STATIC_COMP_MODULE(
		.id = 1, .pipeline_id = 1, .name = "ULTRASOUND_TX",
		.uuid = &ultrasound_tx_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_COMP_DAI(
		.id = 2, .pipeline_id = 1, .name = "DAI_I2S_PB",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),

	/* --- Autonomous Ultrasonic RX Pipeline (Pipeline 2) --- */
	SOF_STATIC_COMP_DAI(
		.id = 3, .pipeline_id = 2, .name = "DAI_I2S_CAP",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),
	SOF_STATIC_COMP_MODULE(
		.id = 4, .pipeline_id = 2, .name = "ULTRASOUND_RX",
		.uuid = &ultrasound_rx_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
};

static const struct sof_static_buffer esp32s3_buffers[] = {
	SOF_STATIC_BUFFER(.id = 1, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 2, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
};

static const struct sof_static_route esp32s3_routes[] = {
	/* TX Route: ULTRASOUND_TX (1) -> [1] -> DAI_I2S_PB (2) */
	SOF_STATIC_ROUTE(.src_comp_id = 1, .buffer_id = 1, .sink_comp_id = 2),
	/* RX Route: DAI_I2S_CAP (3) -> [2] -> ULTRASOUND_RX (4) */
	SOF_STATIC_ROUTE(.src_comp_id = 3, .buffer_id = 2, .sink_comp_id = 4),
};

static const struct sof_static_pcm esp32s3_pcms[] = {
	SOF_STATIC_PCM(
		.pcm_id = 0,
		.name = "Ultrasound TX Hostless",
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.pipeline_id = 1,
		.host_comp_id = 1,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_PCM(
		.pcm_id = 1,
		.name = "Ultrasound RX Hostless",
		.direction = SOF_IPC_STREAM_CAPTURE,
		.pipeline_id = 2,
		.host_comp_id = 4,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
};
#endif /* CONFIG_COMP_USB_AUDIO */

#if DT_HAS_COMPAT_STATUS_OKAY(sof_ultrasound_config)
#define US_DT_NODE			DT_COMPAT_GET_ANY_STATUS_OKAY(sof_ultrasound_config)
#define US_DT_TX_ENABLE_DEF		(DT_PROP_OR(US_DT_NODE, tx_mode, 1) != 0 ? 1 : 0)
#define US_DT_TX_LP_DEF			(DT_PROP_OR(US_DT_NODE, tx_duty_period_ms, 0) > 0 ? 1 : 0)
#define US_DT_TX_AMP_DEF		DT_PROP_OR(US_DT_NODE, tx_amplitude_q31, 270349788)
#define US_DT_RX_ENABLE_DEF		(DT_PROP_OR(US_DT_NODE, rx_enable, 1) != 0 ? 1 : 0)
#else
#define US_DT_TX_ENABLE_DEF		1
#define US_DT_TX_LP_DEF			0
#define US_DT_TX_AMP_DEF		270349788
#define US_DT_RX_ENABLE_DEF		1
#endif

static const struct sof_static_kcontrol esp32s3_controls[] = {
	SOF_STATIC_KCONTROL_SWITCH(
		.id = 1, .name = "Ultrasound TX Enable",
		.target_comp_id = 1, .def = US_DT_TX_ENABLE_DEF, .channels = 1,
		.uac2_entity_id = ULTRASOUND_TX_FU_ID
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 2, .name = "Ultrasound TX Low Power",
		.target_comp_id = 1, .min = 0, .max = 1, .def = US_DT_TX_LP_DEF, .channels = 1,
		.uac2_entity_id = ULTRASOUND_LP_FU_ID
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 3, .name = "I2S Clock Mode",
		.target_comp_id = 0, .min = 0, .max = 1,
		.def = ESP32S3_I2S_DEFAULT_MASTER, .channels = 1
	),
	SOF_STATIC_KCONTROL_SWITCH(
		.id = 4, .name = "Ultrasound RX Enable",
		.target_comp_id = 4, .def = US_DT_RX_ENABLE_DEF, .channels = 1,
		.uac2_entity_id = ULTRASOUND_RX_FU_ID
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 5, .name = "Ultrasound RX Diag",
		.target_comp_id = 4, .min = 0, .max = 2, .def = 0, .channels = 1
	),
	SOF_STATIC_KCONTROL_VOLUME(
		.id = 6, .name = "Ultrasound TX Amplitude",
		.target_comp_id = 1,
		.min = 0, .max = INT32_MAX, .def = US_DT_TX_AMP_DEF, .channels = 2,
		.uac2_entity_id = 0
	),
#if defined(CONFIG_COMP_USB_AUDIO)
	SOF_STATIC_KCONTROL_VOLUME(
		.id = 7, .name = "Master Playback Volume",
		.target_comp_id = 6,
		.min = 0, .max = INT32_MAX, .def = INT32_MAX, .channels = 2,
		.uac2_entity_id = PLAYBACK_FU_ID
	),
#endif
};
#else
static const struct sof_static_comp esp32s3_comps[] = {
	/* --- Playback Pipeline (Pipeline 1) --- */
	SOF_STATIC_COMP_HOST(
		.id = 1, .pipeline_id = 1, .name = "USB_PB",
		.uuid = &usb_audio_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.usb.terminal_id = PLAYBACK_TERM_ID
	),
	SOF_STATIC_COMP_MODULE(
		.id = 2, .pipeline_id = 1, .name = "VOL_PB",
		.uuid = &volume_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_COMP_DAI(
		.id = 3, .pipeline_id = 1, .name = "DAI_I2S_PB",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_PLAYBACK,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),

	/* --- Capture Pipeline (Pipeline 2) --- */
	SOF_STATIC_COMP_DAI(
		.id = 4, .pipeline_id = 2, .name = "DAI_I2S_CAP",
		.uuid = &dai_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.dai.dai_type = SOF_DAI_ESP32_I2S,
		.ep.dai.dai_index = 0,
		.ep.dai.format = ESP32S3_I2S_DEFAULT_FORMAT
	),
	SOF_STATIC_COMP_MODULE(
		.id = 5, .pipeline_id = 2, .name = "VOL_CAP",
		.uuid = &volume_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_COMP_HOST(
		.id = 6, .pipeline_id = 2, .name = "USB_CAP",
		.uuid = &usb_audio_uuid, .direction = SOF_IPC_STREAM_CAPTURE,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2),
		.ep.usb.terminal_id = CAPTURE_TERM_ID
	),
};

/* -------------------------------------------------------------------------
 * 2. Intermediate Audio Buffers
 * ------------------------------------------------------------------------- */
static const struct sof_static_buffer esp32s3_buffers[] = {
	/* Playback Buffers */
	SOF_STATIC_BUFFER(.id = 1, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 2, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),

	/* Capture Buffers */
	SOF_STATIC_BUFFER(.id = 3, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
	SOF_STATIC_BUFFER(.id = 4, .size = 3072, .fmt = SOF_IPC_FRAME_S16_LE),
};

/* -------------------------------------------------------------------------
 * 3. Pipeline Connections / Graph Routing
 * ------------------------------------------------------------------------- */
static const struct sof_static_route esp32s3_routes[] = {
	/* Playback Route: USB_PB (1) -> [1] -> VOL_PB (2) -> [2] -> DAI_I2S_PB (3) */
	SOF_STATIC_ROUTE(.src_comp_id = 1, .buffer_id = 1, .sink_comp_id = 2),
	SOF_STATIC_ROUTE(.src_comp_id = 2, .buffer_id = 2, .sink_comp_id = 3),

	/* Capture Route: DAI_I2S_CAP (4) -> [3] -> VOL_CAP (5) -> [4] -> USB_CAP (6) */
	SOF_STATIC_ROUTE(.src_comp_id = 4, .buffer_id = 3, .sink_comp_id = 5),
	SOF_STATIC_ROUTE(.src_comp_id = 5, .buffer_id = 4, .sink_comp_id = 6),
};

/* -------------------------------------------------------------------------
 * 4. PCMs (Pulse Code Modulated Endpoints)
 * ------------------------------------------------------------------------- */
static const struct sof_static_pcm esp32s3_pcms[] = {
	SOF_STATIC_PCM(
		.pcm_id = 0,
		.name = "Speaker Playback",
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.pipeline_id = 1,
		.host_comp_id = 1,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
	SOF_STATIC_PCM(
		.pcm_id = 1,
		.name = "Mic Capture",
		.direction = SOF_IPC_STREAM_CAPTURE,
		.pipeline_id = 2,
		.host_comp_id = 6,
		.caps = SOF_STATIC_CAPS(SOF_IPC_FRAME_S16_LE, 48000, 2)
	),
};

/* -------------------------------------------------------------------------
 * 5. Kcontrols (Volume and Mute)
 * ------------------------------------------------------------------------- */
static const struct sof_static_kcontrol esp32s3_controls[] = {
	SOF_STATIC_KCONTROL_VOLUME(
		.id = 1, .name = "Master Playback Volume",
		.target_comp_id = 2,
		.min = 0, .max = INT32_MAX, .def = INT32_MAX, .channels = 2,
		.uac2_entity_id = PLAYBACK_FU_ID
	),
	SOF_STATIC_KCONTROL_VOLUME(
		.id = 2, .name = "Master Capture Volume",
		.target_comp_id = 5,
		.min = 0, .max = INT32_MAX, .def = INT32_MAX, .channels = 2,
		.uac2_entity_id = CAPTURE_FU_ID
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 3, .name = "I2S Clock Mode",
		.target_comp_id = 0,
		.min = 0, .max = 1, .def = ESP32S3_I2S_DEFAULT_MASTER, .channels = 1
	),
#if defined(CONFIG_COMP_BT_AUDIO)
	SOF_STATIC_KCONTROL_SWITCH(
		.id = 8, .name = "BT Audio Stream Switch",
		.target_comp_id = 1,
		.def = 0,
		.uac2_entity_id = 0
	),
	SOF_STATIC_KCONTROL_VOLUME(
		.id = 9, .name = "BT Stream Volume",
		.target_comp_id = 1,
		.min = 0, .max = INT32_MAX, .def = INT32_MAX, .channels = 2,
		.uac2_entity_id = 0
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 10, .name = "Audio Endpoint Route",
		.target_comp_id = 1,
		.min = 0, .max = 2, .def = 0, .channels = 1,
		.uac2_entity_id = 0
	),
	SOF_STATIC_KCONTROL_ENUM(
		.id = 14, .name = "BT Audio Format",
		.target_comp_id = 1,
		.min = 0, .max = 6, .def = 0, .channels = 1,
		.uac2_entity_id = 0
	),
#endif
};
#endif /* CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE */

static int esp32s3_set_clock_mode(bool master)
{
	uint32_t sof_format = master ?
		(SOF_DAI_FMT_I2S | SOF_DAI_FMT_CBC_CFC) :
		(SOF_DAI_FMT_I2S | SOF_DAI_FMT_CBP_CFP);

	const struct device *dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(dai_i2s0));

	if (dev && device_is_ready(dev)) {
		struct dai_config cfg = {
			.type = DAI_ESP32_I2S,
			.dai_index = 0,
			.channels = 2,
			.rate = 48000,
			.format = master ?
				(DAI_PROTO_I2S | DAI_CBC_CFC) :
				(DAI_PROTO_I2S | DAI_CBP_CFP),
			.word_size = 16,
			.block_size = 48 * 2 * 2,
		};
		int ret = dai_config_set(dev, &cfg, NULL, 0);

		if (ret < 0)
			return ret;
	}

	const struct sof_static_topology *topo = sof_static_topology_get();

	if (topo) {
		for (size_t i = 0; i < topo->num_comps; i++) {
			const struct sof_static_comp *c = &topo->comps[i];

			if (c->type == SOF_STATIC_COMP_DAI) {
				struct comp_dev *comp = sof_static_comp_get(c->id);
				struct dai_data *dd;

				if (!comp)
					continue;
				dd = comp_get_drvdata(comp);
				if (dd)
					dd->ipc_config.format = sof_format;
			}
		}
	}

	return 0;
}

static int esp32s3_control_callback(const struct sof_static_kcontrol *ctl,
				    int32_t val, void *priv)
{
	ARG_UNUSED(priv);

	if (ctl->id == 3)
		return esp32s3_set_clock_mode(val != 0);

	return -ENOTSUP;
}

/* -------------------------------------------------------------------------
 * 6. Pipeline Descriptors
 * ------------------------------------------------------------------------- */
#if defined(CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE)
static const struct sof_static_pipeline_desc esp32s3_pipelines[] = {
	{
		.pipeline_id = 1,
		.name = "Ultrasound TX Pipeline",
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.priority = 0,
		.core = 0,
		.period = 1000, /* 1ms */
		.frames_per_sched = 48,
		.time_domain = SOF_TIME_DOMAIN_TIMER,
#if defined(CONFIG_COMP_USB_AUDIO)
		.sched_comp_id = 5,
		.source_comp_id = 5,
#else
		.sched_comp_id = 1,
		.source_comp_id = 1,
#endif
		.sink_comp_id = 2,
	},
	{
		.pipeline_id = 2,
		.name = "Ultrasound RX Pipeline",
		.direction = SOF_IPC_STREAM_CAPTURE,
		.priority = 0,
		.core = 0,
		.period = 1000, /* 1ms */
		.frames_per_sched = 48,
		.time_domain = SOF_TIME_DOMAIN_TIMER,
		.sched_comp_id = 4,
		.source_comp_id = 3,
		.sink_comp_id = 4,
	},
};
#else
static const struct sof_static_pipeline_desc esp32s3_pipelines[] = {
	{
		.pipeline_id = 1,
		.name = "Playback Pipeline",
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.priority = 0,
		.core = 0,
		.period = 1000, /* 1ms */
		.frames_per_sched = 48,
		.time_domain = SOF_TIME_DOMAIN_TIMER,
		.sched_comp_id = 1,
		.source_comp_id = 1,
		.sink_comp_id = 3,
	},
	{
		.pipeline_id = 2,
		.name = "Capture Pipeline",
		.direction = SOF_IPC_STREAM_CAPTURE,
		.priority = 0,
		.core = 0,
		.period = 1000, /* 1ms */
		.frames_per_sched = 48,
		.time_domain = SOF_TIME_DOMAIN_TIMER,
		.sched_comp_id = 6,
		.source_comp_id = 4,
		.sink_comp_id = 6,
	},
};
#endif /* CONFIG_ESP32S3_ULTRASOUND_STATIC_PIPELINE */

/* -------------------------------------------------------------------------
 * Top-Level Exported Topology
 * ------------------------------------------------------------------------- */
const struct sof_static_topology g_esp32s3_static_topology = {
	.name = "ESP32-S3 S16_LE Playback & Capture Pipeline",
	.num_pipelines = ARRAY_SIZE(esp32s3_pipelines),
	.pipelines = esp32s3_pipelines,
	.num_comps = ARRAY_SIZE(esp32s3_comps),
	.comps = esp32s3_comps,
	.num_buffers = ARRAY_SIZE(esp32s3_buffers),
	.buffers = esp32s3_buffers,
	.num_routes = ARRAY_SIZE(esp32s3_routes),
	.routes = esp32s3_routes,
	.num_pcms = ARRAY_SIZE(esp32s3_pcms),
	.pcms = esp32s3_pcms,
	.num_controls = ARRAY_SIZE(esp32s3_controls),
	.controls = esp32s3_controls,
	.custom_control_handler = esp32s3_control_callback,
};
