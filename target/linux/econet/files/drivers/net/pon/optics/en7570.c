// SPDX-License-Identifier: GPL-2.0-only
/*
 * EcoNet EN7570 laser driver and limiting amplifier
 *
 * Copyright (C) 2026 Cristian Papa <pcristian292@gmail.com>
 *
 * Based on the en7570 driver of https://github.com/openwrt/openwrt/pull/27122,
 * in the form of the en7571 driver by John Crispin <john@phrozen.org>
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/pon/optics.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define EN7570_TIAMUX			0x000
#define EN7570_TIAMUX_SEL		GENMASK(3, 1)
#define EN7570_TIAMUX_SEL_MPD		0
#define EN7570_TIAMUX_SEL_TIASD		1
#define EN7570_TIAMUX_SEL_TIAFLT	4

#define EN7570_TIA_CFG			0x001
#define EN7570_TIA_CFG_GAIN		GENMASK(7, 6)

/* The targets of the power control loop, in codes of the monitor diode. */
#define EN7570_MPD_TARGET		0x004
#define EN7570_MPD_TARGET_P1		GENMASK(9, 0)
#define EN7570_MPD_TARGET_P0		GENMASK(25, 16)

#define EN7570_TGEN_DELAY		0x008
#define EN7570_TGEN_DELAY_SWEEP		0x66
#define EN7570_TGEN_DELAY_GPON		0x9a
#define EN7570_TGEN_T1C			0x009
#define EN7570_TGEN_T0C			0x00a
#define EN7570_TGEN_TIMER_SWEEP		0x7f
#define EN7570_TGEN_CTRL		0x00b
#define EN7570_TGEN_CTRL_RESET		BIT(5)
#define EN7570_TGEN_CTRL_ERC_EN		BIT(3)
#define EN7570_TGEN_CTRL_LATCH		BIT(0)
#define EN7570_TGEN_COUNT		0x010

#define EN7570_TIASD_LO			0x00c
#define EN7570_TIASD_HI			0x00d
#define EN7570_TIASD_HI_BIT8		BIT(0)
#define EN7570_TIASD_MAX		0x1ff

#define EN7570_LA_PWD			0x014
#define EN7570_LA_PWD_RX_HIGHZ		BIT(4)
#define EN7570_RSSI_CFG			0x015
#define EN7570_RSSI_CFG_VMODE		BIT(6)
#define EN7570_RSSI_CFG_CAL		BIT(4)
#define EN7570_RSSI_GAIN		0x016
#define EN7570_RSSI_GAIN_SEL		GENMASK(2, 0)
#define EN7570_RSSI_GAIN_MAX		5

#define EN7570_SVADC_MUX		0x024
#define EN7570_SVADC_MUX_SEL		GENMASK(4, 1)
#define EN7570_SVADC_MUX_VCC		0
#define EN7570_SVADC_MUX_RSSI		1
#define EN7570_SVADC_MUX_MPD		2
#define EN7570_SVADC_MUX_BG_1V76	3
#define EN7570_SVADC_MUX_TEMP		4
#define EN7570_SVADC_REF		0x025
#define EN7570_SVADC_REF_BG_0V875	(BIT(6) | GENMASK(3, 2))
#define EN7570_SVADC_REV1		0x026
#define EN7570_SVADC_REV1_LOS		BIT(6)
#define EN7570_SVADC_REV1_TIASD		BIT(4)
#define EN7570_SVADC_REV2		0x027
#define EN7570_SVADC_REV2_LOS		BIT(2)

#define EN7570_APD_DAC			0x030
#define EN7570_APD_DAC_MAX		0xff
#define EN7570_APD_CTRL			0x031
#define EN7570_APD_CTRL_EN		BIT(0)
#define EN7570_APD_START		0x032
#define EN7570_APD_START_SOFT		BIT(5)

#define EN7570_SAFE_CTRL		0x101
#define EN7570_SAFE_CTRL_RESET		BIT(6)

#define EN7570_LOS_CAL			0x11c
#define EN7570_LOS_CAL_TRIG		BIT(0)
#define EN7570_LOS_STABLE		0x11d
#define EN7570_LOS_STABLE_CNT		GENMASK(4, 0)
#define EN7570_LOS_STABLE_CNT_INIT	0x1f
#define EN7570_LOS_SD_THLD		0x11e
#define EN7570_LOS_LOS_THLD		0x11f
#define EN7570_LOS_THLD			GENMASK(6, 0)
#define EN7570_LOS_SD_THLD_DEFAULT	0x30
#define EN7570_LOS_LOS_THLD_DEFAULT	0x20
#define EN7570_LOS_COUNT		0x120
#define EN7570_LOS_COUNT_VAL		GENMASK(6, 0)
#define EN7570_LOS_COUNT_INIT		0x05
#define EN7570_LOS_CONFIDENCE		0x121
#define EN7570_LOS_CONFIDENCE_VAL	GENMASK(4, 0)
#define EN7570_LOS_CONFIDENCE_INIT	0x1f

#define EN7570_IBIAS_SEED		0x138
#define EN7570_IBIAS_CTRL		0x13c
#define EN7570_IMOD_SEED		0x148
#define EN7570_IMOD_CTRL		0x14c
#define EN7570_CURRENT_SEED		GENMASK(11, 0)
#define EN7570_CURRENT_LOOP		GENMASK(1, 0)
#define EN7570_CURRENT_LOOP_CLOSED	1
#define EN7570_CURRENT_NOW		GENMASK(27, 16)

#define EN7570_SVADC_DATA		0x154
#define EN7570_SVADC_LATCH		0x159
#define EN7570_SVADC_LATCH_TRIG		BIT(4)

/* The EN7571 has the same ID1, but its ID2 starts at 3. */
#define EN7570_ID2			0x15c
#define EN7570_ID2_MAX			0x02
#define EN7570_ID1			0x170
#define EN7570_ID1_VAL			0x03

#define EN7570_ROGUE_CTRL		0x169
#define EN7570_ROGUE_CTRL_CLEAR		BIT(0)

#define EN7570_ERC_FILTER		0x16c
#define EN7570_ERC_FILTER_EN		0x16f
#define EN7570_ERC_FILTER_EN_SET	BIT(0)

#define EN7570_SW_RESET			0x300
#define EN7570_SW_RESET_SEL		GENMASK(2, 0)
#define EN7570_SW_RESET_TRIG		1

#define EN7570_CAL_SIZE			160
#define EN7570_CAL_WORDS		(EN7570_CAL_SIZE / sizeof(u32))
#define EN7570_CAL_ERASED		0xffffffff
#define EN7570_CAL_HALF_ERASED		0xffff
#define EN7570_CAL_LO			GENMASK(15, 0)
#define EN7570_CAL_HI			GENMASK(31, 16)

#define EN7570_CAL_IBIAS		0x000
#define EN7570_CAL_IMOD			0x004
#define EN7570_CAL_CURRENT_MAX		0xfff
#define EN7570_CAL_P0_TARGET		0x008
#define EN7570_CAL_P1_TARGET		0x00c
#define EN7570_CAL_TARGET_MAX		0x3ff
#define EN7570_CAL_APD_SLOPE_UP		0x010
#define EN7570_CAL_APD_SLOPE_DN		0x014
#define EN7570_CAL_APD_KNEE		0x018
#define EN7570_CAL_APD_PERIOD		0x01c
#define EN7570_CAL_LOS_SD		0x020
#define EN7570_CAL_LOS_LOS		0x024
#define EN7570_CAL_TIA_GAIN		0x028
/*
 * With a value in both upper halves, these two words are the voltages of four
 * DAC codes. Else they are the step of the DAC and the voltage of its code 0.
 */
#define EN7570_CAL_APD_VOLT_A		0x030
#define EN7570_CAL_APD_VOLT_B		0x034
#define EN7570_CAL_TX_POWER_1		0x040
#define EN7570_CAL_TX_POWER_2		0x044
#define EN7570_CAL_RX_POWER_1		0x050
#define EN7570_CAL_RX_POWER_2		0x054
#define EN7570_CAL_RX_POWER_3		0x058
#define EN7570_CAL_LOOP			0x070
#define EN7570_CAL_LOOP_SINGLE		0x80000000
#define EN7570_CAL_LOOP_OPEN		0xc0000000
#define EN7570_CAL_TEMP			0x080
#define EN7570_CAL_TEMP_OFFSET		0x084
#define EN7570_CAL_MAGIC		0x094
#define EN7570_CAL_MAGIC_PROFILE	GENMASK(31, 24)
#define EN7570_CAL_MAGIC_CHIP		GENMASK(23, 0)
#define EN7570_CAL_MAGIC_EN7570		0x050700
#define EN7570_CAL_PROFILE_GPON		0x07
#define EN7570_CAL_TGEN_DELAY		0x098
#define EN7570_CAL_TGEN_DELAY_VAL	GENMASK(7, 0)
#define EN7570_CAL_TGEN			0x09c
#define EN7570_CAL_TGEN_T1C		GENMASK(23, 16)
#define EN7570_CAL_TGEN_T0C		GENMASK(7, 0)

#define EN7570_RESET_SETTLE_US		1000
#define EN7570_MUX_SETTLE_US		1000
#define EN7570_TGEN_SETTLE_MS		10
#define EN7570_BANDGAP_SAMPLES		8
#define EN7570_TEMP_SAMPLES		8
#define EN7570_RSSI_SAMPLES		4

#define EN7570_TGEN_SWEEPS		32
/*
 * Without the test pattern the counters stop at 1, and a timer that never
 * fires stays at its start value.
 */
#define EN7570_TGEN_COUNT_MIN		0x02
#define EN7570_TGEN_COUNT_MAX		(EN7570_TGEN_TIMER_SWEEP - 1)

#define EN7570_BG_1V76_NV		1760000000LL
#define EN7570_BG_0V875_NV		875000000LL
#define EN7570_BG_1V76_UV		1760000
#define EN7570_BG_SPREAD_MIN		0x60
#define EN7570_NV_PER_UV		1000

#define EN7570_TEMP_OFFSET_X10		4958
#define EN7570_TEMP_SLOPE_X10		3275
#define EN7570_TEMP_SLOPE_DIV		10000
#define EN7570_TEMP_MIN_MC		(-50000)
#define EN7570_TEMP_MAX_MC		150000
#define EN7570_BOSA_OFFSET_MC		5000
#define EN7570_VCC_DIVIDER		2

#define EN7570_APD_KNEE_TEMP_MC		25000
#define EN7570_APD_KNEE_MV		35000
#define EN7570_APD_SLOPE_UP_UV		100000
#define EN7570_APD_SLOPE_DN_UV		70000
#define EN7570_APD_SLOPE_UV_PER_LSB	10000
#define EN7570_APD_KNEE_MV_PER_LSB	10
#define EN7570_APD_MV_PER_LSB		100
#define EN7570_APD_POINTS		4
#define EN7570_APD_CODES_PER_POINT	64
#define EN7570_APD_ZERO_MV		30000
#define EN7570_APD_ZERO_MV_PER_LSB	10
#define EN7570_APD_STEP_UV		93750
#define EN7570_APD_STEP_UV_PER_LSB	1000
#define EN7570_APD_PERIOD_S		600
#define EN7570_APD_PERIOD_MIN_S		10
#define EN7570_APD_PERIOD_MAX_S		3600

#define EN7570_TXSD_P0_SHIFT		2
#define EN7570_TXSD_TARGET_DIV		20
#define EN7570_TXSD_DELTA_MUL		7
#define EN7570_TXSD_DELTA_DIV		3

#define EN7570_RSSI_NOISE_MARGIN	0x32

#define EN7570_BIAS_NA_PER_LSB		24420
#define EN7570_NA_PER_MA		1000000

#define EN7570_TX_POWER_UW_PER_LSB	10
#define EN7570_RX_POWER_LSB_PER_UW	100

enum en7570_mode {
	EN7570_MODE_LOS_ONLY,
	EN7570_MODE_RX_ONLY,
	EN7570_MODE_FULL,
};

enum en7570_power_channel {
	EN7570_POWER_TX,
	EN7570_POWER_RX,
};

struct en7570_step {
	u16 reg;
	u8 mask;
	u8 val;
};

struct en7570 {
	struct pon_optics optics;
	struct device *dev;
	struct regmap *map;
	struct mutex lock;
	struct delayed_work apd_work;
	enum en7570_mode mode;
	u32 cal[EN7570_CAL_WORDS];
	s64 adc_slope_nv;
	s32 adc_offset_uv;
	s32 temp_offset_x10;
	s32 temp_slope_x10;
	s32 bosa_offset_mc;
	s32 apd_slope_up_uv;
	s32 apd_slope_dn_uv;
	s32 apd_knee_mv;
	u32 apd_period_s;
	u32 mpd_dark;
	u32 rssi_vref;
};

static const struct regmap_config en7570_regmap = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = EN7570_SW_RESET + 3,
};

static const u8 en7570_erc_filter[] = { 0xff, 0xa7, 0x58 };

static const struct en7570_step en7570_apd_steps[] = {
	{ EN7570_APD_START, EN7570_APD_START_SOFT, EN7570_APD_START_SOFT },
	{ EN7570_APD_CTRL, EN7570_APD_CTRL_EN, EN7570_APD_CTRL_EN },
};

static const struct en7570_step en7570_los_steps[] = {
	{ EN7570_LOS_CAL, EN7570_LOS_CAL_TRIG, EN7570_LOS_CAL_TRIG },
	{ EN7570_LOS_STABLE, EN7570_LOS_STABLE_CNT,
	  EN7570_LOS_STABLE_CNT_INIT },
	{ EN7570_SVADC_REV2, EN7570_SVADC_REV2_LOS, EN7570_SVADC_REV2_LOS },
	{ EN7570_SVADC_REV1, EN7570_SVADC_REV1_LOS, EN7570_SVADC_REV1_LOS },
	{ EN7570_LOS_CONFIDENCE, EN7570_LOS_CONFIDENCE_VAL,
	  EN7570_LOS_CONFIDENCE_INIT },
	{ EN7570_LOS_COUNT, EN7570_LOS_COUNT_VAL, EN7570_LOS_COUNT_INIT },
};

static const struct en7570_step en7570_loop_steps[] = {
	{ EN7570_IBIAS_CTRL, EN7570_CURRENT_LOOP, EN7570_CURRENT_LOOP_CLOSED },
	{ EN7570_IMOD_CTRL, EN7570_CURRENT_LOOP, EN7570_CURRENT_LOOP_CLOSED },
	{ EN7570_ROGUE_CTRL, EN7570_ROGUE_CTRL_CLEAR, EN7570_ROGUE_CTRL_CLEAR },
	{ EN7570_SAFE_CTRL, EN7570_SAFE_CTRL_RESET, EN7570_SAFE_CTRL_RESET },
};

static const struct en7570_step en7570_quiesce_steps[] = {
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_ERC_EN, 0 },
	{ EN7570_IBIAS_CTRL, EN7570_CURRENT_LOOP, 0 },
	{ EN7570_IMOD_CTRL, EN7570_CURRENT_LOOP, 0 },
};

static const struct en7570_step en7570_tgen_sweep_steps[] = {
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_ERC_EN, 0 },
	{ EN7570_TGEN_DELAY, U8_MAX, EN7570_TGEN_DELAY_SWEEP },
	{ EN7570_TGEN_T1C, U8_MAX, EN7570_TGEN_TIMER_SWEEP },
	{ EN7570_TGEN_T0C, U8_MAX, EN7570_TGEN_TIMER_SWEEP },
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_RESET, EN7570_TGEN_CTRL_RESET },
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_RESET, 0 },
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_LATCH, EN7570_TGEN_CTRL_LATCH },
	{ EN7570_TGEN_CTRL, EN7570_TGEN_CTRL_LATCH, 0 },
};

static const u32 en7570_rssi_gain_factor[EN7570_RSSI_GAIN_MAX + 1] = {
	1, 4, 16, 64, 128, 256,
};

static struct en7570 *en7570_from_optics(struct pon_optics *optics)
{
	return container_of(optics, struct en7570, optics);
}

static u32 en7570_cal(const struct en7570 *priv, unsigned int offset)
{
	return priv->cal[offset / sizeof(u32)];
}

/* Many bits are triggers, so write them even if they read as set. */
static int en7570_steps_run(struct en7570 *priv,
			    const struct en7570_step *steps, unsigned int num)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = regmap_write_bits(priv->map, steps[i].reg,
					steps[i].mask, steps[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

static int en7570_read16(struct en7570 *priv, unsigned int reg, u32 *val)
{
	u8 buf[sizeof(u16)];
	int ret;

	ret = regmap_bulk_read(priv->map, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le16(buf);

	return 0;
}

static int en7570_write16(struct en7570 *priv, unsigned int reg, u16 val)
{
	u8 buf[sizeof(u16)];

	put_unaligned_le16(val, buf);

	return regmap_bulk_write(priv->map, reg, buf, sizeof(buf));
}

static int en7570_read32(struct en7570 *priv, unsigned int reg, u32 *val)
{
	u8 buf[sizeof(u32)];
	int ret;

	ret = regmap_bulk_read(priv->map, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le32(buf);

	return 0;
}

static int en7570_write32(struct en7570 *priv, unsigned int reg, u32 val)
{
	u8 buf[sizeof(u32)];

	put_unaligned_le32(val, buf);

	return regmap_bulk_write(priv->map, reg, buf, sizeof(buf));
}

static int en7570_detect(struct en7570 *priv)
{
	unsigned int id1, id2;
	int ret;

	ret = regmap_read(priv->map, EN7570_ID1, &id1);
	if (ret)
		return ret;

	ret = regmap_read(priv->map, EN7570_ID2, &id2);
	if (ret)
		return ret;

	if (id1 != EN7570_ID1_VAL || id2 > EN7570_ID2_MAX)
		return -ENODEV;

	return 0;
}

static bool en7570_cal_magic_valid(u32 magic)
{
	return FIELD_GET(EN7570_CAL_MAGIC_CHIP, magic) ==
	       EN7570_CAL_MAGIC_EN7570;
}

static int en7570_cal_import(struct en7570 *priv, const u8 *data)
{
	const u8 *magic = data + EN7570_CAL_MAGIC;
	bool le = en7570_cal_magic_valid(get_unaligned_le32(magic));
	bool be = en7570_cal_magic_valid(get_unaligned_be32(magic));
	unsigned int i;

	if (le == be)
		return -EINVAL;

	for (i = 0; i < EN7570_CAL_WORDS; i++) {
		const u8 *word = data + i * sizeof(u32);

		priv->cal[i] = le ? get_unaligned_le32(word) :
				    get_unaligned_be32(word);
	}

	return 0;
}

static int en7570_cal_get(struct en7570 *priv)
{
	struct nvmem_cell *cell;
	size_t len;
	void *data;
	int ret;

	cell = nvmem_cell_get(priv->dev, "calibration");
	if (IS_ERR(cell))
		return dev_err_probe(priv->dev, PTR_ERR(cell),
				     "no calibration nvmem cell\n");

	data = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(data))
		return dev_err_probe(priv->dev, PTR_ERR(data),
				     "cannot read the calibration\n");

	if (len < EN7570_CAL_SIZE) {
		kfree(data);
		return dev_err_probe(priv->dev, -EINVAL,
				     "calibration is %zu bytes\n", len);
	}

	ret = en7570_cal_import(priv, data);
	kfree(data);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "calibration has no EN7570 magic\n");

	return 0;
}

static void en7570_cal_apply(struct en7570 *priv)
{
	u32 word;

	priv->bosa_offset_mc = EN7570_BOSA_OFFSET_MC;
	priv->temp_offset_x10 = EN7570_TEMP_OFFSET_X10;
	priv->temp_slope_x10 = EN7570_TEMP_SLOPE_X10;
	priv->apd_slope_up_uv = EN7570_APD_SLOPE_UP_UV;
	priv->apd_slope_dn_uv = EN7570_APD_SLOPE_DN_UV;
	priv->apd_knee_mv = EN7570_APD_KNEE_MV;
	priv->apd_period_s = EN7570_APD_PERIOD_S;

	word = en7570_cal(priv, EN7570_CAL_TEMP);
	if (FIELD_GET(EN7570_CAL_HI, word) != EN7570_CAL_HALF_ERASED)
		priv->temp_slope_x10 = FIELD_GET(EN7570_CAL_HI, word);
	if (FIELD_GET(EN7570_CAL_LO, word) != EN7570_CAL_HALF_ERASED)
		priv->temp_offset_x10 = FIELD_GET(EN7570_CAL_LO, word);

	word = en7570_cal(priv, EN7570_CAL_TEMP_OFFSET);
	if (FIELD_GET(EN7570_CAL_LO, word) != EN7570_CAL_HALF_ERASED)
		priv->bosa_offset_mc =
			(s16)FIELD_GET(EN7570_CAL_LO, word) * 1000;

	word = en7570_cal(priv, EN7570_CAL_APD_SLOPE_UP);
	if (word != EN7570_CAL_ERASED)
		priv->apd_slope_up_uv = word * EN7570_APD_SLOPE_UV_PER_LSB;

	word = en7570_cal(priv, EN7570_CAL_APD_SLOPE_DN);
	if (word != EN7570_CAL_ERASED)
		priv->apd_slope_dn_uv = word * EN7570_APD_SLOPE_UV_PER_LSB;

	word = en7570_cal(priv, EN7570_CAL_APD_KNEE);
	if (word != EN7570_CAL_ERASED)
		priv->apd_knee_mv = word * EN7570_APD_KNEE_MV_PER_LSB;

	word = en7570_cal(priv, EN7570_CAL_APD_PERIOD);
	if (word != EN7570_CAL_ERASED)
		priv->apd_period_s = clamp(word, EN7570_APD_PERIOD_MIN_S,
					   EN7570_APD_PERIOD_MAX_S);
}

static int en7570_reset(struct en7570 *priv)
{
	int ret;

	ret = regmap_write_bits(priv->map, EN7570_SW_RESET,
				EN7570_SW_RESET_SEL, EN7570_SW_RESET_TRIG);
	if (ret)
		return ret;

	usleep_range(EN7570_RESET_SETTLE_US, 2 * EN7570_RESET_SETTLE_US);

	return 0;
}

static int en7570_adc_read(struct en7570 *priv, unsigned int samples,
			   u32 *code)
{
	unsigned int i;
	u32 sum = 0;
	u32 one;
	int ret;

	for (i = 0; i < samples; i++) {
		ret = regmap_write_bits(priv->map, EN7570_SVADC_LATCH,
					EN7570_SVADC_LATCH_TRIG,
					EN7570_SVADC_LATCH_TRIG);
		if (ret)
			return ret;

		ret = en7570_read16(priv, EN7570_SVADC_DATA, &one);
		if (ret)
			return ret;

		sum += one;
	}

	*code = DIV_ROUND_CLOSEST(sum, samples);

	return 0;
}

static int en7570_adc_sample(struct en7570 *priv, unsigned int reg, u8 mask,
			     u8 sel, unsigned int samples, u32 *code)
{
	int ret, err;

	ret = regmap_write_bits(priv->map, reg, mask, sel);
	if (!ret)
		ret = en7570_adc_read(priv, samples, code);

	err = regmap_write_bits(priv->map, reg, mask, 0);

	return ret ? ret : err;
}

static int en7570_adc_channel_sample(struct en7570 *priv, u8 channel,
				     unsigned int samples, u32 *code)
{
	return en7570_adc_sample(priv, EN7570_SVADC_MUX, EN7570_SVADC_MUX_SEL,
				 FIELD_PREP(EN7570_SVADC_MUX_SEL, channel),
				 samples, code);
}

static s32 en7570_adc_uv(const struct en7570 *priv, u32 code)
{
	return div_s64(priv->adc_slope_nv * code, EN7570_NV_PER_UV) +
	       priv->adc_offset_uv;
}

static int en7570_adc_calibrate(struct en7570 *priv)
{
	u32 high, low;
	int ret;

	ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_BG_1V76,
					EN7570_BANDGAP_SAMPLES, &high);
	if (ret)
		return ret;

	ret = en7570_adc_sample(priv, EN7570_SVADC_REF,
				EN7570_SVADC_REF_BG_0V875,
				EN7570_SVADC_REF_BG_0V875,
				EN7570_BANDGAP_SAMPLES, &low);
	if (ret)
		return ret;

	if (high <= low + EN7570_BG_SPREAD_MIN)
		return -ERANGE;

	priv->adc_slope_nv = div_s64(EN7570_BG_1V76_NV - EN7570_BG_0V875_NV,
				     high - low);
	priv->adc_offset_uv = EN7570_BG_1V76_UV -
			      div_s64(priv->adc_slope_nv * high,
				      EN7570_NV_PER_UV);

	return 0;
}

static int en7570_tiamux_set(struct en7570 *priv, u8 sel)
{
	return regmap_write_bits(priv->map, EN7570_TIAMUX, EN7570_TIAMUX_SEL,
				 FIELD_PREP(EN7570_TIAMUX_SEL, sel));
}

static int en7570_mpd_dark_get(struct en7570 *priv)
{
	int ret;

	ret = en7570_tiamux_set(priv, EN7570_TIAMUX_SEL_TIAFLT);
	if (ret)
		return ret;

	return en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_MPD, 1,
					 &priv->mpd_dark);
}

static int en7570_mpd_read(struct en7570 *priv, u32 *code)
{
	int ret, err;

	ret = en7570_tiamux_set(priv, EN7570_TIAMUX_SEL_MPD);
	if (!ret)
		ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_MPD, 1,
						code);

	err = en7570_tiamux_set(priv, EN7570_TIAMUX_SEL_TIAFLT);

	return ret ? ret : err;
}

static int en7570_rssi_vref_get(struct en7570 *priv)
{
	const u8 mask = EN7570_RSSI_CFG_CAL | EN7570_RSSI_CFG_VMODE;
	int ret, err;

	ret = regmap_write_bits(priv->map, EN7570_RSSI_CFG, mask, mask);
	if (!ret)
		ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_RSSI, 1,
						&priv->rssi_vref);

	err = regmap_write_bits(priv->map, EN7570_RSSI_CFG, mask, 0);

	return ret ? ret : err;
}

static int en7570_temp_read(struct en7570 *priv, s32 *temp_mc)
{
	u32 code;
	s32 mc;
	int ret;

	ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_TEMP,
					EN7570_TEMP_SAMPLES, &code);
	if (ret)
		return ret;

	mc = 100 * priv->temp_offset_x10 -
	     div_s64((s64)priv->temp_slope_x10 * en7570_adc_uv(priv, code),
		     EN7570_TEMP_SLOPE_DIV);
	if (mc < EN7570_TEMP_MIN_MC || mc > EN7570_TEMP_MAX_MC)
		return -ERANGE;

	*temp_mc = mc;

	return 0;
}

static int en7570_vcc_read(struct en7570 *priv, long *mv)
{
	int ret, err;
	u32 code;

	ret = regmap_write_bits(priv->map, EN7570_LA_PWD,
				EN7570_LA_PWD_RX_HIGHZ,
				EN7570_LA_PWD_RX_HIGHZ);
	if (!ret)
		ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_VCC, 1,
						&code);

	err = regmap_write_bits(priv->map, EN7570_LA_PWD,
				EN7570_LA_PWD_RX_HIGHZ, 0);
	if (ret)
		return ret;
	if (err)
		return err;

	*mv = EN7570_VCC_DIVIDER * en7570_adc_uv(priv, code) / 1000;

	return 0;
}

static int en7570_bias_read(struct en7570 *priv, long *ma)
{
	u32 raw;
	int ret;

	ret = en7570_read32(priv, EN7570_IBIAS_CTRL, &raw);
	if (ret)
		return ret;

	*ma = DIV_ROUND_CLOSEST(FIELD_GET(EN7570_CURRENT_NOW, raw) *
				EN7570_BIAS_NA_PER_LSB, EN7570_NA_PER_MA);

	return 0;
}

/*
 * A calibration point has a power in its upper half and the code that the
 * monitor diode or the RSSI gave for it in its lower half.
 */
static int en7570_tx_power_read(struct en7570 *priv, long *uw)
{
	u32 high = en7570_cal(priv, EN7570_CAL_TX_POWER_1);
	u32 low = en7570_cal(priv, EN7570_CAL_TX_POWER_2);
	s32 low_code = priv->mpd_dark;
	s32 low_power = 0;
	s32 power, span;
	u32 code;
	int ret;

	if (high == EN7570_CAL_ERASED)
		return -ENODATA;

	if (low != EN7570_CAL_ERASED) {
		low_code = FIELD_GET(EN7570_CAL_LO, low);
		low_power = FIELD_GET(EN7570_CAL_HI, low);
	}

	power = (s32)FIELD_GET(EN7570_CAL_HI, high) - low_power;
	span = (s32)FIELD_GET(EN7570_CAL_LO, high) - low_code;
	if (span <= 0)
		return -ENODATA;

	ret = en7570_mpd_read(priv, &code);
	if (ret)
		return ret;

	code = max(code, priv->mpd_dark);
	power = low_power * EN7570_TX_POWER_UW_PER_LSB +
		div_s64((s64)((s32)code - low_code) * power *
			EN7570_TX_POWER_UW_PER_LSB, span);

	*uw = max(power, 0);

	return 0;
}

static int en7570_rssi_gain_set(struct en7570 *priv, unsigned int gain)
{
	return regmap_write_bits(priv->map, EN7570_RSSI_GAIN,
				 EN7570_RSSI_GAIN_SEL, gain);
}

static int en7570_rssi_sweep(struct en7570 *priv, u32 *rssi)
{
	u32 factor = 1;
	u32 level = 0;
	int gain;
	int ret;

	for (gain = EN7570_RSSI_GAIN_MAX; gain >= 0; gain--) {
		ret = en7570_rssi_gain_set(priv, gain);
		if (ret)
			return ret;

		ret = en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_RSSI,
						EN7570_RSSI_SAMPLES, &level);
		if (ret)
			return ret;

		factor = en7570_rssi_gain_factor[gain];
		if (level + EN7570_RSSI_NOISE_MARGIN < priv->rssi_vref)
			break;
	}

	*rssi = 0;
	if (priv->rssi_vref > level)
		*rssi = (priv->rssi_vref - level) * factor;

	return 0;
}

static int en7570_rssi_read(struct en7570 *priv, u32 *rssi)
{
	int ret, err;

	ret = en7570_rssi_sweep(priv, rssi);
	err = en7570_rssi_gain_set(priv, EN7570_RSSI_GAIN_MAX);

	return ret ? ret : err;
}

static int en7570_rx_power_read(struct en7570 *priv, long *uw)
{
	u32 high = en7570_cal(priv, EN7570_CAL_RX_POWER_1);
	u32 mid = en7570_cal(priv, EN7570_CAL_RX_POWER_2);
	u32 low = en7570_cal(priv, EN7570_CAL_RX_POWER_3);
	s32 low_code, low_power, power, span;
	u32 rssi;
	int ret;

	if (low == EN7570_CAL_ERASED || mid == EN7570_CAL_ERASED ||
	    high == EN7570_CAL_ERASED)
		return -ENODATA;

	ret = en7570_rssi_read(priv, &rssi);
	if (ret)
		return ret;

	if (rssi <= FIELD_GET(EN7570_CAL_LO, low)) {
		high = low;
		low = 0;
	} else if (rssi <= FIELD_GET(EN7570_CAL_LO, mid)) {
		high = mid;
	} else {
		low = mid;
	}

	low_code = FIELD_GET(EN7570_CAL_LO, low);
	low_power = FIELD_GET(EN7570_CAL_HI, low);
	power = (s32)FIELD_GET(EN7570_CAL_HI, high) - low_power;
	span = (s32)FIELD_GET(EN7570_CAL_LO, high) - low_code;
	if (span <= 0)
		return -ENODATA;

	power = low_power + div_s64((s64)((s32)rssi - low_code) * power, span);

	*uw = DIV_ROUND_CLOSEST(max(power, 0), EN7570_RX_POWER_LSB_PER_UW);

	return 0;
}

static int en7570_apd_segment_code(const struct en7570 *priv, s32 target_mv)
{
	u32 a = en7570_cal(priv, EN7570_CAL_APD_VOLT_A);
	u32 b = en7570_cal(priv, EN7570_CAL_APD_VOLT_B);
	const s32 mv[EN7570_APD_POINTS] = {
		FIELD_GET(EN7570_CAL_HI, a) * EN7570_APD_MV_PER_LSB,
		FIELD_GET(EN7570_CAL_LO, a) * EN7570_APD_MV_PER_LSB,
		FIELD_GET(EN7570_CAL_HI, b) * EN7570_APD_MV_PER_LSB,
		FIELD_GET(EN7570_CAL_LO, b) * EN7570_APD_MV_PER_LSB,
	};
	unsigned int segment = 0;
	unsigned int point;
	s32 step, code;

	if (mv[1] <= mv[0] || mv[2] <= mv[1] || mv[3] <= mv[2])
		return -EINVAL;

	for (point = 1; point < EN7570_APD_POINTS; point++)
		if (target_mv >= mv[point])
			segment = point;

	/* The last segment has no end point, it goes on with the last step. */
	point = min(segment, EN7570_APD_POINTS - 2);
	step = (mv[point + 1] - mv[point]) / EN7570_APD_CODES_PER_POINT;

	code = segment * EN7570_APD_CODES_PER_POINT;
	if (step)
		code += (target_mv - mv[segment]) / step;

	return clamp(code, 0, EN7570_APD_DAC_MAX);
}

static int en7570_apd_linear_code(const struct en7570 *priv, s32 target_mv)
{
	u32 a = en7570_cal(priv, EN7570_CAL_APD_VOLT_A);
	u32 b = en7570_cal(priv, EN7570_CAL_APD_VOLT_B);
	s32 step_uv = EN7570_APD_STEP_UV;
	s32 zero_mv = EN7570_APD_ZERO_MV;
	s64 code;

	if (a && a <= U16_MAX)
		step_uv = a * EN7570_APD_STEP_UV_PER_LSB;
	if (b && b <= U16_MAX)
		zero_mv = b * EN7570_APD_ZERO_MV_PER_LSB;

	code = div_s64((s64)(target_mv - zero_mv) * 1000, step_uv);

	return clamp(code, 0, EN7570_APD_DAC_MAX);
}

static int en7570_apd_code_get(const struct en7570 *priv, s32 target_mv)
{
	u32 a = en7570_cal(priv, EN7570_CAL_APD_VOLT_A);
	u32 b = en7570_cal(priv, EN7570_CAL_APD_VOLT_B);

	if (a != EN7570_CAL_ERASED && b != EN7570_CAL_ERASED &&
	    FIELD_GET(EN7570_CAL_HI, a) && FIELD_GET(EN7570_CAL_HI, b))
		return en7570_apd_segment_code(priv, target_mv);

	return en7570_apd_linear_code(priv, target_mv);
}

static int en7570_apd_update(struct en7570 *priv)
{
	s32 temp_mc, delta_mc, slope_uv, target_mv;
	int code;
	int ret;

	ret = en7570_temp_read(priv, &temp_mc);
	if (ret)
		return ret;

	delta_mc = temp_mc - priv->bosa_offset_mc - EN7570_APD_KNEE_TEMP_MC;
	slope_uv = delta_mc > 0 ? priv->apd_slope_up_uv : priv->apd_slope_dn_uv;
	target_mv = priv->apd_knee_mv +
		    div_s64((s64)slope_uv * delta_mc, 1000000);

	code = en7570_apd_code_get(priv, target_mv);
	if (code < 0)
		return code;

	return regmap_write(priv->map, EN7570_APD_DAC, code);
}

/*
 * A failed step keeps the previous bias: with a wrong temperature the bias
 * could take the photodiode into its breakdown.
 */
static void en7570_apd_work(struct work_struct *work)
{
	struct en7570 *priv = container_of(to_delayed_work(work),
					   struct en7570, apd_work);
	int ret;

	mutex_lock(&priv->lock);
	ret = en7570_adc_calibrate(priv);
	if (!ret)
		ret = en7570_apd_update(priv);
	mutex_unlock(&priv->lock);

	if (ret)
		dev_warn_ratelimited(priv->dev, "APD update failed: %d\n",
				     ret);

	schedule_delayed_work(&priv->apd_work, priv->apd_period_s * HZ);
}

static int en7570_tia_restore(struct en7570 *priv)
{
	u32 gain = en7570_cal(priv, EN7570_CAL_TIA_GAIN);

	if (gain == EN7570_CAL_ERASED)
		return 0;

	return regmap_write_bits(priv->map, EN7570_TIA_CFG,
				 EN7570_TIA_CFG_GAIN,
				 FIELD_PREP(EN7570_TIA_CFG_GAIN, gain & 0x3));
}

static int en7570_erc_filter_init(struct en7570 *priv)
{
	int ret;

	ret = regmap_bulk_write(priv->map, EN7570_ERC_FILTER,
				en7570_erc_filter, sizeof(en7570_erc_filter));
	if (ret)
		return ret;

	return regmap_write_bits(priv->map, EN7570_ERC_FILTER_EN,
				 EN7570_ERC_FILTER_EN_SET,
				 EN7570_ERC_FILTER_EN_SET);
}

static int en7570_los_init(struct en7570 *priv)
{
	u32 los = en7570_cal(priv, EN7570_CAL_LOS_LOS);
	u32 sd = en7570_cal(priv, EN7570_CAL_LOS_SD);
	int ret;

	ret = en7570_steps_run(priv, en7570_los_steps,
			       ARRAY_SIZE(en7570_los_steps));
	if (ret)
		return ret;

	if (los == EN7570_CAL_ERASED || sd == EN7570_CAL_ERASED) {
		los = EN7570_LOS_LOS_THLD_DEFAULT;
		sd = EN7570_LOS_SD_THLD_DEFAULT;
	}

	ret = regmap_write_bits(priv->map, EN7570_LOS_SD_THLD,
				EN7570_LOS_THLD, sd);
	if (ret)
		return ret;

	return regmap_write_bits(priv->map, EN7570_LOS_LOS_THLD,
				 EN7570_LOS_THLD, los);
}

static int en7570_tiasd_write(struct en7570 *priv, u32 level)
{
	int ret;

	ret = regmap_write(priv->map, EN7570_TIASD_LO, level & U8_MAX);
	if (ret)
		return ret;

	return regmap_write_bits(priv->map, EN7570_TIASD_HI,
				 EN7570_TIASD_HI_BIT8,
				 level > U8_MAX ? EN7570_TIASD_HI_BIT8 : 0);
}

static int en7570_txsd_sample(struct en7570 *priv, u8 tiamux, u32 *code)
{
	int ret;

	ret = en7570_tiamux_set(priv, tiamux);
	if (ret)
		return ret;

	usleep_range(EN7570_MUX_SETTLE_US, 2 * EN7570_MUX_SETTLE_US);

	return en7570_adc_channel_sample(priv, EN7570_SVADC_MUX_MPD, 1, code);
}

static int en7570_txsd_measure(struct en7570 *priv, u32 *flat, u32 *detect)
{
	int ret, err;

	ret = regmap_write_bits(priv->map, EN7570_SVADC_REV1,
				EN7570_SVADC_REV1_TIASD,
				EN7570_SVADC_REV1_TIASD);
	if (!ret)
		ret = en7570_txsd_sample(priv, EN7570_TIAMUX_SEL_TIAFLT, flat);
	if (!ret)
		ret = en7570_txsd_sample(priv, EN7570_TIAMUX_SEL_TIASD, detect);

	err = regmap_write_bits(priv->map, EN7570_SVADC_REV1,
				EN7570_SVADC_REV1_TIASD, 0);
	if (!ret)
		ret = err;

	err = en7570_tiamux_set(priv, EN7570_TIAMUX_SEL_TIAFLT);

	return ret ? ret : err;
}

/* The threshold of the detector that tells the PHY that the laser is on. */
static int en7570_txsd_calibrate(struct en7570 *priv)
{
	u32 p0 = en7570_cal(priv, EN7570_CAL_P0_TARGET);
	u32 p1 = en7570_cal(priv, EN7570_CAL_P1_TARGET);
	u32 flat, detect, level;
	int ret;

	ret = en7570_tiasd_write(priv, 0);
	if (ret)
		return ret;

	ret = en7570_txsd_measure(priv, &flat, &detect);
	if (ret)
		return ret;

	if (flat < detect) {
		dev_warn(priv->dev, "transmit detector codes %u and %u\n",
			 flat, detect);
		return 0;
	}

	level = (p1 + (p0 >> EN7570_TXSD_P0_SHIFT)) / EN7570_TXSD_TARGET_DIV +
		(flat - detect) * EN7570_TXSD_DELTA_MUL / EN7570_TXSD_DELTA_DIV;

	return en7570_tiasd_write(priv, min(level, EN7570_TIASD_MAX));
}

static int en7570_current_seed(struct en7570 *priv, u32 ibias, u32 imod)
{
	int ret;

	ret = en7570_write16(priv, EN7570_IBIAS_SEED,
			     FIELD_PREP(EN7570_CURRENT_SEED, ibias));
	if (ret)
		return ret;

	return en7570_write16(priv, EN7570_IMOD_SEED,
			      FIELD_PREP(EN7570_CURRENT_SEED, imod));
}

static int en7570_laser_quiesce(struct en7570 *priv)
{
	int ret;

	ret = en7570_steps_run(priv, en7570_quiesce_steps,
			       ARRAY_SIZE(en7570_quiesce_steps));
	if (ret)
		return ret;

	return en7570_current_seed(priv, 0, 0);
}

/*
 * The power control loop is closed here, but it only runs from the end of the
 * burst timing calibration on.
 */
static int en7570_laser_init(struct en7570 *priv)
{
	u32 p0 = en7570_cal(priv, EN7570_CAL_P0_TARGET);
	u32 p1 = en7570_cal(priv, EN7570_CAL_P1_TARGET);
	int ret;

	ret = en7570_current_seed(priv, en7570_cal(priv, EN7570_CAL_IBIAS),
				  en7570_cal(priv, EN7570_CAL_IMOD));
	if (ret)
		return ret;

	ret = en7570_write32(priv, EN7570_MPD_TARGET,
			     FIELD_PREP(EN7570_MPD_TARGET_P0, p0) |
			     FIELD_PREP(EN7570_MPD_TARGET_P1, p1));
	if (ret)
		return ret;

	ret = en7570_txsd_calibrate(priv);
	if (ret)
		return ret;

	return en7570_steps_run(priv, en7570_loop_steps,
				ARRAY_SIZE(en7570_loop_steps));
}

static int en7570_apd_start(struct en7570 *priv)
{
	int ret;

	ret = en7570_steps_run(priv, en7570_apd_steps,
			       ARRAY_SIZE(en7570_apd_steps));
	if (ret)
		return ret;

	return en7570_apd_update(priv);
}

static bool en7570_laser_calibrated(const struct en7570 *priv)
{
	return en7570_cal(priv, EN7570_CAL_IBIAS) <= EN7570_CAL_CURRENT_MAX &&
	       en7570_cal(priv, EN7570_CAL_IMOD) <= EN7570_CAL_CURRENT_MAX &&
	       en7570_cal(priv, EN7570_CAL_P0_TARGET) <= EN7570_CAL_TARGET_MAX &&
	       en7570_cal(priv, EN7570_CAL_P1_TARGET) <= EN7570_CAL_TARGET_MAX;
}

static enum en7570_mode en7570_mode_get(const struct en7570 *priv)
{
	u32 magic = en7570_cal(priv, EN7570_CAL_MAGIC);
	u32 loop = en7570_cal(priv, EN7570_CAL_LOOP);

	if (FIELD_GET(EN7570_CAL_MAGIC_PROFILE, magic) !=
	    EN7570_CAL_PROFILE_GPON) {
		dev_err(priv->dev,
			"calibration magic 0x%08x, only the LOS detector runs\n",
			magic);
		return EN7570_MODE_LOS_ONLY;
	}

	if (loop == EN7570_CAL_LOOP_SINGLE || loop == EN7570_CAL_LOOP_OPEN) {
		dev_err(priv->dev,
			"loop mode 0x%08x is not supported, only the receiver runs\n",
			loop);
		return EN7570_MODE_RX_ONLY;
	}

	if (!en7570_laser_calibrated(priv)) {
		dev_err(priv->dev,
			"no calibration of the laser, only the receiver runs\n");
		return EN7570_MODE_RX_ONLY;
	}

	return EN7570_MODE_FULL;
}

static int en7570_monitor_init(struct en7570 *priv)
{
	int ret;

	ret = en7570_reset(priv);
	if (ret)
		return ret;

	/* The gain counts for the dark current. */
	ret = en7570_tia_restore(priv);
	if (ret)
		return ret;

	ret = en7570_erc_filter_init(priv);
	if (ret)
		return ret;

	ret = en7570_mpd_dark_get(priv);
	if (ret)
		return ret;

	ret = en7570_adc_calibrate(priv);
	if (ret)
		return ret;

	ret = en7570_rssi_vref_get(priv);
	if (ret)
		return ret;

	ret = en7570_rssi_gain_set(priv, EN7570_RSSI_GAIN_MAX);
	if (ret)
		return ret;

	return en7570_los_init(priv);
}

static int en7570_chip_init(struct en7570 *priv)
{
	int ret;

	ret = en7570_monitor_init(priv);
	if (ret)
		return ret;

	if (priv->mode == EN7570_MODE_FULL)
		ret = en7570_laser_init(priv);
	else
		ret = en7570_laser_quiesce(priv);
	if (ret)
		return ret;

	if (priv->mode == EN7570_MODE_LOS_ONLY)
		return 0;

	return en7570_apd_start(priv);
}

static bool en7570_tgen_count_valid(u8 count)
{
	return count >= EN7570_TGEN_COUNT_MIN && count <= EN7570_TGEN_COUNT_MAX;
}

static int en7570_tgen_sweep(struct en7570 *priv, u8 *t0c, u8 *t1c)
{
	unsigned int i;
	u8 count[2];
	int ret;

	*t0c = 0;
	*t1c = 0;

	for (i = 0; i < EN7570_TGEN_SWEEPS; i++) {
		ret = en7570_steps_run(priv, en7570_tgen_sweep_steps,
				       ARRAY_SIZE(en7570_tgen_sweep_steps));
		if (ret)
			return ret;

		ret = regmap_bulk_read(priv->map, EN7570_TGEN_COUNT, count,
				       sizeof(count));
		if (ret)
			return ret;

		*t0c = max(*t0c, count[0]);
		*t1c = max(*t1c, count[1]);
	}

	dev_dbg(priv->dev, "burst timing 0x%02x and 0x%02x\n", *t0c, *t1c);

	if (!en7570_tgen_count_valid(*t0c) || !en7570_tgen_count_valid(*t1c)) {
		dev_err(priv->dev, "burst timing 0x%02x and 0x%02x\n",
			*t0c, *t1c);
		return -ERANGE;
	}

	return 0;
}

static int en7570_tgen_restore(struct en7570 *priv, u8 t0c, u8 t1c)
{
	u32 word = en7570_cal(priv, EN7570_CAL_TGEN_DELAY);
	u8 delay = EN7570_TGEN_DELAY_GPON;
	int ret;

	if (word != EN7570_CAL_ERASED)
		delay = FIELD_GET(EN7570_CAL_TGEN_DELAY_VAL, word);

	ret = regmap_write(priv->map, EN7570_TGEN_DELAY, delay);
	if (ret)
		return ret;

	msleep(EN7570_TGEN_SETTLE_MS);

	ret = regmap_write(priv->map, EN7570_TGEN_T1C, t1c);
	if (ret)
		return ret;

	ret = regmap_write(priv->map, EN7570_TGEN_T0C, t0c);
	if (ret)
		return ret;

	msleep(EN7570_TGEN_SETTLE_MS);

	ret = regmap_write_bits(priv->map, EN7570_TGEN_CTRL,
				EN7570_TGEN_CTRL_RESET,
				EN7570_TGEN_CTRL_RESET);
	if (ret)
		return ret;

	msleep(EN7570_TGEN_SETTLE_MS);

	ret = regmap_write_bits(priv->map, EN7570_TGEN_CTRL,
				EN7570_TGEN_CTRL_RESET, 0);
	if (ret)
		return ret;

	msleep(EN7570_TGEN_SETTLE_MS);

	return regmap_write_bits(priv->map, EN7570_TGEN_CTRL,
				 EN7570_TGEN_CTRL_ERC_EN,
				 EN7570_TGEN_CTRL_ERC_EN);
}

static int en7570_tgen_calibrate(struct en7570 *priv)
{
	u32 word = en7570_cal(priv, EN7570_CAL_TGEN);
	u8 t0c, t1c;
	int ret;

	if (word != EN7570_CAL_ERASED) {
		t0c = FIELD_GET(EN7570_CAL_TGEN_T0C, word);
		t1c = FIELD_GET(EN7570_CAL_TGEN_T1C, word);
	} else {
		msleep(EN7570_TGEN_SETTLE_MS);

		ret = en7570_tgen_sweep(priv, &t0c, &t1c);
		if (ret)
			return ret;
	}

	return en7570_tgen_restore(priv, t0c, t1c);
}

static bool en7570_tx_supported(struct pon_optics *optics)
{
	return en7570_from_optics(optics)->mode == EN7570_MODE_FULL;
}

/*
 * The safe circuit latches while the transmitter disable line of the board is
 * active, and keeps the laser off after the line is released.
 */
static int en7570_tx_rearm(struct pon_optics *optics)
{
	struct en7570 *priv = en7570_from_optics(optics);

	if (priv->mode != EN7570_MODE_FULL)
		return -EOPNOTSUPP;

	return regmap_write_bits(priv->map, EN7570_SAFE_CTRL,
				 EN7570_SAFE_CTRL_RESET,
				 EN7570_SAFE_CTRL_RESET);
}

static int en7570_tx_timing_calibrate(struct pon_optics *optics)
{
	struct en7570 *priv = en7570_from_optics(optics);
	int ret;

	if (priv->mode != EN7570_MODE_FULL)
		return -EOPNOTSUPP;

	mutex_lock(&priv->lock);
	ret = en7570_tgen_calibrate(priv);
	mutex_unlock(&priv->lock);

	return ret;
}

static const struct pon_optics_ops en7570_optics_ops = {
	.tx_supported = en7570_tx_supported,
	.tx_rearm = en7570_tx_rearm,
	.tx_timing_calibrate = en7570_tx_timing_calibrate,
};

#if IS_ENABLED(CONFIG_HWMON)

static const char * const en7570_power_labels[] = {
	[EN7570_POWER_TX] = "tx_power",
	[EN7570_POWER_RX] = "rx_power",
};

static const struct hwmon_channel_info * const en7570_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT | HWMON_I_LABEL),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT | HWMON_C_LABEL),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL),
	NULL
};

static int en7570_hwmon_temp_read(struct en7570 *priv, long *val)
{
	s32 temp_mc;
	int ret;

	ret = en7570_temp_read(priv, &temp_mc);
	if (ret)
		return ret;

	*val = temp_mc;

	return 0;
}

static umode_t en7570_hwmon_is_visible(const void *data,
				       enum hwmon_sensor_types type, u32 attr,
				       int channel)
{
	const struct en7570 *priv = data;
	bool tx = type == hwmon_curr ||
		  (type == hwmon_power && channel == EN7570_POWER_TX);

	return tx && priv->mode != EN7570_MODE_FULL ? 0 : 0444;
}

static int en7570_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct en7570 *priv = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&priv->lock);

	switch (type) {
	case hwmon_temp:
		ret = en7570_hwmon_temp_read(priv, val);
		break;
	case hwmon_in:
		ret = en7570_vcc_read(priv, val);
		break;
	case hwmon_curr:
		ret = en7570_bias_read(priv, val);
		break;
	case hwmon_power:
		if (channel == EN7570_POWER_TX)
			ret = en7570_tx_power_read(priv, val);
		else
			ret = en7570_rx_power_read(priv, val);
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

	mutex_unlock(&priv->lock);

	return ret;
}

static int en7570_hwmon_read_string(struct device *dev,
				    enum hwmon_sensor_types type, u32 attr,
				    int channel, const char **str)
{
	switch (type) {
	case hwmon_temp:
		*str = "temperature";
		return 0;
	case hwmon_in:
		*str = "vcc";
		return 0;
	case hwmon_curr:
		*str = "bias";
		return 0;
	case hwmon_power:
		*str = en7570_power_labels[channel];
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_ops en7570_hwmon_ops = {
	.is_visible = en7570_hwmon_is_visible,
	.read = en7570_hwmon_read,
	.read_string = en7570_hwmon_read_string,
};

static const struct hwmon_chip_info en7570_hwmon_chip_info = {
	.ops = &en7570_hwmon_ops,
	.info = en7570_hwmon_info,
};

static int en7570_hwmon_register(struct en7570 *priv)
{
	struct device *hwmon;

	hwmon = devm_hwmon_device_register_with_info(priv->dev, "en7570", priv,
						     &en7570_hwmon_chip_info,
						     NULL);

	return PTR_ERR_OR_ZERO(hwmon);
}

#else

static int en7570_hwmon_register(struct en7570 *priv)
{
	return 0;
}

#endif

static int en7570_services_start(struct en7570 *priv)
{
	int ret;

	if (priv->mode == EN7570_MODE_LOS_ONLY)
		return 0;

	ret = devm_delayed_work_autocancel(priv->dev, &priv->apd_work,
					   en7570_apd_work);
	if (ret)
		return ret;

	schedule_delayed_work(&priv->apd_work, priv->apd_period_s * HZ);

	ret = en7570_hwmon_register(priv);
	if (ret)
		dev_warn(priv->dev, "the diagnostics are not readable: %d\n",
			 ret);

	return 0;
}

static int en7570_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct en7570 *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->optics.ops = &en7570_optics_ops;

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	priv->map = devm_regmap_init_i2c(client, &en7570_regmap);
	if (IS_ERR(priv->map))
		return dev_err_probe(dev, PTR_ERR(priv->map),
				     "cannot reach the chip\n");

	ret = en7570_detect(priv);
	if (ret)
		return dev_err_probe(dev, ret, "no EN7570\n");

	ret = en7570_cal_get(priv);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		memset(priv->cal, U8_MAX, sizeof(priv->cal));

	priv->mode = en7570_mode_get(priv);
	en7570_cal_apply(priv);

	mutex_lock(&priv->lock);
	ret = en7570_chip_init(priv);
	mutex_unlock(&priv->lock);
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the chip\n");

	ret = en7570_services_start(priv);
	if (ret)
		return ret;

	i2c_set_clientdata(client, &priv->optics);

	return 0;
}

static const struct of_device_id en7570_of_match[] = {
	{ .compatible = "econet,en7570" },
	{ }
};
MODULE_DEVICE_TABLE(of, en7570_of_match);

static struct i2c_driver en7570_driver = {
	.probe = en7570_probe,
	.driver = {
		.name = "en7570",
		.of_match_table = en7570_of_match,
	},
};
module_i2c_driver(en7570_driver);

MODULE_AUTHOR("Cristian Papa <pcristian292@gmail.com>");
MODULE_DESCRIPTION("EcoNet EN7570 laser driver");
MODULE_LICENSE("GPL");
