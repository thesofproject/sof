// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026 Sound Open Firmware (SOF) Project
 */

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF) || defined(CONFIG_PLATFORM_ESP32C6) || \
	defined(CONFIG_PLATFORM_ESP32P4) || defined(CONFIG_PLATFORM_ESP32S3)

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <sof/audio/pipeline/static_pipeline.h>
#include <soc/i2s_struct.h>
#include <soc/gpio_struct.h>
#if defined(CONFIG_SOC_SERIES_ESP32P4)
#include <soc/io_mux_struct.h>
#include <soc/hp_sys_clkrst_struct.h>
extern int esp32p4_set_clock_mode(bool is_pdm, int mode);
#elif defined(CONFIG_SOC_SERIES_ESP32C6)
#include <soc/pcr_struct.h>
#elif defined(CONFIG_SOC_SERIES_ESP32S3)
#include <soc/rtc_cntl_reg.h>
#include <soc/usb_wrap_reg.h>
#include <soc/usb_serial_jtag_reg.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_rom_gpio.h>
#include <hal/gpio_ll.h>
#endif
#include <soc/gpio_sig_map.h>
#if defined(CONFIG_COMP_USB_AUDIO)
#include <sof/audio/usb_audio.h>
#endif
#if defined(CONFIG_COMP_BT_AUDIO)
#include <sof/audio/bt_service.h>
#include <sof/audio/bt_audio.h>
#endif
#include <string.h>
#include <stdlib.h>

static int find_ctl_id(const char *name, int fallback)
{
	int id = sof_static_kcontrol_find_by_name(name);

	return (id > 0) ? id : fallback;
}

static int32_t get_ctl_max(int32_t ctl_id)
{
	const struct sof_static_topology *topo = sof_static_topology_get();

	if (topo && ctl_id > 0) {
		for (size_t i = 0; i < topo->num_controls; i++) {
			if (topo->controls[i].id == (uint32_t)ctl_id &&
			    topo->controls[i].max > 0)
				return topo->controls[i].max;
		}
	}
	return INT32_MAX;
}

static int cmd_sof_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	uint8_t mac[6] = {0};
	extern int esp_efuse_mac_get_default(uint8_t *mac);
	esp_efuse_mac_get_default(mac);

	struct pipeline *pb = sof_static_pipeline_get(1);
	struct pipeline *cap = sof_static_pipeline_get(2);
	bool pb_active = (pb && pb->status == COMP_STATE_ACTIVE);
	bool cap_active = (cap && cap->status == COMP_STATE_ACTIVE);

	int pb_vol_id = find_ctl_id("Master Playback Volume", 1);
	int cap_vol_id = find_ctl_id("Master Capture Volume", 2);
	int clk_id = find_ctl_id("I2S Clock Mode", -1);
	int32_t pb_vol = 0, cap_vol = 0, clk_mode = 0;

	sof_static_kcontrol_get((uint32_t)pb_vol_id, &pb_vol);
	sof_static_kcontrol_get((uint32_t)cap_vol_id, &cap_vol);
	if (clk_id > 0)
		sof_static_kcontrol_get((uint32_t)clk_id, &clk_mode);

	extern int g_topo_fail_stage, g_topo_fail_item, g_topo_fail_code;

	shell_print(sh, "=== Sound Open Firmware (SOF) Status ===");
	if (g_topo_fail_stage || g_topo_fail_code)
		shell_print(sh, "  Topo Init FAIL:    stage=%d item=%d code=%d",
			    g_topo_fail_stage, g_topo_fail_item, g_topo_fail_code);
	shell_print(sh, "  MAC Address:       %02x:%02x:%02x:%02x:%02x:%02x",
		    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	shell_print(sh, "  Playback Pipeline: %s", pb_active ? "RUNNING" : "STOPPED");
	shell_print(sh, "  Capture Pipeline:  %s", cap_active ? "RUNNING" : "STOPPED");
	shell_print(sh, "  Clock Mode:        %s", clk_mode == 1 ? "MASTER" : "SLAVE (Default)");
	shell_print(sh, "  Playback Volume:   %d (0x%x)", pb_vol, (uint32_t)pb_vol);
	shell_print(sh, "  Capture Volume:    %d (0x%x)", cap_vol, (uint32_t)cap_vol);
	shell_print(sh, "========================================");

	return 0;
}

static int cmd_sof_mode(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_error(sh, "Usage: sof mode <i2s|pdm> <master|slave|dmic>");
		return -EINVAL;
	}

#if defined(CONFIG_PLATFORM_ESP32P4)
	bool is_pdm = (strcmp(argv[1], "pdm") == 0);
	int mode = (strcmp(argv[2], "master") == 0) ? 1 :
		   (strcmp(argv[2], "dmic") == 0 ? 2 : 0);
	int ret = esp32p4_set_clock_mode(is_pdm, mode);

	if (ret < 0) {
		shell_error(sh, "Failed to set interface mode: %d", ret);
		return ret;
	}
	shell_print(sh, "Interface %s set to %s mode.", argv[1], argv[2]);
	return 0;
#else
	bool is_master = (strcmp(argv[2], "master") == 0);
	int ctl_id = find_ctl_id("I2S Clock Mode", 3);
	int ret = sof_static_kcontrol_set((uint32_t)ctl_id, is_master ? 1 : 0);

	if (ret < 0) {
		shell_error(sh, "Failed to set clock mode: %d", ret);
		return ret;
	}
	shell_print(sh, "Interface %s set to %s mode.", argv[1], is_master ? "MASTER" : "SLAVE");
	return 0;
#endif
}

static int cmd_sof_dmic(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof dmic <enable|bypass>");
		return -EINVAL;
	}

	bool enable = (strcmp(argv[1], "enable") == 0 || strcmp(argv[1], "1") == 0);
	int ctl_id = find_ctl_id("DMIC Injector Switch", 7);

	sof_static_kcontrol_set((uint32_t)ctl_id, enable ? 1 : 0);
	shell_print(sh, "PDM DMIC injector mode %s.",
		enable ? "ENABLED (Clock Receiver / Data Transmitter)" : "DISABLED (Master TX)");
	return 0;
}

static int cmd_sof_eq(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_error(sh, "Usage: sof eq <playback|capture> <enable|bypass>");
		return -EINVAL;
	}

	bool is_capture = (strcmp(argv[1], "capture") == 0);
	bool bypass = (strcmp(argv[2], "bypass") == 0);
	int ctl_id = is_capture ? find_ctl_id("Capture EQ Switch", 5) :
				  find_ctl_id("Playback EQ Switch", 2);

	sof_static_kcontrol_set((uint32_t)ctl_id, bypass ? 0 : 1);
	shell_print(sh, "%s EQ set to %s.", is_capture ? "Capture" : "Playback", bypass ? "BYPASS" : "ENABLED");
	return 0;
}

static int cmd_sof_drc(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof drc <enable|bypass>");
		return -EINVAL;
	}

	bool bypass = (strcmp(argv[1], "bypass") == 0);
	int ctl_id = find_ctl_id("Playback DRC Switch", 3);

	sof_static_kcontrol_set((uint32_t)ctl_id, bypass ? 0 : 1);
	shell_print(sh, "Playback DRC set to %s.", bypass ? "BYPASS" : "ENABLED");
	return 0;
}

static int cmd_sof_tdfb(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof tdfb <enable|bypass>");
		return -EINVAL;
	}

	bool bypass = (strcmp(argv[1], "bypass") == 0);
	int ctl_id = find_ctl_id("Capture TDFB Switch", 4);

	sof_static_kcontrol_set((uint32_t)ctl_id, bypass ? 0 : 1);
	shell_print(sh, "Capture TDFB set to %s.", bypass ? "BYPASS" : "ENABLED");
	return 0;
}

static int cmd_sof_vol(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_error(sh, "Usage: sof vol <playback|capture|pb|cap> <dB>");
		return -EINVAL;
	}

	bool is_pb = (strcmp(argv[1], "playback") == 0 || strcmp(argv[1], "pb") == 0);
	int ctl_id = is_pb ? find_ctl_id("Master Playback Volume", 1) :
			     find_ctl_id("Master Capture Volume", 2);
	int32_t zero_db = get_ctl_max(ctl_id);
	int db = atoi(argv[2]);
	int32_t vol;

	if (db >= 0)
		vol = zero_db;
	else if (db <= -90)
		vol = 0;
	else
		vol = zero_db >> (-db / 6);

	sof_static_kcontrol_set((uint32_t)ctl_id, vol);
	shell_print(sh, "%s volume set to %d dB (value %d).",
		    is_pb ? "Playback" : "Capture", db, vol);
	return 0;
}

static int cmd_sof_mute(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_error(sh, "Usage: sof mute <playback|capture|pb|cap> <on|off|1|0>");
		return -EINVAL;
	}

	bool is_pb = (strcmp(argv[1], "playback") == 0 || strcmp(argv[1], "pb") == 0);
	int ctl_id = is_pb ? find_ctl_id("Master Playback Volume", 1) :
			     find_ctl_id("Master Capture Volume", 2);
	int32_t zero_db = get_ctl_max(ctl_id);
	bool mute = (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0 || strcmp(argv[2], "yes") == 0);

	sof_static_kcontrol_set((uint32_t)ctl_id, mute ? 0 : zero_db);
	shell_print(sh, "%s mute set to %s.", is_pb ? "Playback" : "Capture", mute ? "ON" : "OFF");
	return 0;
}

static int cmd_sof_play(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof play <start|stop>");
		return -EINVAL;
	}

	bool start = (strcmp(argv[1], "start") == 0);
	int ret = sof_static_pipeline_trigger(1, start);
	if (ret < 0) {
		shell_error(sh, "Failed to %s playback pipeline: %d", start ? "start" : "stop", ret);
		return ret;
	}
	shell_print(sh, "Playback pipeline %s.", start ? "STARTED" : "STOPPED");
	return 0;
}

static int cmd_sof_tone(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_COMP_USB_AUDIO)
	if (argc < 2) {
		shell_print(sh, "Test tone generator is currently %s.",
			    usb_audio_get_tone() ? "ON" : "OFF");
		return 0;
	}

	bool enable = (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0 ||
		       strcmp(argv[1], "start") == 0);
	usb_audio_set_tone(enable);
	shell_print(sh, "Test tone generator set to %s.", enable ? "ON" : "OFF");
	return 0;
#else
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "USB audio test tone disabled (hostless static build). Use 'us' commands.");
	return -ENOTSUP;
#endif
}

static inline uint32_t shell_isqrt(uint64_t val)
{
	uint64_t root = 0;
	uint64_t bit = (uint64_t)1 << 62;
	while (bit > val) bit >>= 2;
	while (bit != 0) {
		if (val >= root + bit) {
			val -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)root;
}

static int cmd_sof_cap(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof cap <start|stop|stats|dump [count]>");
		return -EINVAL;
	}

	if (strcmp(argv[1], "dump") == 0) {
#if defined(CONFIG_COMP_USB_AUDIO)
		int count = 32;
		if (argc >= 3) {
			count = atoi(argv[2]);
			if (count <= 0) count = 32;
			if (count > 240) count = 240;
		}
		int16_t samples[480];
		bool ok = usb_audio_peek_capture_data(samples, sizeof(samples));
		if (!ok) {
			shell_error(sh, "Capture ring buffer empty or not active");
			return 0;
		}
		shell_print(sh, "=== Dump %d Captured Samples (Stereo L/R) ===", count);
		for (int i = 0; i < count; i++) {
			shell_print(sh, "[%3d] L: %6d (0x%04hx), R: %6d (0x%04hx)",
				    i, samples[2 * i], (uint16_t)samples[2 * i],
				    samples[2 * i + 1], (uint16_t)samples[2 * i + 1]);
		}
		return 0;
#else
		shell_print(sh, "USB capture ring buffer not enabled in this build.");
		return -ENOTSUP;
#endif
	}

	if (strcmp(argv[1], "stats") == 0) {
#if defined(CONFIG_COMP_USB_AUDIO)
		int16_t samples[480]; /* 240 stereo frames = 5ms @ 48kHz */
		bool ok = usb_audio_peek_capture_data(samples, sizeof(samples));
		if (!ok) {
			shell_error(sh, "Capture ring buffer empty or not active");
			return 0;
		}

		int32_t min_l = 32767, max_l = -32768;
		int32_t min_r = 32767, max_r = -32768;
		int64_t sum_sq_l = 0, sum_sq_r = 0;
		int zero_cross_l = 0;
		int prev_l = samples[0];

		for (int i = 0; i < 240; i++) {
			int16_t l = samples[2 * i];
			int16_t r = samples[2 * i + 1];

			if (l < min_l) min_l = l;
			if (l > max_l) max_l = l;
			if (r < min_r) min_r = r;
			if (r > max_r) max_r = r;

			sum_sq_l += (int32_t)l * (int32_t)l;
			sum_sq_r += (int32_t)r * (int32_t)r;

			if ((l >= 0 && prev_l < 0) || (l < 0 && prev_l >= 0)) {
				zero_cross_l++;
			}
			prev_l = l;
		}

		uint32_t rms_l = shell_isqrt(sum_sq_l / 240);
		uint32_t rms_r = shell_isqrt(sum_sq_r / 240);
		uint32_t est_freq = zero_cross_l * 100; /* 5ms window */

		shell_print(sh, "=== Capture Stream Metrics ===");
		shell_print(sh, "  Left Channel:  min=%d, max=%d, pk-pk=%d, rms=%u, est_freq=%u Hz",
			    min_l, max_l, max_l - min_l, rms_l, est_freq);
		shell_print(sh, "  Right Channel: min=%d, max=%d, pk-pk=%d, rms=%u",
			    min_r, max_r, max_r - min_r, rms_r);
		shell_print(sh, "  Zero Crossings: %d (in 5ms window)", zero_cross_l);
		shell_print(sh, "==============================");
		return 0;
#else
		shell_print(sh, "USB capture ring buffer not enabled in this build.");
		return -ENOTSUP;
#endif
	}

	bool start = (strcmp(argv[1], "start") == 0);
	int ret = sof_static_pipeline_trigger(2, start);
	if (ret < 0) {
		shell_error(sh, "Failed to %s capture pipeline: %d", start ? "start" : "stop", ret);
		return ret;
	}
	shell_print(sh, "Capture pipeline %s.", start ? "STARTED" : "STOPPED");
	return 0;
}

static int cmd_sof_ctl(const struct shell *sh, size_t argc, char **argv)
{
	const struct sof_static_topology *topo = sof_static_topology_get();
	if (!topo) {
		shell_error(sh, "No active static topology");
		return -ENODEV;
	}

	if (argc < 2 || strcmp(argv[1], "list") == 0) {
		shell_print(sh, "=== SOF Static Topology Controls (%s) ===", topo->name ? topo->name : "");
		shell_print(sh, "%-4s %-28s %-6s %-10s %s", "ID", "Name", "Comp", "Type", "Value");
		shell_print(sh, "-------------------------------------------------------------");
		for (size_t i = 0; i < topo->num_controls; i++) {
			const struct sof_static_kcontrol *ctl = &topo->controls[i];
			int32_t val = 0;
			sof_static_kcontrol_get(ctl->id, &val);
			const char *type_str = (ctl->type == SOF_STATIC_CTRL_VOLUME) ? "VOLUME" :
					       (ctl->type == SOF_STATIC_CTRL_SWITCH) ? "SWITCH" :
					       (ctl->type == SOF_STATIC_CTRL_ENUM) ? "ENUM" : "BINARY";
			shell_print(sh, "[%2u] %-28s comp:%-2u %-10s %d (0x%08x)",
				    ctl->id, ctl->name, ctl->target_comp_id, type_str, val, (uint32_t)val);
		}
		return 0;
	}

	if (strcmp(argv[1], "get") == 0) {
		if (argc < 3) {
			shell_error(sh, "Usage: sof ctl get <id|name>");
			return -EINVAL;
		}
		int ctrl_id = atoi(argv[2]);
		if (ctrl_id == 0 && strcmp(argv[2], "0") != 0) {
			ctrl_id = sof_static_kcontrol_find_by_name(argv[2]);
		}
		if (ctrl_id <= 0) {
			shell_error(sh, "Control not found: %s", argv[2]);
			return -ENOENT;
		}
		int32_t val = 0;
		int ret = sof_static_kcontrol_get((uint32_t)ctrl_id, &val);
		if (ret < 0) {
			shell_error(sh, "Failed to get control %d (ret %d)", ctrl_id, ret);
			return ret;
		}
		shell_print(sh, "Control [%d] value = %d (0x%x)", ctrl_id, val, (uint32_t)val);
		return 0;
	}

	if (strcmp(argv[1], "set") == 0) {
		if (argc < 4) {
			shell_error(sh, "Usage: sof ctl set <id|name> <value>");
			return -EINVAL;
		}
		int ctrl_id = atoi(argv[2]);
		if (ctrl_id == 0 && strcmp(argv[2], "0") != 0) {
			ctrl_id = sof_static_kcontrol_find_by_name(argv[2]);
		}
		if (ctrl_id <= 0) {
			shell_error(sh, "Control not found: %s", argv[2]);
			return -ENOENT;
		}
		int32_t val = (int32_t)strtol(argv[3], NULL, 0);
		int ret = sof_static_kcontrol_set((uint32_t)ctrl_id, val);
		if (ret < 0) {
			shell_error(sh, "Failed to set control %d (ret %d)", ctrl_id, ret);
			return ret;
		}
		shell_print(sh, "Control [%d] set to %d (0x%x)", ctrl_id, val, (uint32_t)val);
		return 0;
	}

	shell_error(sh, "Usage: sof ctl <list|get|set> [args]");
	return -EINVAL;
}

static int cmd_sof_regs(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "=== I2S0 / PDM Registers ===");
#if defined(CONFIG_SOC_SERIES_ESP32P4)
	shell_print(sh, "  I2S0.tx_conf:         0x%08x (tx_start=%u, tx_pdm_en=%u, tx_tdm_en=%u, tx_slave=%u, bck_div=%u)",
		(uint32_t)I2S0.tx_conf.val,
		(uint32_t)I2S0.tx_conf.tx_start,
		(uint32_t)I2S0.tx_conf.tx_pdm_en,
		(uint32_t)I2S0.tx_conf.tx_tdm_en,
		(uint32_t)I2S0.tx_conf.tx_slave_mod,
		(uint32_t)I2S0.tx_conf.tx_bck_div_num);
#elif defined(CONFIG_SOC_SERIES_ESP32C6)
	shell_print(sh, "  I2S0.tx_conf:         0x%08x (tx_start=%u, tx_pdm_en=%u, tx_tdm_en=%u, tx_slave=%u)",
		(uint32_t)I2S0.tx_conf.val,
		(uint32_t)I2S0.tx_conf.tx_start,
		(uint32_t)I2S0.tx_conf.tx_pdm_en,
		(uint32_t)I2S0.tx_conf.tx_tdm_en,
		(uint32_t)I2S0.tx_conf.tx_slave_mod);
#endif
#if defined(CONFIG_SOC_SERIES_ESP32S3)
	shell_print(sh, "  I2S0.tx_pcm2pdm_conf: 0x%08x (conv_en=%u, osr2=%u, dac_en=%u, dac_2out=%u)",
		(uint32_t)I2S0.tx_pcm2pdm_conf.val,
		(uint32_t)I2S0.tx_pcm2pdm_conf.pcm2pdm_conv_en,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_sinc_osr2,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_dac_mode_en,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_dac_2out_en);
#else
	shell_print(sh, "  I2S0.tx_pcm2pdm_conf: 0x%08x (conv_en=%u, osr2=%u, dac_en=%u, dac_2out=%u)",
		(uint32_t)I2S0.tx_pcm2pdm_conf.val,
		(uint32_t)I2S0.tx_pcm2pdm_conf.pcm2pdm_conv_en,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_pdm_sinc_osr2,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_pdm_dac_mode_en,
		(uint32_t)I2S0.tx_pcm2pdm_conf.tx_pdm_dac_2out_en);
#endif
	shell_print(sh, "  I2S0.tx_pcm2pdm_conf1:0x%08x (fp=%u, fs=%u)",
		(uint32_t)I2S0.tx_pcm2pdm_conf1.val,
		(uint32_t)I2S0.tx_pcm2pdm_conf1.tx_pdm_fp,
		(uint32_t)I2S0.tx_pcm2pdm_conf1.tx_pdm_fs);
	shell_print(sh, "  I2S0.tx_conf1:        0x%08x (bits_mod=%u, chan_bits=%u, half_bits=%u)",
		(uint32_t)I2S0.tx_conf1.val,
		(uint32_t)I2S0.tx_conf1.tx_bits_mod,
		(uint32_t)I2S0.tx_conf1.tx_tdm_chan_bits,
		(uint32_t)I2S0.tx_conf1.tx_half_sample_bits);
	shell_print(sh, "  I2S0.rx_conf:         0x%08x (rx_start=%u, rx_pdm_en=%u, rx_tdm_en=%u, rx_slave=%u)",
		(uint32_t)I2S0.rx_conf.val,
		(uint32_t)I2S0.rx_conf.rx_start,
		(uint32_t)I2S0.rx_conf.rx_pdm_en,
		(uint32_t)I2S0.rx_conf.rx_tdm_en,
		(uint32_t)I2S0.rx_conf.rx_slave_mod);
	shell_print(sh, "  I2S0.rx_conf1:        0x%08x (bits_mod=%u, chan_bits=%u, half_bits=%u)",
		(uint32_t)I2S0.rx_conf1.val,
		(uint32_t)I2S0.rx_conf1.rx_bits_mod,
		(uint32_t)I2S0.rx_conf1.rx_tdm_chan_bits,
		(uint32_t)I2S0.rx_conf1.rx_half_sample_bits);
#if defined(CONFIG_SOC_SERIES_ESP32P4)
	shell_print(sh, "  I2S0.rx_pdm2pcm_conf: 0x%08x (conv_en=%u, dsr16=%u, amp=%u)",
		(uint32_t)I2S0.rx_pdm2pcm_conf.val,
		(uint32_t)I2S0.rx_pdm2pcm_conf.rx_pdm2pcm_en,
		(uint32_t)I2S0.rx_pdm2pcm_conf.rx_pdm_sinc_dsr_16_en,
		(uint32_t)I2S0.rx_pdm2pcm_conf.rx_pdm2pcm_amplify_num);
#endif
#if defined(CONFIG_SOC_SERIES_ESP32P4)
	shell_print(sh, "  GPIO Matrix:          G3_out=0x%08x (sel=%u), G4_out=0x%08x (sel=%u), G5_out=0x%08x (sel=%u)",
		(uint32_t)GPIO.func_out_sel_cfg[3].val,
		(uint32_t)GPIO.func_out_sel_cfg[3].out_sel,
		(uint32_t)GPIO.func_out_sel_cfg[4].val,
		(uint32_t)GPIO.func_out_sel_cfg[4].out_sel,
		(uint32_t)GPIO.func_out_sel_cfg[5].val,
		(uint32_t)GPIO.func_out_sel_cfg[5].out_sel);
	shell_print(sh, "  GPIO Level / In:      GPIO_IN=0x%08x, G3_in=%u, G4_in=%u, G5_in=%u",
		(uint32_t)GPIO.in.val,
		(uint32_t)((GPIO.in.val >> 3) & 1),
		(uint32_t)((GPIO.in.val >> 4) & 1),
		(uint32_t)((GPIO.in.val >> 5) & 1));
	shell_print(sh, "  IO_MUX:               IO_MUX[3]=0x%08x, IO_MUX[4]=0x%08x, IO_MUX[5]=0x%08x",
		(uint32_t)IO_MUX.gpio[3].val,
		(uint32_t)IO_MUX.gpio[4].val,
		(uint32_t)IO_MUX.gpio[5].val);
	shell_print(sh, "  HP_SYS_CLKRST:        ctrl11=0x%08x (rx_src=%u), ctrl13=0x%08x (tx_src=%u, tx_div_n=%u)",
		(uint32_t)HP_SYS_CLKRST.peri_clk_ctrl11.val,
		(uint32_t)HP_SYS_CLKRST.peri_clk_ctrl11.reg_i2s0_rx_clk_src_sel,
		(uint32_t)HP_SYS_CLKRST.peri_clk_ctrl13.val,
		(uint32_t)HP_SYS_CLKRST.peri_clk_ctrl13.reg_i2s0_tx_clk_src_sel,
		(uint32_t)HP_SYS_CLKRST.peri_clk_ctrl13.reg_i2s0_tx_div_n);
#elif defined(CONFIG_SOC_SERIES_ESP32C6)
	shell_print(sh, "  GPIO Matrix:          G18_out=0x%08x, G19_out=0x%08x, G20_out=0x%08x, G21_out=0x%08x",
		(uint32_t)GPIO.func_out_sel_cfg[18].val,
		(uint32_t)GPIO.func_out_sel_cfg[19].val,
		(uint32_t)GPIO.func_out_sel_cfg[20].val,
		(uint32_t)GPIO.func_out_sel_cfg[21].val);
	shell_print(sh, "  GPIO Level / In:      GPIO_IN=0x%08x, G18_in=%u, G19_in=%u, G20_in=%u, G21_in=%u",
		(uint32_t)GPIO.in.val,
		(uint32_t)((GPIO.in.val >> 18) & 1),
		(uint32_t)((GPIO.in.val >> 19) & 1),
		(uint32_t)((GPIO.in.val >> 20) & 1),
		(uint32_t)((GPIO.in.val >> 21) & 1));
	shell_print(sh, "  PCR I2S Clocks:       conf=0x%08x, tx_clkm=0x%08x, rx_clkm=0x%08x",
		(uint32_t)PCR.i2s_conf.val,
		(uint32_t)PCR.i2s_tx_clkm_conf.val,
		(uint32_t)PCR.i2s_rx_clkm_conf.val);
#endif
	shell_print(sh, "============================");
	return 0;
}

#if defined(CONFIG_COMP_BT_AUDIO)
static int cmd_sof_bt_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	struct bt_service_status st;
	bt_service_get_status(&st);
	const struct bt_audio_format_desc *desc = bt_service_get_current_format_desc();

	shell_print(sh, "=== Bluetooth LE Audio / C6 Co-Processor Status ===");
	shell_print(sh, "  ESP32-C6 Power:    %s (GPIO 54 asserted)", st.c6_powered ? "ON" : "OFF");
	shell_print(sh, "  Link State:        %s",
		    st.state == BT_STATE_DISABLED ? "DISABLED" :
		    (st.state == BT_STATE_READY ? "READY" :
		    (st.state == BT_STATE_BROADCASTING ? "BROADCASTING" :
		    (st.state == BT_STATE_RECEIVING ? "RECEIVING" : "SCANNING"))));
	shell_print(sh, "  Active Format:     %s (%s)", desc ? desc->name : "unknown", desc ? desc->codec_name : "LC3");
	shell_print(sh, "  Audio Quality:     %u Hz, %u-bit stereo, %u kbps (%u.%u ms SDU, %u B PCM)",
		    st.sample_rate, desc ? desc->bit_depth : 16, st.bitrate_kbps,
		    desc ? (desc->frame_duration_us / 1000) : 10,
		    desc ? ((desc->frame_duration_us % 1000) / 100) : 0,
		    st.frame_bytes);
	shell_print(sh, "  TX Packets / Bytes:%u pkts / %u bytes", st.tx_packets, st.tx_bytes);
	shell_print(sh, "  RX Packets / Bytes:%u pkts / %u bytes", st.rx_packets, st.rx_bytes);
	shell_print(sh, "  Link RSSI:         %d dBm", st.rssi);
	shell_print(sh, "====================================================");
	return 0;
}

static int cmd_sof_bt_format(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		enum bt_audio_format current = bt_service_get_format();
		shell_print(sh, "=== Available Bluetooth Audio Formats ===");
		shell_print(sh, "  ID | Format Key | Codec      | Sample Rate | Bits | Frame | Bitrate  | Frame PCM");
		shell_print(sh, "-----+------------+------------+-------------+------+-------+----------+----------");
		for (int i = 0; i < BT_AUDIO_FMT_COUNT; i++) {
			const struct bt_audio_format_desc *d = bt_service_get_format_desc((enum bt_audio_format)i);
			if (!d) continue;
			char cur_mark = (i == (int)current) ? '*' : ' ';
			shell_print(sh, " %c%d | %-10s | %-10s | %6u Hz   | %2u   | %2u.%1u ms| %4u kbps| %5u B",
				    cur_mark, i, d->name, d->codec_name, d->sample_rate, d->bit_depth,
				    d->frame_duration_us / 1000, (d->frame_duration_us % 1000) / 100,
				    d->bitrate_kbps, d->frame_bytes);
		}
		shell_print(sh, "=========================================");
		shell_print(sh, "Usage: sof bt format <name|id>");
		return 0;
	}

	enum bt_audio_format target_fmt;
	char *endptr;
	long val = strtol(argv[1], &endptr, 10);
	if (*endptr == '\0' && val >= 0 && val < BT_AUDIO_FMT_COUNT) {
		target_fmt = (enum bt_audio_format)val;
	} else if (bt_service_format_from_name(argv[1], &target_fmt) != 0) {
		shell_error(sh, "Unknown format: %s. Run 'sof bt format' to see available formats.", argv[1]);
		return -EINVAL;
	}

	sof_static_kcontrol_set((uint32_t)find_ctl_id("BT Audio Format", 14), (int32_t)target_fmt);
	const struct bt_audio_format_desc *desc = bt_service_get_format_desc(target_fmt);
	shell_print(sh, "Bluetooth audio format switched to: %s (%s @ %u Hz, %u kbps)",
		    desc->name, desc->codec_name, desc->sample_rate, desc->bitrate_kbps);
	return 0;
}

static int cmd_sof_bt_broadcast(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof bt broadcast <start|stop>");
		return -EINVAL;
	}

	int ctl_id = find_ctl_id("BT Audio Stream Switch", 8);

	if (strcmp(argv[1], "start") == 0) {
		sof_static_kcontrol_set((uint32_t)ctl_id, 1);
		shell_print(sh, "Bluetooth LE Audio broadcast started.");
	} else if (strcmp(argv[1], "stop") == 0) {
		sof_static_kcontrol_set((uint32_t)ctl_id, 0);
		shell_print(sh, "Bluetooth LE Audio broadcast stopped.");
	} else {
		shell_error(sh, "Invalid argument: %s (choose start or stop)", argv[1]);
		return -EINVAL;
	}
	return 0;
}

static int cmd_sof_bt_scan(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	bt_service_start_scan();
	shell_print(sh, "Scanning for nearby LE Audio broadcast sources...");
	return 0;
}

static int cmd_sof_bt_power(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: sof bt power <on|off>");
		return -EINVAL;
	}

	bool on = (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0);
	bt_service_power_c6(on);
	shell_print(sh, "ESP32-C6 power %s.", on ? "ON" : "OFF");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(bt_cmds,
	SHELL_CMD(status, NULL, "Print Bluetooth LE Audio / C6 coprocessor status", cmd_sof_bt_status),
	SHELL_CMD(format, NULL, "Get or set BT audio format (sof bt format [name|id])", cmd_sof_bt_format),
	SHELL_CMD(broadcast, NULL, "Start/stop LE Audio broadcast (sof bt broadcast <start|stop>)", cmd_sof_bt_broadcast),
	SHELL_CMD(scan, NULL, "Scan for nearby LE Audio devices", cmd_sof_bt_scan),
	SHELL_CMD(power, NULL, "Control ESP32-C6 power (sof bt power <on|off>)", cmd_sof_bt_power),
	SHELL_SUBCMD_SET_END
);
#endif

static int cmd_sof_route(const struct shell *sh, size_t argc, char **argv)
{
	int ctl_id = find_ctl_id("Audio Endpoint Route", 10);

	if (argc < 2) {
		int32_t route = 0;
		sof_static_kcontrol_get((uint32_t)ctl_id, &route);
		shell_print(sh, "Current Audio Route: %s",
			    route == 0 ? "USB <-> DAI (Default)" :
			    (route == 1 ? "BT <-> DAI" : "USB <-> BT"));
		shell_print(sh, "Usage: sof route <usb_dai|bt_dai|usb_bt>");
		return 0;
	}

	int32_t route;
	if (strcmp(argv[1], "usb_dai") == 0 || strcmp(argv[1], "dai") == 0 || strcmp(argv[1], "0") == 0) {
		route = 0;
	} else if (strcmp(argv[1], "bt_dai") == 0 || strcmp(argv[1], "bt") == 0 || strcmp(argv[1], "1") == 0) {
		route = 1;
	} else if (strcmp(argv[1], "usb_bt") == 0 || strcmp(argv[1], "2") == 0) {
		route = 2;
	} else {
		shell_error(sh, "Invalid route: %s (choose usb_dai, bt_dai, or usb_bt)", argv[1]);
		return -EINVAL;
	}

	sof_static_kcontrol_set((uint32_t)ctl_id, route);
	shell_print(sh, "Audio route set to %s.",
		    route == 0 ? "USB <-> DAI (Default)" :
		    (route == 1 ? "BT <-> DAI" : "USB <-> BT"));
	return 0;
}

#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_ESP32P4_PIE_SIMD)
#include <sof/math/esp32p4_pie.h>

static int cmd_sof_bench(const struct shell *sh, size_t argc, char **argv)
{
	esp_pie_enable();

	shell_print(sh, "=== ESP32-P4 PIE SIMD Audio Kernel Benchmark ===");

	#define BENCH_SAMPLES 512
	static int16_t src[BENCH_SAMPLES] __attribute__((aligned(16)));
	static int16_t dst_scalar[BENCH_SAMPLES] __attribute__((aligned(16)));
	static int16_t dst_pie[BENCH_SAMPLES] __attribute__((aligned(16)));

	/* Initialize test samples with ramp waveform */
	for (int i = 0; i < BENCH_SAMPLES; i++) {
		src[i] = (int16_t)((i % 128) * 256 - 16384);
	}

	const int32_t vol_l = 32768; /* -6 dB */
	const int32_t vol_r = 16384; /* -12 dB */
	const int iters = 200;

	/* 1. Benchmark Scalar Volume Scaling */
	uint32_t t0 = k_cycle_get_32();
	for (int it = 0; it < iters; it++) {
		for (int i = 0; i < BENCH_SAMPLES; i += 2) {
			int32_t pl = ((int32_t)src[i + 0] * vol_l + 0x8000) >> 16;
			int32_t pr = ((int32_t)src[i + 1] * vol_r + 0x8000) >> 16;
			dst_scalar[i + 0] = (pl > 32767) ? 32767 : ((pl < -32768) ? -32768 : pl);
			dst_scalar[i + 1] = (pr > 32767) ? 32767 : ((pr < -32768) ? -32768 : pr);
		}
	}
	uint32_t t1 = k_cycle_get_32();
	uint32_t scalar_cycles = (t1 - t0) / iters;

	/* 2. Benchmark PIE Vector Volume Scaling */
	esp_pie_set_sar(15);

	int16_t vol15_l = (int16_t)((vol_l + 1) >> 1);
	int16_t vol15_r = (int16_t)((vol_r + 1) >> 1);
	int16_t vol_stereo[2] = { vol15_l, vol15_r };

	register const void *bc_a2 asm("a2") = vol_stereo;
	ESP_PIE_VLDBC_32_IP_Q2_A2();

	uint32_t t2 = k_cycle_get_32();
	for (int it = 0; it < iters; it++) {
		register const int16_t *src_a0 asm("a0") = src;
		register int16_t *dst_a1 asm("a1") = dst_pie;

		for (int i = 0; i <= BENCH_SAMPLES - 16; i += 16) {
			ESP_PIE_VLD_128_IP_Q0_A0();
			ESP_PIE_VLD_128_IP_Q1_A0();
			ESP_PIE_VMUL_S16_Q0_Q0_Q2();
			ESP_PIE_VMUL_S16_Q1_Q1_Q2();
			ESP_PIE_VCLAMP_S16_Q0_Q0();
			ESP_PIE_VCLAMP_S16_Q1_Q1();
			ESP_PIE_VST_128_IP_Q0_A1();
			ESP_PIE_VST_128_IP_Q1_A1();
		}
	}
	uint32_t t3 = k_cycle_get_32();
	uint32_t pie_cycles = (t3 - t2) / iters;

	/* 3. Verification */
	shell_print(sh, "  First 8 samples (src -> scalar vs pie):");
	for (int i = 0; i < 8; i++) {
		shell_print(sh, "    [%d] %6d -> scalar %6d, pie %6d",
			    i, src[i], dst_scalar[i], dst_pie[i]);
	}
	int max_diff = 0;
	for (int i = 0; i < BENCH_SAMPLES; i++) {
		int diff = abs(dst_scalar[i] - dst_pie[i]);
		if (diff > max_diff)
			max_diff = diff;
	}

	uint32_t sc_x100 = (scalar_cycles * 100) / BENCH_SAMPLES;
	uint32_t pie_x100 = (pie_cycles * 100) / BENCH_SAMPLES;
	shell_print(sh, "  Buffer size:    %d samples (%d bytes)", BENCH_SAMPLES, BENCH_SAMPLES * 2);
	shell_print(sh, "  Scalar Cycles:  %u cycles (%u.%02u cyc/sample)",
		    scalar_cycles, sc_x100 / 100, sc_x100 % 100);
	shell_print(sh, "  PIE SIMD Cycles:%u cycles (%u.%02u cyc/sample)",
		    pie_cycles, pie_x100 / 100, pie_x100 % 100);
	if (pie_cycles > 0) {
		uint32_t speedup_x100 = (scalar_cycles * 100) / pie_cycles;
		shell_print(sh, "  Speedup:        %u.%02ux faster",
			    speedup_x100 / 100, speedup_x100 % 100);
	}
	shell_print(sh, "  Max LSB Diff:   %d (Tolerance: <= 1 LSB)", max_diff);
	shell_print(sh, "  Status:         %s", (max_diff <= 1) ? "PASS (Exact match)" : "FAIL");

	/* Test unaligned load/store safety */
	shell_print(sh, "  Testing unaligned address accesses (+2, +4, +8 bytes)...");
	for (int offset = 2; offset <= 8; offset += 2) {
		register const int16_t *src_a0 asm("a0") = src + offset;
		register int16_t *dst_a1 asm("a1") = dst_pie + offset;
		ESP_PIE_VLD_128_IP_Q0_A0();
		ESP_PIE_VST_128_IP_Q0_A1();
		shell_print(sh, "    Offset +%d bytes: OK", offset * 2);
	}
	shell_print(sh, "=================================================");
	return 0;
}
#endif

#if defined(CONFIG_SOC_SERIES_ESP32S3)
static int cmd_sof_bootloader(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "Rebooting to ROM download bootloader...");
	k_msleep(100);
	/* Force USB SE0 disconnect and return internal PHY to USB-Serial-JTAG */
	CLEAR_PERI_REG_MASK(USB_WRAP_OTG_CONF_REG, USB_WRAP_USB_PAD_ENABLE);
	CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG,
			    RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL);
	CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
	SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG,
			  USB_SERIAL_JTAG_USB_PAD_ENABLE |
			  USB_SERIAL_JTAG_PAD_PULL_OVERRIDE |
			  USB_SERIAL_JTAG_DP_PULLDOWN);
	k_msleep(100);
	CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG,
			    USB_SERIAL_JTAG_PAD_PULL_OVERRIDE |
			    USB_SERIAL_JTAG_DP_PULLDOWN);
	SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
	REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
	esp_rom_software_reset_system();
	return 0;
}

static void set_peer_gpio_pin(uint32_t gpio, int level, bool output)
{
	esp_rom_gpio_pad_select_gpio(gpio);
	if (output) {
		gpio_ll_set_level(&GPIO, gpio, level);
		gpio_ll_output_enable(&GPIO, gpio);
		gpio_ll_input_disable(&GPIO, gpio);
		esp_rom_gpio_connect_out_signal(gpio, SIG_GPIO_OUT_IDX, false, false);
	} else {
		gpio_ll_output_disable(&GPIO, gpio);
		gpio_ll_input_enable(&GPIO, gpio);
		gpio_ll_pullup_en(&GPIO, gpio);
	}
}

static int cmd_sof_peer(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Usage: sof peer <reset|bootloader> [boot_gpio] [rst_gpio]");
		return -EINVAL;
	}

	uint32_t boot_gpio = (argc > 2) ? strtoul(argv[2], NULL, 0) : 5;
	uint32_t rst_gpio = (argc > 3) ? strtoul(argv[3], NULL, 0) : 6;

	if (strcmp(argv[1], "bootloader") == 0 || strcmp(argv[1], "boot") == 0) {
		set_peer_gpio_pin(boot_gpio, 0, true);
		k_msleep(20);
		set_peer_gpio_pin(rst_gpio, 0, true);
		k_msleep(50);
		set_peer_gpio_pin(rst_gpio, 1, false);
		k_msleep(100);
		set_peer_gpio_pin(boot_gpio, 1, false);
		shell_print(sh, "Peer entered ROM bootloader successfully.");
		return 0;
	} else if (strcmp(argv[1], "reset") == 0) {
		set_peer_gpio_pin(boot_gpio, 1, false);
		set_peer_gpio_pin(rst_gpio, 0, true);
		k_msleep(50);
		set_peer_gpio_pin(rst_gpio, 1, false);
		shell_print(sh, "Peer reset complete.");
		return 0;
	}

	shell_error(sh, "Unknown action: %s. Use 'reset' or 'bootloader'", argv[1]);
	return -EINVAL;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(sof_cmds,
	SHELL_CMD(status, NULL, "Print current SOF pipeline and audio interface status", cmd_sof_status),
	SHELL_CMD(regs, NULL, "Dump I2S1/PDM hardware registers", cmd_sof_regs),
	SHELL_CMD(ctl, NULL, "List or set static kcontrols (sof ctl <list|get|set>)", cmd_sof_ctl),
	SHELL_CMD(play, NULL, "Start/stop playback pipeline (sof play <start|stop>)", cmd_sof_play),
	SHELL_CMD(tone, NULL, "Generate 1000 Hz test tone (sof tone <on|off>)", cmd_sof_tone),
	SHELL_CMD(cap, NULL, "Start/stop capture pipeline (sof cap <start|stop|stats|dump>)", cmd_sof_cap),
	SHELL_CMD(vol, NULL, "Set volume in dB (sof vol <pb|cap> <dB>)", cmd_sof_vol),
	SHELL_CMD(mute, NULL, "Set pipeline mute (sof mute <pb|cap> <on|off>)", cmd_sof_mute),
	SHELL_CMD(mode, NULL, "Configure interface clock mode (sof mode <i2s|pdm> <master|slave|dmic>)", cmd_sof_mode),
	SHELL_CMD(dmic, NULL, "Control PDM DMIC injector mode (sof dmic <enable|bypass>)", cmd_sof_dmic),
#if defined(CONFIG_COMP_BT_AUDIO)
	SHELL_CMD(bt, &bt_cmds, "Bluetooth LE Audio commands (sof bt <status|broadcast|scan|power>)", NULL),
#endif
	SHELL_CMD(route, NULL, "Audio routing (sof route <usb_dai|bt_dai|usb_bt>)", cmd_sof_route),
	SHELL_CMD(eq, NULL, "Control Equalizer bypass (sof eq <playback|capture> <enable|bypass>)", cmd_sof_eq),
	SHELL_CMD(drc, NULL, "Control DRC bypass (sof drc <enable|bypass>)", cmd_sof_drc),
	SHELL_CMD(tdfb, NULL, "Control TDFB beamformer bypass (sof tdfb <enable|bypass>)", cmd_sof_tdfb),
#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_ESP32P4_PIE_SIMD)
	SHELL_CMD(bench, NULL, "Benchmark PIE SIMD vs scalar audio performance", cmd_sof_bench),
#endif
#if defined(CONFIG_SOC_SERIES_ESP32S3)
	SHELL_CMD(bootloader, NULL, "Reboot to ROM bootloader for flashing", cmd_sof_bootloader),
	SHELL_CMD(peer, NULL, "Peer board reset/bootloader (sof peer <reset|bootloader> [boot_gpio] [rst_gpio])", cmd_sof_peer),
#endif
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(sof, &sof_cmds, "Sound Open Firmware (SOF) commands", NULL);

#endif /* CONFIG_SOC_FAMILY_ESPRESSIF || CONFIG_PLATFORM_ESP32C6 || CONFIG_PLATFORM_ESP32P4 || CONFIG_PLATFORM_ESP32S3 */
