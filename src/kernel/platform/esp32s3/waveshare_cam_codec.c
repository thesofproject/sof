// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026 Sound Open Firmware (SOF) Project
 *
 * Hardware codec initialization for Waveshare ESP32-S3-CAM-OV5640:
 *   - CH32V003 I2C IO expander (0x24): EXIO4 controls NS4150B speaker PA
 *   - ES8311 mono audio DAC (0x18): Speaker playback via I2S0 DOUT (GPIO 14)
 *   - ES7210 quad audio ADC (0x40): Dual mic capture via I2S0 DIN (GPIO 13)
 */

#include <platform/waveshare_codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#if defined(CONFIG_I2C)

LOG_MODULE_REGISTER(waveshare_codec, CONFIG_SOF_LOG_LEVEL);

#define CH32V003_I2C_ADDR		0x24
#define CH32V003_REG_MODE		0x02
#define CH32V003_REG_OUTPUT		0x03
#define CH32V003_EXIO_PA_BIT		BIT(4)

#define ES8311_I2C_ADDR			0x18
#define ES7210_I2C_ADDR			0x40

struct es8311_clk_coeff {
	uint32_t mclk;
	uint32_t rate;
	uint8_t pre_div;
	uint8_t pre_multi;
	uint8_t adc_div;
	uint8_t dac_div;
	uint8_t fs_mode;
	uint8_t lrck_h;
	uint8_t lrck_l;
	uint8_t bclk_div;
	uint8_t adc_osr;
	uint8_t dac_osr;
};

static const struct es8311_clk_coeff s_es8311_coeffs[] = {
	{ 12288000, 48000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
	{ 11289600, 44100, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
	{  8192000, 32000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
	{  6144000, 24000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
	{  4096000, 16000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
	{  2048000,  8000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
};

struct es7210_clk_coeff {
	uint32_t mclk;
	uint32_t rate;
	uint8_t adc_div;
	uint8_t dll;
	uint8_t doubler;
	uint8_t osr;
	uint8_t lrck_h;
	uint8_t lrck_l;
};

static const struct es7210_clk_coeff s_es7210_coeffs[] = {
	{ 12288000, 48000, 0x01, 0x01, 0x01, 0x20, 0x01, 0x00 },
	{ 11289600, 44100, 0x01, 0x01, 0x01, 0x20, 0x01, 0x00 },
	{  8192000, 32000, 0x01, 0x01, 0x00, 0x20, 0x01, 0x00 },
	{  6144000, 24000, 0x01, 0x01, 0x01, 0x20, 0x01, 0x00 },
	{  4096000, 16000, 0x01, 0x01, 0x01, 0x20, 0x01, 0x00 },
	{  2048000,  8000, 0x01, 0x01, 0x01, 0x20, 0x01, 0x00 },
};

static const struct device *s_i2c_dev;
static uint8_t s_ch32_out_val = 0x67; /* EXIO0,1,2,5,6 HIGH; EXIO4 (PA_EN) LOW */
static bool s_codec_ready;
static uint32_t s_codec_rate;

static int reg_write(uint16_t addr, uint8_t reg, uint8_t val)
{
	return i2c_reg_write_byte(s_i2c_dev, addr, reg, val);
}

static int reg_read(uint16_t addr, uint8_t reg, uint8_t *val)
{
	return i2c_reg_read_byte(s_i2c_dev, addr, reg, val);
}

int waveshare_pa_enable(bool enable)
{
	if (!s_i2c_dev) {
		return -ENODEV;
	}

	if (enable) {
		s_ch32_out_val |= CH32V003_EXIO_PA_BIT;
	} else {
		s_ch32_out_val &= ~CH32V003_EXIO_PA_BIT;
	}

	int ret = reg_write(CH32V003_I2C_ADDR, CH32V003_REG_OUTPUT, s_ch32_out_val);
	if (ret < 0) {
		LOG_ERR("CH32V003 PA_EN=%d write failed: %d", enable, ret);
		return ret;
	}

	LOG_INF("Speaker PA %s (CH32V003 reg 0x03=0x%02x)", enable ? "ENABLED" : "DISABLED",
		s_ch32_out_val);
	return 0;
}

static int ch32v003_init(void)
{
	int ret;

	/* Configure all 8 expander pins as outputs */
	ret = reg_write(CH32V003_I2C_ADDR, CH32V003_REG_MODE, 0xFF);
	if (ret < 0) {
		LOG_ERR("CH32V003 mode init failed (addr 0x%02x): %d", CH32V003_I2C_ADDR, ret);
		return ret;
	}

	s_ch32_out_val = 0x67;
	ret = reg_write(CH32V003_I2C_ADDR, CH32V003_REG_OUTPUT, s_ch32_out_val);
	if (ret < 0) {
		LOG_ERR("CH32V003 output init failed: %d", ret);
		return ret;
	}

	LOG_INF("CH32V003 IO expander initialized at 0x%02x", CH32V003_I2C_ADDR);
	return 0;
}

static int es8311_set_rate(uint32_t sample_rate)
{
	const struct es8311_clk_coeff *c = NULL;
	uint32_t mclk = sample_rate * 256U;

	for (size_t i = 0; i < ARRAY_SIZE(s_es8311_coeffs); i++) {
		if (s_es8311_coeffs[i].rate == sample_rate && s_es8311_coeffs[i].mclk == mclk) {
			c = &s_es8311_coeffs[i];
			break;
		}
	}
	if (!c) {
		LOG_ERR("ES8311 unsupported rate %u Hz", sample_rate);
		return -EINVAL;
	}

	uint8_t regv = 0;
	int ret = 0;

	/* REG01: enable all clocks, MCLK from MCLK pin */
	ret |= reg_write(ES8311_I2C_ADDR, 0x01, 0x3F);

	/* REG02: pre_div and pre_multi */
	ret |= reg_read(ES8311_I2C_ADDR, 0x02, &regv);
	regv = (regv & 0x07) | ((c->pre_div - 1) << 5) | (c->pre_multi << 3);
	ret |= reg_write(ES8311_I2C_ADDR, 0x02, regv);

	/* REG03, REG04, REG05: OSR and ADC/DAC dividers */
	ret |= reg_write(ES8311_I2C_ADDR, 0x03, (c->fs_mode << 6) | c->adc_osr);
	ret |= reg_write(ES8311_I2C_ADDR, 0x04, c->dac_osr);
	ret |= reg_write(ES8311_I2C_ADDR, 0x05, ((c->adc_div - 1) << 4) | (c->dac_div - 1));

	/* REG06: BCLK divider */
	ret |= reg_read(ES8311_I2C_ADDR, 0x06, &regv);
	regv = (regv & 0xC0) | ((c->bclk_div - 1) & 0x1F);
	ret |= reg_write(ES8311_I2C_ADDR, 0x06, regv);

	/* REG07, REG08: LRCK divider */
	ret |= reg_read(ES8311_I2C_ADDR, 0x07, &regv);
	regv = (regv & 0xC0) | (c->lrck_h & 0x3F);
	ret |= reg_write(ES8311_I2C_ADDR, 0x07, regv);
	ret |= reg_write(ES8311_I2C_ADDR, 0x08, c->lrck_l);

	return ret ? -EIO : 0;
}

static int es8311_init(uint32_t sample_rate)
{
	uint8_t id1 = 0, id2 = 0;
	int ret;

	ret = reg_read(ES8311_I2C_ADDR, 0xFD, &id1);
	ret |= reg_read(ES8311_I2C_ADDR, 0xFE, &id2);
	if (ret < 0) {
		LOG_ERR("ES8311 not responding at 0x%02x (%d)", ES8311_I2C_ADDR, ret);
		return ret;
	}
	LOG_INF("ES8311 detected at 0x%02x (ID=0x%02x%02x)", ES8311_I2C_ADDR, id1, id2);

	/* Software reset and power-on */
	ret = reg_write(ES8311_I2C_ADDR, 0x00, 0x1F);
	k_msleep(20);
	ret |= reg_write(ES8311_I2C_ADDR, 0x00, 0x00);
	ret |= reg_write(ES8311_I2C_ADDR, 0x00, 0x80);
	if (ret < 0) {
		return -EIO;
	}

	ret = es8311_set_rate(sample_rate);
	if (ret < 0) {
		return ret;
	}

	/* Slave I2S, 16-bit SDP IN & OUT */
	uint8_t reg00 = 0;
	ret = reg_read(ES8311_I2C_ADDR, 0x00, &reg00);
	ret |= reg_write(ES8311_I2C_ADDR, 0x00, reg00 & 0xBF);
	ret |= reg_write(ES8311_I2C_ADDR, 0x09, 0x0C);
	ret |= reg_write(ES8311_I2C_ADDR, 0x0A, 0x0C);

	/* Power up analog circuitry & DAC output drive */
	ret |= reg_write(ES8311_I2C_ADDR, 0x0D, 0x01);
	ret |= reg_write(ES8311_I2C_ADDR, 0x0E, 0x02);
	ret |= reg_write(ES8311_I2C_ADDR, 0x12, 0x00);
	ret |= reg_write(ES8311_I2C_ADDR, 0x13, 0x10);
	ret |= reg_write(ES8311_I2C_ADDR, 0x1C, 0x6A);
	ret |= reg_write(ES8311_I2C_ADDR, 0x37, 0x08);

	/* Unmute DAC and set output volume to 0.0 dB unity (0xBF) to avoid internal DAC clipping */
	ret |= reg_write(ES8311_I2C_ADDR, 0x31, 0x00);
	ret |= reg_write(ES8311_I2C_ADDR, 0x32, 0xBF);

	if (ret < 0) {
		LOG_ERR("ES8311 configuration failed");
		return -EIO;
	}

	LOG_INF("ES8311 initialized (%u Hz, 16-bit I2S slave, vol=0xBF)", sample_rate);
	return 0;
}

static int es7210_set_rate(uint32_t sample_rate)
{
	const struct es7210_clk_coeff *c = NULL;
	uint32_t mclk = sample_rate * 256U;

	for (size_t i = 0; i < ARRAY_SIZE(s_es7210_coeffs); i++) {
		if (s_es7210_coeffs[i].rate == sample_rate && s_es7210_coeffs[i].mclk == mclk) {
			c = &s_es7210_coeffs[i];
			break;
		}
	}
	if (!c) {
		LOG_ERR("ES7210 unsupported rate %u Hz", sample_rate);
		return -EINVAL;
	}

	int ret = 0;
	ret |= reg_write(ES7210_I2C_ADDR, 0x07, c->osr);
	ret |= reg_write(ES7210_I2C_ADDR, 0x02, c->adc_div | (c->doubler << 6) | (c->dll << 7));
	ret |= reg_write(ES7210_I2C_ADDR, 0x04, c->lrck_h);
	ret |= reg_write(ES7210_I2C_ADDR, 0x05, c->lrck_l);

	return ret ? -EIO : 0;
}

static int es7210_init(uint32_t sample_rate)
{
	int ret;

	/* Probe and reset ES7210 */
	ret = reg_write(ES7210_I2C_ADDR, 0x00, 0xFF);
	if (ret < 0) {
		LOG_ERR("ES7210 not responding at 0x%02x (%d)", ES7210_I2C_ADDR, ret);
		return ret;
	}
	k_msleep(10);
	ret |= reg_write(ES7210_I2C_ADDR, 0x00, 0x32);

	/* Startup timing and HPF */
	ret |= reg_write(ES7210_I2C_ADDR, 0x09, 0x30);
	ret |= reg_write(ES7210_I2C_ADDR, 0x0A, 0x30);
	ret |= reg_write(ES7210_I2C_ADDR, 0x23, 0x2A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x22, 0x0A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x21, 0x2A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x20, 0x0A);

	/* 16-bit standard 2-channel I2S (non-TDM) */
	ret |= reg_write(ES7210_I2C_ADDR, 0x11, 0x60);
	ret |= reg_write(ES7210_I2C_ADDR, 0x12, 0x00);

	/* Analog power, 2.87V MIC bias, 30 dB MIC PGA gain */
	ret |= reg_write(ES7210_I2C_ADDR, 0x40, 0xC3);
	ret |= reg_write(ES7210_I2C_ADDR, 0x41, 0x70);
	ret |= reg_write(ES7210_I2C_ADDR, 0x42, 0x70);
	ret |= reg_write(ES7210_I2C_ADDR, 0x43, 0x1A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x44, 0x1A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x45, 0x1A);
	ret |= reg_write(ES7210_I2C_ADDR, 0x46, 0x1A);

	/* Power on MIC1-4 */
	ret |= reg_write(ES7210_I2C_ADDR, 0x47, 0x08);
	ret |= reg_write(ES7210_I2C_ADDR, 0x48, 0x08);
	ret |= reg_write(ES7210_I2C_ADDR, 0x49, 0x08);
	ret |= reg_write(ES7210_I2C_ADDR, 0x4A, 0x08);

	if (ret < 0) {
		return -EIO;
	}

	ret = es7210_set_rate(sample_rate);
	if (ret < 0) {
		return ret;
	}

	/* Power down DLL, power on MIC bias/ADC/PGA, enable device */
	ret |= reg_write(ES7210_I2C_ADDR, 0x06, 0x04);
	ret |= reg_write(ES7210_I2C_ADDR, 0x4B, 0x0F);
	ret |= reg_write(ES7210_I2C_ADDR, 0x4C, 0x0F);
	ret |= reg_write(ES7210_I2C_ADDR, 0x00, 0x71);
	ret |= reg_write(ES7210_I2C_ADDR, 0x00, 0x41);

	/* Digital ADC gain: 0xBF = 0 dB */
	ret |= reg_write(ES7210_I2C_ADDR, 0x1B, 0xBF);
	ret |= reg_write(ES7210_I2C_ADDR, 0x1C, 0xBF);
	ret |= reg_write(ES7210_I2C_ADDR, 0x1D, 0xBF);
	ret |= reg_write(ES7210_I2C_ADDR, 0x1E, 0xBF);

	if (ret < 0) {
		LOG_ERR("ES7210 configuration failed");
		return -EIO;
	}

	LOG_INF("ES7210 initialized at 0x%02x (%u Hz, 16-bit I2S, 30 dB mic gain)",
		ES7210_I2C_ADDR, sample_rate);
	return 0;
}

int waveshare_codec_init(uint32_t sample_rate)
{
	s_i2c_dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(i2c0));
	if (!s_i2c_dev || !device_is_ready(s_i2c_dev)) {
		LOG_ERR("I2C0 device not ready");
		return -ENODEV;
	}

	int ret = ch32v003_init();
	if (ret < 0) {
		return ret;
	}

	ret = es8311_init(sample_rate);
	if (ret < 0) {
		return ret;
	}

	ret = es7210_init(sample_rate);
	if (ret < 0) {
		return ret;
	}

	ret = waveshare_pa_enable(true);
	if (ret < 0) {
		return ret;
	}

	s_codec_ready = true;
	s_codec_rate = sample_rate;
	return 0;
}

int waveshare_codec_set_rate(uint32_t sample_rate)
{
	if (!s_codec_ready || sample_rate == s_codec_rate) {
		return 0;
	}

	int ret = es8311_set_rate(sample_rate);
	ret |= es7210_set_rate(sample_rate);
	if (!ret) {
		s_codec_rate = sample_rate;
	}
	return ret ? -EIO : 0;
}

int waveshare_mic_mask(uint8_t mask)
{
	if (!s_codec_ready) {
		return -EAGAIN;
	}

	int ret = 0;

	/* ES7210 MIC1/MIC2 PGA gain: 0x1A = 30 dB enabled, 0x00 = PGA disabled (~-30 dB) */
	ret |= reg_write(ES7210_I2C_ADDR, 0x43, (mask & 0x01U) ? 0x1A : 0x00);
	ret |= reg_write(ES7210_I2C_ADDR, 0x44, (mask & 0x02U) ? 0x1A : 0x00);
	return ret ? -EIO : 0;
}

#endif /* CONFIG_I2C */
