// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Sound Open Firmware (SOF) Project
//
// USB HID + CDC-ACM gesture/presence event reporter and shell control
// interface for standalone SOF ultrasonic sensing on MCU targets.

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_hid.h>

#include <ipc4/header.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline/static_pipeline.h>
#include <user/ultrasound.h>
#include <ultrasound_common.h>
#include "ultrasound_usb_event.h"
#if defined(CONFIG_BOARD_ESP32S3_CAM_OV5640_ESP32S3_PROCPU) && defined(CONFIG_I2C)
#include <platform/waveshare_codec.h>
#include <soc/gpio_sig_map.h>
#include <esp_rom_gpio.h>
#endif

LOG_MODULE_REGISTER(ultrasound_usb, LOG_LEVEL_INF);

#define US_HID_REPORT_SIZE	48U
#define US_TX_COMP_ID		1U
#define US_RX_COMP_ID		4U

/**
 * Packed 48-byte USB HID Input Report (ABI v2) sent over the Interrupt IN
 * endpoint whenever ultrasound_rx detects a gesture or presence change.
 * The first 32 bytes are backward-compatible with ABI v1; bytes 32..47 carry
 * duration, integrated radial displacement, lateral balance, zero-crossing
 * lag, and coarse reflection proximity.
 * Linux exposes this automatically on /dev/hidrawX with no custom driver.
 */
struct sof_ultrasound_usb_hid_report {
	uint8_t magic[4];	/* 'S', 'O', 'F', 'U' */
	uint8_t version;	/* SOF_ULTRASOUND_EVENT_ABI_VERSION (2) */
	uint8_t event_type;	/* enum sof_ultrasound_event_type */
	uint16_t confidence;	/* 0..1000 (0.0%..100.0%) */
	uint32_t seq;		/* monotonic event sequence counter */
	int32_t doppler_mhz;	/* signed peak Doppler shift in mHz */
	int32_t velocity_mm_s;	/* radial velocity in mm/s (+approach, -recede) */
	uint32_t snr_db_q8;	/* peak SNR above noise floor in Q24.8 dB */
	uint32_t carrier_hz;	/* carrier frequency in Hz */
	uint32_t timestamp_ms;	/* DSP stream timestamp in ms */
	/* ABI v2 gesture kinematics & coarse position (bytes 32..47) */
	uint32_t duration_ms;	/* active gesture / presence duration in ms */
	int32_t displacement_mm;/* integrated radial travel in mm (+closer, -farther) */
	int16_t pos_x_permille;	/* coarse lateral balance -1000 (L) .. +1000 (R) */
	int16_t zc_lag_ms_q2;	/* stereo (+ -> -) zero-crossing lag (0.25 ms LSB) */
	uint16_t proximity;	/* coarse reflection proximity 0..1000 (far..near) */
	uint16_t reserved;	/* alignment padding (0) */
} __packed;

BUILD_ASSERT(sizeof(struct sof_ultrasound_usb_hid_report) == US_HID_REPORT_SIZE,
	     "USB HID ultrasound report must be exactly 48 bytes");

#if IS_ENABLED(CONFIG_USBD_HID_SUPPORT)
/* Vendor-defined HID Report Descriptor: 48-byte Input Report (Usage Page 0xFF00) */
static const uint8_t s_us_hid_report_desc[] = {
	0x06, 0x00, 0xFF,	/* Usage Page (Vendor Defined 0xFF00) */
	0x09, 0x01,		/* Usage (0x01) */
	0xA1, 0x01,		/* Collection (Application) */
	0x09, 0x02,		/*   Usage (0x02 - Ultrasound Event Input) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x26, 0xFF, 0x00,	/*   Logical Maximum (255) */
	0x75, 0x08,		/*   Report Size (8 bits) */
	0x95, US_HID_REPORT_SIZE, /* Report Count (48 bytes) */
	0x81, 0x02,		/*   Input (Data, Var, Abs) */
	0xC0,			/* End Collection */
};

static const struct device *s_hid_dev;
static bool s_hid_ready;
static atomic_t s_hid_in_flight = ATOMIC_INIT(0);
UDC_STATIC_BUF_DEFINE(s_hid_report_buf, US_HID_REPORT_SIZE);
static struct sof_ultrasound_usb_hid_report s_last_report;

static void us_hid_iface_ready(const struct device *dev, const bool ready)
{
	LOG_INF("USB HID ultrasound interface %s: %s",
		dev->name, ready ? "READY" : "NOT READY");
	s_hid_ready = ready;
	if (!ready)
		atomic_set(&s_hid_in_flight, 0);
}

static void us_hid_input_report_done(const struct device *dev,
				     const uint8_t *const report)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(report);
	atomic_set(&s_hid_in_flight, 0);
}

static int us_hid_get_report(const struct device *dev,
			     const uint8_t type, const uint8_t id,
			     const uint16_t len, uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	if (type != HID_REPORT_TYPE_INPUT || len < US_HID_REPORT_SIZE)
		return -EINVAL;

	memcpy(buf, &s_last_report, US_HID_REPORT_SIZE);
	return US_HID_REPORT_SIZE;
}

static const struct hid_device_ops s_us_hid_ops = {
	.iface_ready = us_hid_iface_ready,
	.get_report = us_hid_get_report,
	.input_report_done = us_hid_input_report_done,
};
#endif /* CONFIG_USBD_HID_SUPPORT */

K_MSGQ_DEFINE(s_us_evt_msgq, sizeof(struct sof_ultrasound_event), 16, 4);
static struct k_work s_us_evt_work;
static uint32_t s_evt_tx_count;
static uint32_t s_evt_hid_count;
static uint32_t s_evt_drop_count;

static void us_evt_work_handler(struct k_work *work)
{
	struct sof_ultrasound_event ev;

	ARG_UNUSED(work);

	while (k_msgq_get(&s_us_evt_msgq, &ev, K_NO_WAIT) == 0) {
		uint32_t ts_ms = (uint32_t)(ev.dsp_timestamp_us / 1000ULL);
		uint32_t snr_int = ev.snr_db_q8 >> 8;
		uint32_t snr_frac = ((ev.snr_db_q8 & 0xFFU) * 100U) >> 8;
		int32_t lag_abs = (ev.zc_lag_ms_q2 < 0) ? -ev.zc_lag_ms_q2 : ev.zc_lag_ms_q2;

		s_evt_tx_count++;

		/* 1. Emit structured machine-readable event over USB CDC-ACM */
		printk("US_EVENT seq=%u type=%s id=%u doppler=%d mHz vel=%d mm/s "
		       "snr=%u.%02u dB conf=%u dur=%u ms disp=%d mm pos_x=%d "
		       "zc_lag=%s%d.%02d ms prox=%u carrier=%u Hz ts=%u ms\n",
		       ev.seq, ultrasound_event_type_str(ev.event_type),
		       ev.event_type, ev.doppler_mhz, ev.velocity_mm_s,
		       snr_int, snr_frac, ev.confidence, ev.duration_ms,
		       ev.displacement_mm, ev.pos_x_permille,
		       (ev.zc_lag_ms_q2 < 0) ? "-" : "+",
		       lag_abs / 4, (lag_abs % 4) * 25,
		       ev.proximity, ev.carrier_hz, ts_ms);

#if IS_ENABLED(CONFIG_USBD_HID_SUPPORT)
		/* 2. Send binary 48-byte USB HID Input Report to host (/dev/hidrawX) */
		struct sof_ultrasound_usb_hid_report rpt = {
			.magic = { 'S', 'O', 'F', 'U' },
			.version = (uint8_t)ev.version,
			.event_type = (uint8_t)ev.event_type,
			.confidence = (uint16_t)ev.confidence,
			.seq = ev.seq,
			.doppler_mhz = ev.doppler_mhz,
			.velocity_mm_s = ev.velocity_mm_s,
			.snr_db_q8 = ev.snr_db_q8,
			.carrier_hz = ev.carrier_hz,
			.timestamp_ms = ts_ms,
			.duration_ms = ev.duration_ms,
			.displacement_mm = ev.displacement_mm,
			.pos_x_permille = ev.pos_x_permille,
			.zc_lag_ms_q2 = ev.zc_lag_ms_q2,
			.proximity = ev.proximity,
			.reserved = 0,
		};

		s_last_report = rpt;

		/* Non-blocking submit: skip if host hasn't polled previous HID report yet */
		if (s_hid_dev && s_hid_ready && atomic_cas(&s_hid_in_flight, 0, 1)) {
			int ret;

			memcpy(s_hid_report_buf, &rpt, US_HID_REPORT_SIZE);
			ret = hid_device_submit_report(s_hid_dev, US_HID_REPORT_SIZE,
						       s_hid_report_buf);
			if (ret == 0) {
				s_evt_hid_count++;
			} else {
				atomic_set(&s_hid_in_flight, 0);
				LOG_WRN("USB HID submit report failed: %d", ret);
			}
		}
#endif
	}
}

/* Called from 1 ms LL audio thread — must remain lockless and non-blocking */
static void us_event_cb(const struct sof_ultrasound_event *ev)
{
	if (!ev)
		return;

	if (k_msgq_put(&s_us_evt_msgq, ev, K_NO_WAIT) != 0) {
		s_evt_drop_count++;
		return;
	}

	k_work_submit(&s_us_evt_work);
}

static int us_get_tx_cfg(struct sof_ultrasound_tx_config *cfg);
static int us_set_tx_cfg(const struct sof_ultrasound_tx_config *cfg);
static int us_get_rx_cfg(struct sof_ultrasound_rx_config *cfg);
static int us_set_rx_cfg(const struct sof_ultrasound_rx_config *cfg);

#if DT_HAS_COMPAT_STATUS_OKAY(sof_ultrasound_config)
static void us_apply_dt_board_config(void)
{
#define US_DT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(sof_ultrasound_config)
	static const uint32_t dt_carriers[] = DT_PROP(US_DT_NODE, carrier_hz);
	uint32_t f0 = (ARRAY_SIZE(dt_carriers) >= 1) ? dt_carriers[0] : 20000U;
	uint32_t f1 = (ARRAY_SIZE(dt_carriers) >= 2) ? dt_carriers[1] : f0;
	struct sof_ultrasound_tx_config tx_cfg = {
		.version = SOF_ULTRASOUND_ABI_VERSION,
		.mode = DT_PROP(US_DT_NODE, tx_mode),
		.carrier_hz = { f0, f1 },
		.amplitude_q31 = DT_PROP(US_DT_NODE, tx_amplitude_q31),
		.ramp_ms = DT_PROP(US_DT_NODE, tx_ramp_ms),
		.duty_period_ms = DT_PROP(US_DT_NODE, tx_duty_period_ms),
		.duty_on_ms = DT_PROP(US_DT_NODE, tx_duty_on_ms),
		.auto_boost_on_presence = DT_PROP(US_DT_NODE, tx_auto_boost) ? 1U : 0U,
	};
	struct sof_ultrasound_rx_config rx_cfg = {
		.version = SOF_ULTRASOUND_ABI_VERSION,
		.enable = DT_PROP(US_DT_NODE, rx_enable),
		.carrier_hz = { f0, f1 },
		.snr_threshold_q8 = DT_PROP(US_DT_NODE, rx_snr_threshold_q8),
		.min_peak_level = DT_PROP(US_DT_NODE, rx_min_peak_level),
		.cooldown_ms = DT_PROP(US_DT_NODE, rx_cooldown_ms),
		.tap_window_ms = DT_PROP(US_DT_NODE, rx_tap_window_ms),
		.swipe_min_lag_ms = DT_PROP(US_DT_NODE, rx_swipe_min_lag_ms),
		.swipe_max_lag_ms = DT_PROP(US_DT_NODE, rx_swipe_max_lag_ms),
		.presence_timeout_ms = DT_PROP(US_DT_NODE, rx_presence_timeout_ms),
		.input_gain_shift = DT_PROP(US_DT_NODE, rx_input_gain_shift),
		.flags = DT_PROP(US_DT_NODE, rx_swap_lr) ? SOF_US_RX_FLAG_SWAP_LR : 0U,
	};
#undef US_DT_NODE

	if (us_set_tx_cfg(&tx_cfg) < 0)
		LOG_WRN("Failed to apply DT ultrasound TX board config");
	if (us_set_rx_cfg(&rx_cfg) < 0)
		LOG_WRN("Failed to apply DT ultrasound RX board config");
	else
		LOG_INF("Applied DT ultrasound board config: f=[%u,%u] Hz amp=%d snr_q8=%u pk=%u swipe=[%u,%u] ms",
			f0, f1, tx_cfg.amplitude_q31, rx_cfg.snr_threshold_q8,
			rx_cfg.min_peak_level, rx_cfg.swipe_min_lag_ms, rx_cfg.swipe_max_lag_ms);
}
#endif

int ultrasound_usb_event_init(void)
{
	k_work_init(&s_us_evt_work, us_evt_work_handler);
	ultrasound_register_event_cb(us_event_cb);

#if DT_HAS_COMPAT_STATUS_OKAY(sof_ultrasound_config)
	us_apply_dt_board_config();
#endif

#if IS_ENABLED(CONFIG_USBD_HID_SUPPORT)
	s_hid_dev = DEVICE_DT_GET_ONE(zephyr_hid_device);
	if (!device_is_ready(s_hid_dev)) {
		LOG_ERR("USB HID device not ready");
		s_hid_dev = NULL;
		return -ENODEV;
	}

	int ret = hid_device_register(s_hid_dev, s_us_hid_report_desc,
				      sizeof(s_us_hid_report_desc), &s_us_hid_ops);
	if (ret != 0) {
		LOG_ERR("Failed to register USB HID ultrasound device: %d", ret);
		s_hid_dev = NULL;
		return ret;
	}

	LOG_INF("USB HID ultrasound event reporter registered (%u-byte IN report)",
		US_HID_REPORT_SIZE);
#endif
	return 0;
}

/* =========================================================================
 * Interactive Zephyr Shell Commands: "us <subcmd>"
 * ========================================================================= */

static int us_get_tx_cfg(struct sof_ultrasound_tx_config *cfg)
{
	struct comp_dev *dev = sof_static_comp_get(US_TX_COMP_ID);
	uint32_t sz = sizeof(*cfg);

	if (!dev || !dev->drv || !dev->drv->adapter_ops ||
	    !dev->drv->adapter_ops->get_configuration)
		return -ENODEV;

	return dev->drv->adapter_ops->get_configuration(comp_mod(dev), SOF_US_TX_PARAM_CONFIG,
							&sz, (uint8_t *)cfg, sizeof(*cfg));
}

static int us_set_tx_cfg(const struct sof_ultrasound_tx_config *cfg)
{
	struct comp_dev *dev = sof_static_comp_get(US_TX_COMP_ID);

	if (!dev || !dev->drv || !dev->drv->adapter_ops ||
	    !dev->drv->adapter_ops->set_configuration)
		return -ENODEV;

	return dev->drv->adapter_ops->set_configuration(comp_mod(dev), SOF_US_TX_PARAM_CONFIG,
							MODULE_CFG_FRAGMENT_SINGLE, sizeof(*cfg),
							(const uint8_t *)cfg, sizeof(*cfg),
							NULL, 0);
}

static int us_get_rx_cfg(struct sof_ultrasound_rx_config *cfg)
{
	struct comp_dev *dev = sof_static_comp_get(US_RX_COMP_ID);
	uint32_t sz = sizeof(*cfg);

	if (!dev || !dev->drv || !dev->drv->adapter_ops ||
	    !dev->drv->adapter_ops->get_configuration)
		return -ENODEV;

	return dev->drv->adapter_ops->get_configuration(comp_mod(dev), SOF_US_RX_PARAM_CONFIG,
							&sz, (uint8_t *)cfg, sizeof(*cfg));
}

static int us_set_rx_cfg(const struct sof_ultrasound_rx_config *cfg)
{
	struct comp_dev *dev = sof_static_comp_get(US_RX_COMP_ID);

	if (!dev || !dev->drv || !dev->drv->adapter_ops ||
	    !dev->drv->adapter_ops->set_configuration)
		return -ENODEV;

	return dev->drv->adapter_ops->set_configuration(comp_mod(dev), SOF_US_RX_PARAM_CONFIG,
							MODULE_CFG_FRAGMENT_SINGLE, sizeof(*cfg),
							(const uint8_t *)cfg, sizeof(*cfg),
							NULL, 0);
}

static int cmd_us_status(const struct shell *sh, size_t argc, char **argv)
{
	struct sof_ultrasound_tx_config tx = { 0 };
	struct sof_ultrasound_rx_config rx = { 0 };
	int ret_tx = us_get_tx_cfg(&tx);
	int ret_rx = us_get_rx_cfg(&rx);

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "=== SOF Standalone Ultrasound Status ===");
	shell_print(sh, "Presence: %s | Events: total=%u hid=%u dropped=%u",
		    ultrasound_get_presence() ? "PRESENT" : "ABSENT",
		    s_evt_tx_count, s_evt_hid_count, s_evt_drop_count);
#if IS_ENABLED(CONFIG_USBD_HID_SUPPORT)
	shell_print(sh, "USB HID : %s (%s)",
		    s_hid_ready ? "READY" : "NOT_READY",
		    atomic_get(&s_hid_in_flight) ? "pending-host-read" : "idle");
#endif
	if (ret_tx == 0) {
		shell_print(sh, "TX cfg  : mode=%u f=[%u,%u] Hz amp_q31=%d duty=%u/%u ms boost=%u",
			    tx.mode, tx.carrier_hz[0], tx.carrier_hz[1],
			    tx.amplitude_q31, tx.duty_on_ms, tx.duty_period_ms,
			    tx.auto_boost_on_presence);
	} else {
		shell_print(sh, "TX cfg  : unavailable (%d)", ret_tx);
	}
	if (ret_rx == 0) {
		shell_print(sh, "RX cfg  : en=%u f=[%u,%u] Hz snr=%u.%02u dB min_pk=%u swipe=[%u,%u] ms shift=%u flags=%#x",
			    rx.enable, rx.carrier_hz[0], rx.carrier_hz[1],
			    rx.snr_threshold_q8 >> 8,
			    ((rx.snr_threshold_q8 & 0xFFU) * 100U) >> 8,
			    rx.min_peak_level, rx.swipe_min_lag_ms, rx.swipe_max_lag_ms,
			    rx.input_gain_shift, rx.flags);
	} else {
		shell_print(sh, "RX cfg  : unavailable (%d)", ret_rx);
	}
	return 0;
}

static int cmd_us_diag(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int ret = sof_static_kcontrol_set(5, 1);

	if (ret < 0)
		shell_error(sh, "Diag dump failed: %d", ret);
	return ret;
}

static int cmd_us_trace(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us trace <0|1>");
		return -EINVAL;
	}
	int en = atoi(argv[1]) ? 2 : 0;
	int ret = sof_static_kcontrol_set(5, en);

	shell_print(sh, "Per-hop active trace: %s (ret=%d)", en ? "ON" : "OFF", ret);
	return ret;
}

static int cmd_us_start(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int r1 = sof_static_pipeline_start(1);
	int r2 = sof_static_pipeline_start(2);

	shell_print(sh, "Ultrasound pipelines start: TX=%d RX=%d", r1, r2);
	return (r1 < 0) ? r1 : r2;
}

static int cmd_us_stop(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int r2 = sof_static_pipeline_stop(2);
	int r1 = sof_static_pipeline_stop(1);

	shell_print(sh, "Ultrasound pipelines stop: TX=%d RX=%d", r1, r2);
	return (r1 < 0) ? r1 : r2;
}

static int cmd_us_lp(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us lp <0|1>");
		return -EINVAL;
	}
	int en = atoi(argv[1]) ? 1 : 0;
	int ret = sof_static_kcontrol_set(2, en);

	shell_print(sh, "Approach B low-power duty cycling: %s (ret=%d)",
		    en ? "ON (96/250 ms)" : "OFF (continuous)", ret);
	return ret;
}

static int cmd_us_carrier(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us carrier <f0_hz> [f1_hz]");
		return -EINVAL;
	}

	uint32_t hz0 = (uint32_t)strtoul(argv[1], NULL, 0);
	uint32_t hz1 = (argc >= 3) ? (uint32_t)strtoul(argv[2], NULL, 0) : hz0;
	struct sof_ultrasound_tx_config tx;
	struct sof_ultrasound_rx_config rx;

	if (hz0 < 16000 || hz0 > 22500 || hz1 < 16000 || hz1 > 22500) {
		shell_error(sh, "Carrier must be in 16000..22500 Hz");
		return -EINVAL;
	}

	if (us_get_tx_cfg(&tx) == 0) {
		tx.carrier_hz[0] = hz0;
		tx.carrier_hz[1] = hz1;
		us_set_tx_cfg(&tx);
	}
	if (us_get_rx_cfg(&rx) == 0) {
		rx.carrier_hz[0] = hz0;
		rx.carrier_hz[1] = hz1;
		us_set_rx_cfg(&rx);
	}
	shell_print(sh, "Carrier frequency updated to [%u, %u] Hz on TX & RX", hz0, hz1);
	return 0;
}

static int cmd_us_snr(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us snr <db> [min_peak]");
		return -EINVAL;
	}

	struct sof_ultrasound_rx_config rx;
	int ret = us_get_rx_cfg(&rx);

	if (ret < 0)
		return ret;

	uint32_t db = (uint32_t)strtoul(argv[1], NULL, 0);

	rx.snr_threshold_q8 = db << 8;
	if (argc >= 3)
		rx.min_peak_level = (uint32_t)strtoul(argv[2], NULL, 0);

	ret = us_set_rx_cfg(&rx);
	shell_print(sh, "RX SNR threshold=%u dB min_peak=%u (ret=%d)",
		    db, rx.min_peak_level, ret);
	return ret;
}

static int cmd_us_amp(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us amp <percent 1..100>");
		return -EINVAL;
	}

	uint32_t pct = (uint32_t)strtoul(argv[1], NULL, 0);

	if (pct > 100)
		pct = 100;
	int32_t q31 = (int32_t)(((int64_t)INT32_MAX * pct) / 100LL);
	int ret = sof_static_kcontrol_set(6, q31);

	shell_print(sh, "TX amplitude=%u%% (q31=%d, ret=%d)", pct, q31, ret);
	return ret;
}

static int cmd_us_test(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t etype = (argc >= 2) ? (uint32_t)strtoul(argv[1], NULL, 0) : SOF_US_EVT_PUSH;
	struct sof_ultrasound_event ev = {
		.version = SOF_ULTRASOUND_EVENT_ABI_VERSION,
		.event_type = etype,
		.doppler_mhz = 125000,
		.velocity_mm_s = 1071,
		.confidence = 900,
		.snr_db_q8 = (18U << 8) + 128U,
		.carrier_hz = 19500,
		.seq = s_evt_tx_count + 1,
		.dsp_timestamp_us = (uint64_t)k_uptime_get() * 1000ULL,
		.duration_ms = 240,
		.displacement_mm = 120,
		.pos_x_permille = 0,
		.zc_lag_ms_q2 = 0,
		.proximity = 750,
		.reserved = 0,
	};

	us_event_cb(&ev);
	shell_print(sh, "Queued synthetic USB event type=%u (%s)",
		    etype, ultrasound_event_type_str(etype));
	return 0;
}

#if defined(CONFIG_BOARD_ESP32S3_CAM_OV5640_ESP32S3_PROCPU) && defined(CONFIG_I2C)
static int cmd_us_pa(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us pa <0|1>");
		return -EINVAL;
	}
	bool en = atoi(argv[1]) != 0;
	int ret = waveshare_pa_enable(en);

	shell_print(sh, "Speaker PA %s (ret=%d)", en ? "ON" : "OFF", ret);
	return ret;
}

static int cmd_us_loop(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us loop <0|1>");
		return -EINVAL;
	}
	bool en = atoi(argv[1]) != 0;
	/* GPIO 14 = I2S0 DOUT, GPIO 13 = I2S0 DIN on Waveshare ESP32-S3-CAM */
	esp_rom_gpio_connect_in_signal(en ? 14 : 13, I2S0I_SD_IN_IDX, false);
	shell_print(sh, "I2S0 digital loopback %s (DIN <- GPIO %d)", en ? "ON" : "OFF", en ? 14 : 13);
	return 0;
}

static int cmd_us_mic(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: us mic <mask 0..3> (bit0=MIC1/L, bit1=MIC2/R)");
		return -EINVAL;
	}
	uint8_t mask = (uint8_t)strtoul(argv[1], NULL, 0) & 0x03U;
	int ret = waveshare_mic_mask(mask);

	shell_print(sh, "ES7210 mic mask=0x%x (MIC1=%s MIC2=%s, ret=%d)",
		    mask, (mask & 1U) ? "ON" : "MUTE", (mask & 2U) ? "ON" : "MUTE", ret);
	return ret;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(us_cmds,
	SHELL_CMD(status, NULL, "Show ultrasound TX/RX and USB HID status", cmd_us_status),
	SHELL_CMD(diag, NULL, "Log live carrier_dc and noise_floor", cmd_us_diag),
	SHELL_CMD(trace, NULL, "Enable/disable live per-hop trace (us trace <0|1>)", cmd_us_trace),
	SHELL_CMD(start, NULL, "Start autonomous TX & RX ultrasound pipelines", cmd_us_start),
	SHELL_CMD(stop, NULL, "Stop ultrasound pipelines", cmd_us_stop),
	SHELL_CMD(lp, NULL, "Set Approach B low-power duty cycling (us lp <0|1>)", cmd_us_lp),
	SHELL_CMD(carrier, NULL, "Set carrier frequency Hz (us carrier <16000..22500>)", cmd_us_carrier),
	SHELL_CMD(snr, NULL, "Set RX SNR dB and optional min_peak (us snr <db> [min_pk])", cmd_us_snr),
	SHELL_CMD(amp, NULL, "Set TX amplitude percent (us amp <1..100>)", cmd_us_amp),
	SHELL_CMD(test, NULL, "Send synthetic test event over USB HID + CDC", cmd_us_test),
#if defined(CONFIG_BOARD_ESP32S3_CAM_OV5640_ESP32S3_PROCPU) && defined(CONFIG_I2C)
	SHELL_CMD(pa, NULL, "Enable/disable Waveshare speaker PA (us pa <0|1>)", cmd_us_pa),
	SHELL_CMD(loop, NULL, "I2S0 digital DOUT->DIN loopback (us loop <0|1>)", cmd_us_loop),
	SHELL_CMD(mic, NULL, "ES7210 mic enable mask (us mic <0..3>)", cmd_us_mic),
#endif
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(us, &us_cmds, "Ultrasonic gesture & presence sensing", NULL);
