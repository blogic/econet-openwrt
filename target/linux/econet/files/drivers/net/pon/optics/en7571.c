// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on the en7571 driver of https://github.com/openwrt/openwrt/pull/27122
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
#include <linux/pon/en7571.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define EN7571_TIAMUX			0x000
#define EN7571_TIAMUX_SEL		GENMASK(3, 1)
#define EN7571_TIAMUX_SEL_MPD		0
#define EN7571_TIAMUX_SEL_TIASD		1
#define EN7571_TIAMUX_SEL_TIAFLT	4

#define EN7571_TIA_CFG			0x001
#define EN7571_TIA_CFG_GAIN		GENMASK(7, 6)
#define EN7571_TIA_CFG_GAIN_HIGH	BIT(7)
#define EN7571_TIA_CFG_BANDWIDTH	GENMASK(3, 1)

#define EN7571_TGEN_DELAY		0x008
#define EN7571_TGEN_DELAY_T0		GENMASK(3, 0)
#define EN7571_TGEN_DELAY_GPON		0xaa
#define EN7571_TGEN_DELAY_XPON		0x77
#define EN7571_TGEN_T1C			0x009
#define EN7571_TGEN_T0C			0x00a
#define EN7571_TGEN_CTRL		0x00b
#define EN7571_TGEN_CTRL_RESET		BIT(5)
#define EN7571_TGEN_CTRL_ERC_EN		BIT(3)

#define EN7571_TIASD_LO			0x00c
#define EN7571_TIASD_HI			0x00d
#define EN7571_TIASD_HI_BIT8		BIT(0)
#define EN7571_TIASD_MAX		0x1ff

#define EN7571_LA_PWD			0x014
#define EN7571_LA_PWD_RX_HIGHZ		BIT(4)
#define EN7571_RSSI_CFG			0x015
#define EN7571_RSSI_CFG_VMODE		BIT(6)
#define EN7571_RSSI_CFG_CAL		BIT(4)
#define EN7571_RSSI_GAIN		0x016
#define EN7571_RSSI_GAIN_SEL		GENMASK(2, 0)
#define EN7571_RSSI_GAIN_MAX		5

#define EN7571_SVADC_MUX		0x024
#define EN7571_SVADC_MUX_SEL		GENMASK(4, 1)
#define EN7571_SVADC_MUX_VCC		0
#define EN7571_SVADC_MUX_RSSI		1
#define EN7571_SVADC_MUX_BG_1V76	3
#define EN7571_SVADC_MUX_TEMP		4
#define EN7571_SVADC_REF		0x025
#define EN7571_SVADC_REF_BG_0V875	(BIT(6) | GENMASK(3, 2))
#define EN7571_LOS_ADC1			0x026
#define EN7571_LOS_ADC1_EN		BIT(6)
#define EN7571_LOS_ADC2			0x027
#define EN7571_LOS_ADC2_EN		BIT(2)

#define EN7571_APD_DAC			0x030
#define EN7571_APD_DAC_MAX		0xff
#define EN7571_APD_CTRL			0x031
#define EN7571_APD_CTRL_EN		BIT(0)
#define EN7571_APD_START		0x032
#define EN7571_APD_START_SOFT		BIT(5)

#define EN7571_PWRADC_PATH		0x03b
#define EN7571_PWRADC_PATH_DARK		BIT(4)

#define EN7571_EFUSE_TEMP		0x044
#define EN7571_EFUSE_TRIG		0x046
#define EN7571_EFUSE_TRIG_READ		BIT(0)

#define EN7571_SAFE_CTRL		0x101
#define EN7571_SAFE_CTRL_RESET		BIT(6)

#define EN7571_LOS_CAL			0x11c
#define EN7571_LOS_CAL_TRIG		BIT(0)
#define EN7571_LOS_STABLE		0x11d
#define EN7571_LOS_STABLE_CNT		GENMASK(4, 0)
#define EN7571_LOS_STABLE_CNT_INIT	0x1f
#define EN7571_LOS_SD_THLD		0x11e
#define EN7571_LOS_LOS_THLD		0x11f
#define EN7571_LOS_THLD			GENMASK(6, 0)
#define EN7571_LOS_SD_THLD_DEFAULT	0x30
#define EN7571_LOS_LOS_THLD_DEFAULT	0x20
#define EN7571_LOS_COUNT		0x120
#define EN7571_LOS_COUNT_VAL		GENMASK(6, 0)
#define EN7571_LOS_COUNT_INIT		0x05
#define EN7571_LOS_CONFIDENCE		0x121
#define EN7571_LOS_CONFIDENCE_VAL	GENMASK(4, 0)
#define EN7571_LOS_CONFIDENCE_INIT	0x1f

#define EN7571_IBIAS_SEED		0x138
#define EN7571_IBIAS_NOW		0x13c
#define EN7571_IMOD_SEED		0x148
#define EN7571_IMOD_NOW			0x14c
#define EN7571_CURRENT_NOW		GENMASK(27, 16)
#define EN7571_CURRENT_SEED		GENMASK(11, 0)

#define EN7571_SVADC_DATA		0x154
#define EN7571_SVADC_LATCH		0x159
#define EN7571_SVADC_LATCH_TRIG		BIT(4)

#define EN7571_ID2			0x15c
#define EN7571_ID2_MIN			0x03
#define EN7571_HW_RESET			0x15d
#define EN7571_HW_RESET_RELEASE		BIT(0)
#define EN7571_HW_RESET_BURST_OFF	BIT(2)

#define EN7571_ROGUE_CTRL		0x169
#define EN7571_ROGUE_CTRL_CLEAR		BIT(0)

#define EN7571_ID1			0x170
#define EN7571_ID1_VAL			0x03

#define EN7571_RSSI_ACC			0x200
#define EN7571_RSSI_ACC_VALID		BIT(23)
#define EN7571_RSSI_ACC_SUM		GENMASK(19, 0)
#define EN7571_RSSI_ACC_CTRL		0x203
#define EN7571_RSSI_ACC_CTRL_TRIG	BIT(7)
#define EN7571_RSSI_ACC_CTRL_COUNT	GENMASK(6, 4)
#define EN7571_RSSI_ACC_COUNT_1024	7
#define EN7571_RSSI_ACC_SHIFT		10

#define EN7571_PWRADC_DATA		0x204
#define EN7571_PWRADC_DATA_VAL		GENMASK(9, 0)
#define EN7571_PWRADC_ACC		0x208
#define EN7571_PWRADC_ACC_VALID		BIT(20)
#define EN7571_PWRADC_ACC_SUM		GENMASK(19, 0)
#define EN7571_PWRADC_ACC_CTRL		0x20b
#define EN7571_PWRADC_ACC_CTRL_TRIG	BIT(7)
#define EN7571_PWRADC_ACC_CTRL_COUNT	GENMASK(2, 0)
#define EN7571_PWRADC_ACC_COUNT_1024	7
#define EN7571_PWRADC_ACC_SHIFT		4

#define EN7571_IBIAS_LIMIT		0x220
#define EN7571_IMOD_LIMIT		0x224
#define EN7571_LIMIT_MIN		GENMASK(27, 16)
#define EN7571_IBIAS_LIMIT_MIN		0x080
#define EN7571_IMOD_LIMIT_MIN		0x032

#define EN7571_LOOP_EN			0x228
#define EN7571_LOOP_EN_SET		BIT(0)
#define EN7571_LOOP_RUN			0x229
#define EN7571_LOOP_RUN_SET		BIT(0)

#define EN7571_MPDX_AVG			0x22c
#define EN7571_MPDX_AVG_SHIFT		GENMASK(2, 0)
#define EN7571_MPDX_AVG_SHIFT_INIT	7
#define EN7571_P1_STEP			0x22f
#define EN7571_P1_STEP_SIZE		GENMASK(5, 0)
#define EN7571_P1_STEP_SIZE_INIT	2

#define EN7571_KT_SEL			0x230
#define EN7571_KT_SEL_HW		BIT(0)
#define EN7571_KT_SEL_FACTOR		GENMASK(17, 8)

#define EN7571_STEP_A			0x234
#define EN7571_STEP_A_MU		GENMASK(1, 0)
#define EN7571_STEP_A_PAV0		GENMASK(13, 8)
#define EN7571_STEP_A_MPDH0		GENMASK(21, 16)
#define EN7571_STEP_A_PAV1		GENMASK(29, 24)
#define EN7571_STEP_B			0x238
#define EN7571_STEP_B_MPDH1		GENMASK(5, 0)
#define EN7571_STEP_B_PAV2		GENMASK(13, 8)
#define EN7571_STEP_B_MPDH2		GENMASK(21, 16)
#define EN7571_STEP_MU_INIT		2
#define EN7571_STEP_PAV_INIT		0x3f
#define EN7571_STEP_MPDH_INIT		0x25
#define EN7571_STEP_MPDH0		0x236
#define EN7571_STEP_MPDH1		0x238
#define EN7571_STEP_MPDH2		0x23a
#define EN7571_STEP_MPDH_SIZE		GENMASK(5, 0)

#define EN7571_P1_TIMER			0x23c
#define EN7571_P1_TIMER_VAL		GENMASK(9, 0)
#define EN7571_P1_TIMER_INIT		7

#define EN7571_IMAX_A			0x240
#define EN7571_IMAX_B			0x244
#define EN7571_IMAX_VAL			GENMASK(27, 16)
#define EN7571_IMAX_INIT		0xfff

#define EN7571_LOOP_DELTA		0x248
#define EN7571_LOOP_DELTA_IAV		GENMASK(7, 0)
#define EN7571_LOOP_DELTA_IMOD		GENMASK(15, 8)
#define EN7571_LOOP_DELTA_UPDATEPD	GENMASK(26, 24)
#define EN7571_LOOP_DELTA_IAV_MAX	4
#define EN7571_LOOP_DELTA_IMOD_MAX	2
#define EN7571_LOOP_DELTA_UPDATEPD_INIT	1

#define EN7571_CURRENT_CMD		0x24c
#define EN7571_CURRENT_CMD_IAV		GENMASK(11, 0)
#define EN7571_CURRENT_CMD_IMOD		GENMASK(27, 16)
#define EN7571_CURRENT_CMD_IAV_INIT	0x300
#define EN7571_CURRENT_CMD_IMOD_INIT	0x200

#define EN7571_TC_SCALE			0x252
#define EN7571_TC_SCALE_VAL		GENMASK(6, 0)
#define EN7571_PAV_INTERVAL		0x256
#define EN7571_P1_INTERVAL		0x257
#define EN7571_POWER_MODE		0x25b
#define EN7571_POWER_MODE_FORCE		GENMASK(1, 0)

#define EN7571_POWER_CMD		0x25c
#define EN7571_POWER_CMD_PAV		GENMASK(11, 0)
#define EN7571_POWER_CMD_P1		GENMASK(25, 16)

#define EN7571_PAVG			0x263
#define EN7571_PAVG_SHIFT		GENMASK(2, 0)
#define EN7571_PAVG_SHIFT_64		3

#define EN7571_CURRENT_MIRROR		0x27c
#define EN7571_POWER_MIRROR		0x280
#define EN7571_POWER_MIRROR_P1		GENMASK(9, 0)
#define EN7571_POWER_MIRROR_PAV		GENMASK(27, 16)

#define EN7571_IAV_NOW			0x2b0
#define EN7571_IAV_NOW_VAL		GENMASK(11, 0)

#define EN7571_PWRADC_EN		0x2b4
#define EN7571_PWRADC_EN_SEL		GENMASK(1, 0)
#define EN7571_PWRADC_EN_ON		1

#define EN7571_SW_RESET			0x300
#define EN7571_SW_RESET_SEL		GENMASK(2, 0)
#define EN7571_SW_RESET_TRIG		1

#define EN7571_CAL_SIZE			160
#define EN7571_CAL_WORDS		(EN7571_CAL_SIZE / sizeof(u32))
#define EN7571_CAL_ERASED		0xffffffff
#define EN7571_CAL_HALF_ERASED		0xffff
#define EN7571_CAL_LO			GENMASK(15, 0)
#define EN7571_CAL_HI			GENMASK(31, 16)

#define EN7571_CAL_IAV_IMOD		0x000
#define EN7571_CAL_IAV			GENMASK(27, 16)
#define EN7571_CAL_IMOD			GENMASK(11, 0)
#define EN7571_CAL_PAV_P1		0x004
#define EN7571_CAL_PAV			GENMASK(27, 16)
#define EN7571_CAL_P1			GENMASK(9, 0)
#define EN7571_CAL_SEED			0x008
#define EN7571_CAL_SEED_IBIAS		GENMASK(27, 16)
#define EN7571_CAL_SEED_IMOD		GENMASK(11, 0)
#define EN7571_CAL_TGEN			0x00c
#define EN7571_CAL_TGEN_T1C		GENMASK(31, 24)
#define EN7571_CAL_TGEN_T0C		GENMASK(23, 16)
#define EN7571_CAL_APD_SLOPE_UP		0x010
#define EN7571_CAL_APD_SLOPE_DN		0x014
#define EN7571_CAL_APD_KNEE		0x018
#define EN7571_CAL_APD_PERIOD		0x01c
#define EN7571_CAL_LOS			0x020
#define EN7571_CAL_LOS_SD		GENMASK(22, 16)
#define EN7571_CAL_LOS_LOS		GENMASK(6, 0)
#define EN7571_CAL_TEMP_OFFSET		0x024
#define EN7571_CAL_TEMP_BOSA		GENMASK(7, 0)
#define EN7571_CAL_TEMP_EXT		0x028
#define EN7571_CAL_APD_VOLT_A		0x030
#define EN7571_CAL_APD_VOLT_B		0x034
#define EN7571_CAL_BIAS_EXT		0x038
#define EN7571_CAL_TX_POWER		0x040
#define EN7571_CAL_TIA			0x048
#define EN7571_CAL_TIA_GAIN		GENMASK(17, 16)
#define EN7571_CAL_TIA_BANDWIDTH	GENMASK(2, 0)
#define EN7571_CAL_RX_POWER_1		0x050
#define EN7571_CAL_RX_POWER_2		0x054
#define EN7571_CAL_RX_POWER_3		0x058
#define EN7571_CAL_KT			0x064
#define EN7571_CAL_KT_LT		GENMASK(31, 16)
#define EN7571_CAL_KT_HT		GENMASK(15, 0)
#define EN7571_CAL_KT_DEFAULT		0x00060020
#define EN7571_CAL_LOOP			0x090
#define EN7571_CAL_LOOP_SINGLE		1
#define EN7571_CAL_LOOP_OPEN		2
#define EN7571_CAL_MAGIC		0x094
#define EN7571_CAL_MAGIC_PROFILE	GENMASK(31, 24)
#define EN7571_CAL_MAGIC_CHIP		GENMASK(23, 0)
#define EN7571_CAL_MAGIC_EN7571		0x050701
#define EN7571_CAL_PROFILE_GPON		0x07
#define EN7571_CAL_PROFILE_XPON		0xa7

#define EN7571_RESET_SETTLE_US		1000
#define EN7571_TGEN_SETTLE_MS		10
#define EN7571_EFUSE_SETTLE_MS		50
#define EN7571_ACC_SETTLE_MS		20
#define EN7571_BANDGAP_SAMPLES		8

#define EN7571_BG_1V76_NV		1760000000LL
#define EN7571_BG_0V875_NV		875000000LL
#define EN7571_BG_1V76_UV		1760000
#define EN7571_ADC_SLOPE_NV_DEFAULT	5474000
#define EN7571_NV_PER_UV		1000

#define EN7571_TEMP_OFFSET_X10		4958
#define EN7571_TEMP_SLOPE_X10		3275
#define EN7571_TEMP_SLOPE_UNITY		256
#define EN7571_TEMP_SLOPE_DIV		10000
#define EN7571_TEMP_FIXED_MC		3440
#define EN7571_EFUSE_STEP_MC		300
#define EN7571_BOSA_OFFSET_MC		5000
#define EN7571_VCC_DIVIDER		2

#define EN7571_APD_KNEE_TEMP_MC		25000
#define EN7571_APD_KNEE_MV		35000
#define EN7571_APD_SLOPE_UP_UV		100000
#define EN7571_APD_SLOPE_DN_UV		70000
#define EN7571_APD_SLOPE_UV_PER_LSB	10000
#define EN7571_APD_KNEE_MV_PER_LSB	10
#define EN7571_APD_MV_PER_LSB		100
#define EN7571_APD_POINTS		4
#define EN7571_APD_CODES_PER_POINT	64
#define EN7571_APD_PERIOD_S		60
#define EN7571_APD_PERIOD_MIN_S		10

#define EN7571_KT_PERIOD_S		1

#define EN7571_TXSD_PAV_Q20		163112
#define EN7571_TXSD_PAV_GAIN_HIGH_Q20	108741
#define EN7571_TXSD_DELTA_Q20		1631118
#define EN7571_TXSD_FRAC_BITS		20
#define EN7571_TXSD_BASE		6
#define EN7571_TXSD_PAV_SHIFT		2
#define EN7571_TXSD_DARK_SHIFT		6
#define EN7571_TXSD_SAMPLES		8
#define EN7571_TXSD_SETTLE_US		5000

#define EN7571_RSSI_NOISE_MARGIN	0x32

#define EN7571_BIAS_MA_MUL		75
#define EN7571_BIAS_MA_DIV		3071
#define EN7571_BIAS_EXT_SHIFT		8
#define EN7571_BIAS_EXT_IMOD_MUL	4650
#define EN7571_BIAS_EXT_IMOD_DIV	4095
#define EN7571_BIAS_EXT_LSB_PER_MA	500

#define EN7571_TX_POWER_UW_PER_LSB	10
#define EN7571_RX_POWER_CAL_DIV		10
#define EN7571_RX_POWER_LSB_PER_UW	10
#define EN7571_RX_POWER_FRAC_BITS	20
#define EN7571_RX_POWER_MAX		65535

enum en7571_mode {
	EN7571_MODE_LOS_ONLY,
	EN7571_MODE_RX_ONLY,
	EN7571_MODE_FULL,
};

enum en7571_power_channel {
	EN7571_POWER_TX,
	EN7571_POWER_RX,
};

struct en7571_step {
	u16 reg;
	u8 mask;
	u8 val;
};

struct en7571 {
	struct device *dev;
	struct regmap *map;
	struct mutex lock;
	struct delayed_work apd_work;
	struct delayed_work kt_work;
	enum en7571_mode mode;
	u32 cal[EN7571_CAL_WORDS];
	s64 adc_slope_nv;
	s32 adc_offset_uv;
	s32 temp_offset_x10;
	s32 temp_slope_x10;
	s32 efuse_offset_mc;
	s32 bosa_offset_mc;
	s32 apd_slope_up_uv;
	s32 apd_slope_dn_uv;
	s32 apd_knee_mv;
	u32 apd_period_s;
	u32 kt;
	u32 pwradc_dark;
	u32 rssi_vref;
};

static const struct regmap_config en7571_regmap = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = EN7571_SW_RESET + 3,
};

static const struct en7571_step en7571_reset_steps[] = {
	{ EN7571_HW_RESET, EN7571_HW_RESET_RELEASE, 0 },
	{ EN7571_HW_RESET, EN7571_HW_RESET_RELEASE, EN7571_HW_RESET_RELEASE },
	{ EN7571_LOOP_EN, EN7571_LOOP_EN_SET, EN7571_LOOP_EN_SET },
};

static const struct en7571_step en7571_pwradc_steps[] = {
	{ EN7571_TIAMUX, EN7571_TIAMUX_SEL,
	  FIELD_PREP_CONST(EN7571_TIAMUX_SEL, EN7571_TIAMUX_SEL_MPD) },
	{ EN7571_PWRADC_PATH, EN7571_PWRADC_PATH_DARK, 0 },
	{ EN7571_PWRADC_EN, EN7571_PWRADC_EN_SEL, EN7571_PWRADC_EN_ON },
};

static const struct en7571_step en7571_apd_steps[] = {
	{ EN7571_APD_START, EN7571_APD_START_SOFT, EN7571_APD_START_SOFT },
	{ EN7571_APD_CTRL, EN7571_APD_CTRL_EN, EN7571_APD_CTRL_EN },
};

static const struct en7571_step en7571_loop_steps[] = {
	{ EN7571_P1_STEP, EN7571_P1_STEP_SIZE, EN7571_P1_STEP_SIZE_INIT },
	{ EN7571_MPDX_AVG, EN7571_MPDX_AVG_SHIFT, EN7571_MPDX_AVG_SHIFT_INIT },
	{ EN7571_PAVG, EN7571_PAVG_SHIFT, EN7571_PAVG_SHIFT_64 },
	{ EN7571_P1_INTERVAL, U8_MAX, 0 },
	{ EN7571_PAV_INTERVAL, U8_MAX, 0 },
	{ EN7571_TC_SCALE, EN7571_TC_SCALE_VAL, 0 },
	{ EN7571_KT_SEL, EN7571_KT_SEL_HW, 0 },
};

static const struct en7571_step en7571_los_steps[] = {
	{ EN7571_LOS_CAL, EN7571_LOS_CAL_TRIG, EN7571_LOS_CAL_TRIG },
	{ EN7571_LOS_STABLE, EN7571_LOS_STABLE_CNT,
	  EN7571_LOS_STABLE_CNT_INIT },
	{ EN7571_LOS_ADC2, EN7571_LOS_ADC2_EN, EN7571_LOS_ADC2_EN },
	{ EN7571_LOS_ADC1, EN7571_LOS_ADC1_EN, EN7571_LOS_ADC1_EN },
	{ EN7571_LOS_CONFIDENCE, EN7571_LOS_CONFIDENCE_VAL,
	  EN7571_LOS_CONFIDENCE_INIT },
	{ EN7571_LOS_COUNT, EN7571_LOS_COUNT_VAL, EN7571_LOS_COUNT_INIT },
};

static const struct en7571_step en7571_start_steps[] = {
	{ EN7571_ROGUE_CTRL, EN7571_ROGUE_CTRL_CLEAR, EN7571_ROGUE_CTRL_CLEAR },
	{ EN7571_SAFE_CTRL, EN7571_SAFE_CTRL_RESET, EN7571_SAFE_CTRL_RESET },
	{ EN7571_STEP_MPDH0, EN7571_STEP_MPDH_SIZE, 0 },
	{ EN7571_STEP_MPDH2, EN7571_STEP_MPDH_SIZE, 0 },
	{ EN7571_STEP_MPDH1, EN7571_STEP_MPDH_SIZE, 0 },
	{ EN7571_TGEN_DELAY, EN7571_TGEN_DELAY_T0, 0 },
	{ EN7571_HW_RESET, EN7571_HW_RESET_BURST_OFF,
	  EN7571_HW_RESET_BURST_OFF },
	{ EN7571_KT_SEL, EN7571_KT_SEL_HW, EN7571_KT_SEL_HW },
	{ EN7571_LOOP_RUN, EN7571_LOOP_RUN_SET, EN7571_LOOP_RUN_SET },
};

static const struct en7571_step en7571_rearm_steps[] = {
	{ EN7571_LOOP_RUN, EN7571_LOOP_RUN_SET, EN7571_LOOP_RUN_SET },
	{ EN7571_ROGUE_CTRL, EN7571_ROGUE_CTRL_CLEAR, EN7571_ROGUE_CTRL_CLEAR },
	{ EN7571_SAFE_CTRL, EN7571_SAFE_CTRL_RESET, EN7571_SAFE_CTRL_RESET },
};

static const u32 en7571_rssi_gain_factor[EN7571_RSSI_GAIN_MAX + 1] = {
	1, 4, 16, 64, 128, 256,
};

static const s32 en7571_apd_mv_default[EN7571_APD_POINTS] = {
	30000, 36000, 42000, 45600,
};

static u32 en7571_cal(const struct en7571 *priv, unsigned int offset)
{
	return priv->cal[offset / sizeof(u32)];
}

static int en7571_steps_run(struct en7571 *priv,
			    const struct en7571_step *steps, unsigned int num)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = regmap_update_bits(priv->map, steps[i].reg,
					 steps[i].mask, steps[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

static int en7571_read16(struct en7571 *priv, unsigned int reg, u32 *val)
{
	u8 buf[sizeof(u16)];
	int ret;

	ret = regmap_bulk_read(priv->map, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le16(buf);

	return 0;
}

static int en7571_write16(struct en7571 *priv, unsigned int reg, u16 val)
{
	u8 buf[sizeof(u16)];

	put_unaligned_le16(val, buf);

	return regmap_bulk_write(priv->map, reg, buf, sizeof(buf));
}

static int en7571_read32(struct en7571 *priv, unsigned int reg, u32 *val)
{
	u8 buf[sizeof(u32)];
	int ret;

	ret = regmap_bulk_read(priv->map, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le32(buf);

	return 0;
}

static int en7571_write32(struct en7571 *priv, unsigned int reg, u32 val)
{
	u8 buf[sizeof(u32)];

	put_unaligned_le32(val, buf);

	return regmap_bulk_write(priv->map, reg, buf, sizeof(buf));
}

static int en7571_update32(struct en7571 *priv, unsigned int reg, u32 mask,
			   u32 val)
{
	u32 tmp;
	int ret;

	ret = en7571_read32(priv, reg, &tmp);
	if (ret)
		return ret;

	return en7571_write32(priv, reg, (tmp & ~mask) | (val & mask));
}

static int en7571_detect(struct en7571 *priv)
{
	unsigned int id1, id2;
	int ret;

	ret = regmap_read(priv->map, EN7571_ID1, &id1);
	if (ret)
		return ret;

	ret = regmap_read(priv->map, EN7571_ID2, &id2);
	if (ret)
		return ret;

	if (id1 != EN7571_ID1_VAL || id2 < EN7571_ID2_MIN)
		return -ENODEV;

	return 0;
}

static bool en7571_cal_magic_valid(u32 magic)
{
	return FIELD_GET(EN7571_CAL_MAGIC_CHIP, magic) ==
	       EN7571_CAL_MAGIC_EN7571;
}

static int en7571_cal_import(struct en7571 *priv, const u8 *data)
{
	const u8 *magic = data + EN7571_CAL_MAGIC;
	bool le = en7571_cal_magic_valid(get_unaligned_le32(magic));
	bool be = en7571_cal_magic_valid(get_unaligned_be32(magic));
	unsigned int i;

	if (le == be)
		return -EINVAL;

	for (i = 0; i < EN7571_CAL_WORDS; i++) {
		const u8 *word = data + i * sizeof(u32);

		priv->cal[i] = le ? get_unaligned_le32(word) :
				    get_unaligned_be32(word);
	}

	return 0;
}

static int en7571_cal_get(struct en7571 *priv)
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

	if (len < EN7571_CAL_SIZE) {
		kfree(data);
		return dev_err_probe(priv->dev, -EINVAL,
				     "calibration is %zu bytes\n", len);
	}

	ret = en7571_cal_import(priv, data);
	kfree(data);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "calibration has no EN7571 magic\n");

	return 0;
}

static void en7571_cal_apply(struct en7571 *priv)
{
	u32 word;

	priv->bosa_offset_mc = EN7571_BOSA_OFFSET_MC;
	priv->temp_offset_x10 = EN7571_TEMP_OFFSET_X10;
	priv->temp_slope_x10 = EN7571_TEMP_SLOPE_X10;
	priv->apd_slope_up_uv = EN7571_APD_SLOPE_UP_UV;
	priv->apd_slope_dn_uv = EN7571_APD_SLOPE_DN_UV;
	priv->apd_knee_mv = EN7571_APD_KNEE_MV;
	priv->apd_period_s = EN7571_APD_PERIOD_S;
	priv->kt = EN7571_CAL_KT_DEFAULT;

	word = en7571_cal(priv, EN7571_CAL_TEMP_OFFSET);
	if (FIELD_GET(EN7571_CAL_LO, word) != EN7571_CAL_HALF_ERASED)
		priv->bosa_offset_mc =
			(s8)FIELD_GET(EN7571_CAL_TEMP_BOSA, word) * 1000;

	word = en7571_cal(priv, EN7571_CAL_TEMP_EXT);
	if (FIELD_GET(EN7571_CAL_LO, word) != EN7571_CAL_HALF_ERASED)
		priv->temp_slope_x10 = EN7571_TEMP_SLOPE_X10 *
				       FIELD_GET(EN7571_CAL_LO, word) /
				       EN7571_TEMP_SLOPE_UNITY;
	if (FIELD_GET(EN7571_CAL_HI, word) != EN7571_CAL_HALF_ERASED)
		priv->temp_offset_x10 +=
			(s16)FIELD_GET(EN7571_CAL_HI, word) * 10;

	word = en7571_cal(priv, EN7571_CAL_APD_SLOPE_UP);
	if (word != EN7571_CAL_ERASED)
		priv->apd_slope_up_uv = word * EN7571_APD_SLOPE_UV_PER_LSB;

	word = en7571_cal(priv, EN7571_CAL_APD_SLOPE_DN);
	if (word != EN7571_CAL_ERASED)
		priv->apd_slope_dn_uv = word * EN7571_APD_SLOPE_UV_PER_LSB;

	word = en7571_cal(priv, EN7571_CAL_APD_KNEE);
	if (word != EN7571_CAL_ERASED)
		priv->apd_knee_mv = word * EN7571_APD_KNEE_MV_PER_LSB;

	word = en7571_cal(priv, EN7571_CAL_APD_PERIOD);
	if (word != EN7571_CAL_ERASED)
		priv->apd_period_s = max(word, EN7571_APD_PERIOD_MIN_S);

	word = en7571_cal(priv, EN7571_CAL_KT);
	if (word != EN7571_CAL_ERASED)
		priv->kt = word;
}

static int en7571_reset(struct en7571 *priv)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_SW_RESET,
				 EN7571_SW_RESET_SEL, EN7571_SW_RESET_TRIG);
	if (ret)
		return ret;

	usleep_range(EN7571_RESET_SETTLE_US, 2 * EN7571_RESET_SETTLE_US);

	return en7571_steps_run(priv, en7571_reset_steps,
				ARRAY_SIZE(en7571_reset_steps));
}

static int en7571_svadc_read(struct en7571 *priv, u32 *code)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_SVADC_LATCH,
				 EN7571_SVADC_LATCH_TRIG,
				 EN7571_SVADC_LATCH_TRIG);
	if (ret)
		return ret;

	return en7571_read16(priv, EN7571_SVADC_DATA, code);
}

static int en7571_svadc_sample(struct en7571 *priv, unsigned int reg, u8 mask,
			       u8 sel, unsigned int samples, u32 *code)
{
	unsigned int i;
	u32 sum = 0;
	u32 one;
	int ret;

	ret = regmap_update_bits(priv->map, reg, mask, sel);
	if (ret)
		return ret;

	for (i = 0; i < samples; i++) {
		ret = en7571_svadc_read(priv, &one);
		if (ret)
			return ret;
		sum += one;
	}

	*code = DIV_ROUND_CLOSEST(sum, samples);

	return regmap_update_bits(priv->map, reg, mask, 0);
}

static int en7571_svadc_channel_sample(struct en7571 *priv, u8 channel,
				       unsigned int samples, u32 *code)
{
	return en7571_svadc_sample(priv, EN7571_SVADC_MUX,
				   EN7571_SVADC_MUX_SEL,
				   FIELD_PREP(EN7571_SVADC_MUX_SEL, channel),
				   samples, code);
}

static s32 en7571_adc_uv(const struct en7571 *priv, u32 code)
{
	return div_s64(priv->adc_slope_nv * code, EN7571_NV_PER_UV) +
	       priv->adc_offset_uv;
}

static int en7571_adc_calibrate(struct en7571 *priv)
{
	u32 high, low;
	int ret;

	ret = en7571_svadc_channel_sample(priv, EN7571_SVADC_MUX_BG_1V76,
					  EN7571_BANDGAP_SAMPLES, &high);
	if (ret)
		return ret;

	ret = en7571_svadc_sample(priv, EN7571_SVADC_REF,
				  EN7571_SVADC_REF_BG_0V875,
				  EN7571_SVADC_REF_BG_0V875,
				  EN7571_BANDGAP_SAMPLES, &low);
	if (ret)
		return ret;

	if (high <= low) {
		dev_warn(priv->dev, "bandgap codes %u and %u, default slope\n",
			 high, low);
		priv->adc_slope_nv = EN7571_ADC_SLOPE_NV_DEFAULT;
		priv->adc_offset_uv = 0;
		return 0;
	}

	priv->adc_slope_nv = div_s64(EN7571_BG_1V76_NV - EN7571_BG_0V875_NV,
				     high - low);
	priv->adc_offset_uv = EN7571_BG_1V76_UV -
			      div_s64(priv->adc_slope_nv * high,
				      EN7571_NV_PER_UV);

	return 0;
}

static int en7571_pwradc_accumulate(struct en7571 *priv, u32 *code)
{
	u32 raw;
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_PWRADC_ACC_CTRL,
				 EN7571_PWRADC_ACC_CTRL_COUNT,
				 EN7571_PWRADC_ACC_COUNT_1024);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_PWRADC_ACC_CTRL,
				 EN7571_PWRADC_ACC_CTRL_TRIG,
				 EN7571_PWRADC_ACC_CTRL_TRIG);
	if (ret)
		return ret;

	msleep(EN7571_ACC_SETTLE_MS);

	ret = en7571_read32(priv, EN7571_PWRADC_ACC, &raw);
	if (ret)
		return ret;

	*code = 0;
	if (raw & EN7571_PWRADC_ACC_VALID)
		*code = FIELD_GET(EN7571_PWRADC_ACC_SUM, raw) >>
			EN7571_PWRADC_ACC_SHIFT;

	return 0;
}

static int en7571_pwradc_dark_get(struct en7571 *priv)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_PWRADC_PATH,
				 EN7571_PWRADC_PATH_DARK,
				 EN7571_PWRADC_PATH_DARK);
	if (ret)
		return ret;

	ret = en7571_pwradc_accumulate(priv, &priv->pwradc_dark);
	if (ret)
		return ret;

	return en7571_steps_run(priv, en7571_pwradc_steps,
				ARRAY_SIZE(en7571_pwradc_steps));
}

static int en7571_pwradc_sample(struct en7571 *priv, s32 *code)
{
	unsigned int i;
	u32 sum = 0;
	u32 raw;
	int ret;

	for (i = 0; i < EN7571_TXSD_SAMPLES; i++) {
		ret = regmap_write_bits(priv->map, EN7571_PWRADC_ACC_CTRL,
					EN7571_PWRADC_ACC_CTRL_TRIG,
					EN7571_PWRADC_ACC_CTRL_TRIG);
		if (ret)
			return ret;

		ret = en7571_read16(priv, EN7571_PWRADC_DATA, &raw);
		if (ret)
			return ret;

		sum += FIELD_GET(EN7571_PWRADC_DATA_VAL, raw);
	}

	*code = DIV_ROUND_CLOSEST(sum, EN7571_TXSD_SAMPLES);

	return 0;
}

static int en7571_rssi_vref_get(struct en7571 *priv)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_CFG,
				 EN7571_RSSI_CFG_CAL | EN7571_RSSI_CFG_VMODE,
				 EN7571_RSSI_CFG_CAL | EN7571_RSSI_CFG_VMODE);
	if (ret)
		return ret;

	ret = en7571_svadc_channel_sample(priv, EN7571_SVADC_MUX_RSSI, 1,
					  &priv->rssi_vref);
	if (ret)
		return ret;

	return regmap_update_bits(priv->map, EN7571_RSSI_CFG,
				  EN7571_RSSI_CFG_CAL | EN7571_RSSI_CFG_VMODE,
				  0);
}

static int en7571_efuse_get(struct en7571 *priv)
{
	unsigned int code;
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_EFUSE_TRIG,
				 EN7571_EFUSE_TRIG_READ,
				 EN7571_EFUSE_TRIG_READ);
	if (ret)
		return ret;

	msleep(EN7571_EFUSE_SETTLE_MS);

	ret = regmap_read(priv->map, EN7571_EFUSE_TEMP, &code);
	if (ret)
		return ret;

	priv->efuse_offset_mc = (s8)code * EN7571_EFUSE_STEP_MC;

	return 0;
}

static int en7571_temp_read(struct en7571 *priv, s32 *temp_mc)
{
	u32 code;
	int ret;

	ret = en7571_svadc_channel_sample(priv, EN7571_SVADC_MUX_TEMP, 1,
					  &code);
	if (ret)
		return ret;

	*temp_mc = 100 * priv->temp_offset_x10 -
		   div_s64((s64)priv->temp_slope_x10 *
			   en7571_adc_uv(priv, code), EN7571_TEMP_SLOPE_DIV) -
		   priv->efuse_offset_mc - EN7571_TEMP_FIXED_MC;

	return 0;
}

static int en7571_vcc_read(struct en7571 *priv, long *mv)
{
	int ret, err;
	u32 code;

	ret = regmap_update_bits(priv->map, EN7571_LA_PWD,
				 EN7571_LA_PWD_RX_HIGHZ,
				 EN7571_LA_PWD_RX_HIGHZ);
	if (ret)
		return ret;

	ret = en7571_svadc_channel_sample(priv, EN7571_SVADC_MUX_VCC, 1,
					  &code);
	err = regmap_update_bits(priv->map, EN7571_LA_PWD,
				 EN7571_LA_PWD_RX_HIGHZ, 0);
	if (ret)
		return ret;
	if (err)
		return err;

	*mv = EN7571_VCC_DIVIDER * en7571_adc_uv(priv, code) / 1000;

	return 0;
}

static int en7571_loop_read32(struct en7571 *priv, unsigned int reg, u32 *raw)
{
	int ret, err;

	ret = en7571_write16(priv, EN7571_LOOP_DELTA, 0);
	if (ret)
		return ret;

	ret = en7571_read32(priv, reg, raw);
	err = en7571_write16(priv, EN7571_LOOP_DELTA,
			     FIELD_PREP(EN7571_LOOP_DELTA_IAV,
					EN7571_LOOP_DELTA_IAV_MAX) |
			     FIELD_PREP(EN7571_LOOP_DELTA_IMOD,
					EN7571_LOOP_DELTA_IMOD_MAX));

	return ret ? ret : err;
}

static int en7571_current_read(struct en7571 *priv, unsigned int reg,
			       u32 *code)
{
	u32 raw;
	int ret;

	ret = en7571_loop_read32(priv, reg, &raw);
	if (ret)
		return ret;

	*code = FIELD_GET(EN7571_CURRENT_NOW, raw);

	return 0;
}

static int en7571_bias_read(struct en7571 *priv, long *ma)
{
	u32 ext = en7571_cal(priv, EN7571_CAL_BIAS_EXT);
	u32 ibias, imod;
	s32 lsb;
	int ret;

	ret = en7571_current_read(priv, EN7571_IBIAS_NOW, &ibias);
	if (ret)
		return ret;

	if (ext == EN7571_CAL_ERASED) {
		*ma = DIV_ROUND_CLOSEST(ibias * EN7571_BIAS_MA_MUL,
					EN7571_BIAS_MA_DIV);
		return 0;
	}

	ret = en7571_current_read(priv, EN7571_IMOD_NOW, &imod);
	if (ret)
		return ret;

	lsb = ((ibias * FIELD_GET(EN7571_CAL_LO, ext)) >>
	       EN7571_BIAS_EXT_SHIFT) +
	      (s16)FIELD_GET(EN7571_CAL_HI, ext) +
	      imod * EN7571_BIAS_EXT_IMOD_MUL / EN7571_BIAS_EXT_IMOD_DIV;

	*ma = DIV_ROUND_CLOSEST(max(lsb, 0), EN7571_BIAS_EXT_LSB_PER_MA);

	return 0;
}

static int en7571_tx_power_read(struct en7571 *priv, long *uw)
{
	u32 point = en7571_cal(priv, EN7571_CAL_TX_POWER);
	s32 span, level;
	u32 code;
	int ret;

	if (point == EN7571_CAL_ERASED)
		return -ENODATA;

	span = FIELD_GET(EN7571_CAL_LO, point) - priv->pwradc_dark;
	if (!span)
		return -ENODATA;

	ret = en7571_pwradc_accumulate(priv, &code);
	if (ret)
		return ret;

	level = max(code, priv->pwradc_dark) - priv->pwradc_dark;

	*uw = div_s64((s64)level * FIELD_GET(EN7571_CAL_HI, point) *
		      EN7571_TX_POWER_UW_PER_LSB, span);

	return 0;
}

static int en7571_rssi_accumulate(struct en7571 *priv, unsigned int gain,
				  bool *valid, u32 *code)
{
	u32 raw;
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_GAIN,
				 EN7571_RSSI_GAIN_SEL, gain);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_ACC_CTRL,
				 EN7571_RSSI_ACC_CTRL_TRIG,
				 EN7571_RSSI_ACC_CTRL_TRIG);
	if (ret)
		return ret;

	msleep(EN7571_ACC_SETTLE_MS);

	ret = en7571_read32(priv, EN7571_RSSI_ACC, &raw);
	if (ret)
		return ret;

	*valid = !!(raw & EN7571_RSSI_ACC_VALID);
	*code = FIELD_GET(EN7571_RSSI_ACC_SUM, raw) >> EN7571_RSSI_ACC_SHIFT;

	return 0;
}

static int en7571_rssi_sweep(struct en7571 *priv, u32 *rssi)
{
	u32 level = 0, factor = 1;
	bool valid;
	u32 code;
	int gain;
	int ret;

	for (gain = EN7571_RSSI_GAIN_MAX; gain >= 0; gain--) {
		ret = en7571_rssi_accumulate(priv, gain, &valid, &code);
		if (ret)
			return ret;

		if (!valid)
			continue;

		level = code;
		factor = en7571_rssi_gain_factor[gain];
		if (level + EN7571_RSSI_NOISE_MARGIN < priv->rssi_vref)
			break;
	}

	*rssi = 0;
	if (priv->rssi_vref > level)
		*rssi = (priv->rssi_vref - level) * factor;

	return 0;
}

static int en7571_rssi_restore(struct en7571 *priv)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_ACC_CTRL,
				 EN7571_RSSI_ACC_CTRL_COUNT, 0);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_GAIN,
				 EN7571_RSSI_GAIN_SEL, EN7571_RSSI_GAIN_MAX);
	if (ret)
		return ret;

	return regmap_update_bits(priv->map, EN7571_SVADC_MUX,
				  EN7571_SVADC_MUX_SEL, 0);
}

static int en7571_rssi_read(struct en7571 *priv, u32 *rssi)
{
	int ret, err;

	ret = regmap_update_bits(priv->map, EN7571_SVADC_MUX,
				 EN7571_SVADC_MUX_SEL,
				 FIELD_PREP(EN7571_SVADC_MUX_SEL,
					    EN7571_SVADC_MUX_RSSI));
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_RSSI_ACC_CTRL,
				 EN7571_RSSI_ACC_CTRL_COUNT,
				 FIELD_PREP(EN7571_RSSI_ACC_CTRL_COUNT,
					    EN7571_RSSI_ACC_COUNT_1024));
	if (ret)
		return ret;

	ret = en7571_rssi_sweep(priv, rssi);
	err = en7571_rssi_restore(priv);

	return ret ? ret : err;
}

static s64 en7571_rx_power_ratio(u32 point)
{
	s32 power = FIELD_GET(EN7571_CAL_HI, point) / EN7571_RX_POWER_CAL_DIV;

	return div_s64((s64)power << EN7571_RX_POWER_FRAC_BITS,
		       FIELD_GET(EN7571_CAL_LO, point));
}

static int en7571_rx_power_read(struct en7571 *priv, long *uw)
{
	u32 mid = en7571_cal(priv, EN7571_CAL_RX_POWER_2);
	u32 high, low, rssi;
	s64 a, b, lsb;
	s32 span;
	int ret;

	ret = en7571_rssi_read(priv, &rssi);
	if (ret)
		return ret;

	rssi = min(rssi, EN7571_RX_POWER_MAX);

	if (rssi <= FIELD_GET(EN7571_CAL_LO, mid)) {
		low = mid;
		high = en7571_cal(priv, EN7571_CAL_RX_POWER_3);
	} else {
		low = en7571_cal(priv, EN7571_CAL_RX_POWER_1);
		high = mid;
	}

	if (low == EN7571_CAL_ERASED || high == EN7571_CAL_ERASED)
		return -ENODATA;

	span = FIELD_GET(EN7571_CAL_LO, high) - FIELD_GET(EN7571_CAL_LO, low);
	if (!span || !FIELD_GET(EN7571_CAL_LO, high) ||
	    !FIELD_GET(EN7571_CAL_LO, low))
		return -ENODATA;

	a = div_s64(en7571_rx_power_ratio(high) - en7571_rx_power_ratio(low),
		    span);
	b = en7571_rx_power_ratio(high) - a * FIELD_GET(EN7571_CAL_LO, high);
	lsb = (a * rssi * rssi + b * rssi) >> (EN7571_RX_POWER_FRAC_BITS - 1);
	lsb = clamp((lsb + 1) >> 1, 0, EN7571_RX_POWER_MAX);

	*uw = DIV_ROUND_CLOSEST((u32)lsb, EN7571_RX_POWER_LSB_PER_UW);

	return 0;
}

static int en7571_tgen_restore(struct en7571 *priv, u8 delay)
{
	u32 word = en7571_cal(priv, EN7571_CAL_TGEN);
	u8 t0c = 0, t1c = 0;
	int ret;

	if (word != EN7571_CAL_ERASED) {
		t0c = FIELD_GET(EN7571_CAL_TGEN_T0C, word);
		t1c = FIELD_GET(EN7571_CAL_TGEN_T1C, word);
	}

	ret = regmap_write(priv->map, EN7571_TGEN_DELAY, delay);
	if (ret)
		return ret;

	ret = regmap_write(priv->map, EN7571_TGEN_T1C, t1c);
	if (ret)
		return ret;

	ret = regmap_write(priv->map, EN7571_TGEN_T0C, t0c);
	if (ret)
		return ret;

	msleep(EN7571_TGEN_SETTLE_MS);

	ret = regmap_update_bits(priv->map, EN7571_TGEN_CTRL,
				 EN7571_TGEN_CTRL_RESET,
				 EN7571_TGEN_CTRL_RESET);
	if (ret)
		return ret;

	msleep(EN7571_TGEN_SETTLE_MS);

	ret = regmap_update_bits(priv->map, EN7571_TGEN_CTRL,
				 EN7571_TGEN_CTRL_RESET, 0);
	if (ret)
		return ret;

	msleep(EN7571_TGEN_SETTLE_MS);

	return regmap_update_bits(priv->map, EN7571_TGEN_CTRL,
				  EN7571_TGEN_CTRL_ERC_EN,
				  EN7571_TGEN_CTRL_ERC_EN);
}

static void en7571_apd_points_get(const struct en7571 *priv, s32 *mv)
{
	u32 word;

	memcpy(mv, en7571_apd_mv_default, sizeof(en7571_apd_mv_default));

	word = en7571_cal(priv, EN7571_CAL_APD_VOLT_A);
	if (word != EN7571_CAL_ERASED) {
		mv[0] = FIELD_GET(EN7571_CAL_HI, word) * EN7571_APD_MV_PER_LSB;
		mv[1] = FIELD_GET(EN7571_CAL_LO, word) * EN7571_APD_MV_PER_LSB;
	}

	word = en7571_cal(priv, EN7571_CAL_APD_VOLT_B);
	if (word != EN7571_CAL_ERASED) {
		mv[2] = FIELD_GET(EN7571_CAL_HI, word) * EN7571_APD_MV_PER_LSB;
		mv[3] = FIELD_GET(EN7571_CAL_LO, word) * EN7571_APD_MV_PER_LSB;
	}
}

static int en7571_apd_code_get(const struct en7571 *priv, s32 target_mv)
{
	s32 mv[EN7571_APD_POINTS];
	unsigned int segment = 0;
	unsigned int point;
	s32 step, code;

	en7571_apd_points_get(priv, mv);

	if (mv[1] <= mv[0] || mv[2] <= mv[1] || mv[3] <= mv[2])
		return -EINVAL;

	for (point = 1; point < EN7571_APD_POINTS; point++)
		if (target_mv >= mv[point])
			segment = point;

	step = (mv[min(segment, EN7571_APD_POINTS - 2) + 1] -
		mv[min(segment, EN7571_APD_POINTS - 2)]) /
	       EN7571_APD_CODES_PER_POINT;

	code = segment * EN7571_APD_CODES_PER_POINT;
	if (step)
		code += (target_mv - mv[segment]) / step;

	return clamp(code, 0, EN7571_APD_DAC_MAX);
}

static int en7571_apd_update(struct en7571 *priv)
{
	s32 temp_mc, delta_mc, target_mv;
	int code;
	int ret;

	ret = en7571_temp_read(priv, &temp_mc);
	if (ret)
		return ret;

	delta_mc = temp_mc - priv->bosa_offset_mc - EN7571_APD_KNEE_TEMP_MC;
	if (delta_mc > 0)
		target_mv = priv->apd_knee_mv +
			    div_s64((s64)priv->apd_slope_up_uv * delta_mc,
				    1000000);
	else
		target_mv = priv->apd_knee_mv +
			    div_s64((s64)priv->apd_slope_dn_uv * delta_mc,
				    1000000);

	code = en7571_apd_code_get(priv, target_mv);
	if (code < 0)
		return code;

	return regmap_write(priv->map, EN7571_APD_DAC, code);
}

static void en7571_apd_work(struct work_struct *work)
{
	struct en7571 *priv = container_of(to_delayed_work(work),
					   struct en7571, apd_work);
	int ret;

	mutex_lock(&priv->lock);
	ret = en7571_apd_update(priv);
	mutex_unlock(&priv->lock);

	if (ret)
		dev_warn_ratelimited(priv->dev, "APD update failed: %d\n",
				     ret);

	schedule_delayed_work(&priv->apd_work, priv->apd_period_s * HZ);
}

static int en7571_kt_update(struct en7571 *priv)
{
	u32 iav_cal = FIELD_GET(EN7571_CAL_IAV,
				en7571_cal(priv, EN7571_CAL_IAV_IMOD));
	u32 factor = FIELD_GET(EN7571_CAL_KT_LT, priv->kt);
	u32 raw;
	int ret;

	ret = en7571_loop_read32(priv, EN7571_IAV_NOW, &raw);
	if (ret)
		return ret;

	if (FIELD_GET(EN7571_IAV_NOW_VAL, raw) >= iav_cal)
		factor = FIELD_GET(EN7571_CAL_KT_HT, priv->kt);

	return en7571_update32(priv, EN7571_KT_SEL, EN7571_KT_SEL_FACTOR,
			       FIELD_PREP(EN7571_KT_SEL_FACTOR, factor));
}

static void en7571_kt_work(struct work_struct *work)
{
	struct en7571 *priv = container_of(to_delayed_work(work),
					   struct en7571, kt_work);
	int ret;

	mutex_lock(&priv->lock);
	ret = en7571_kt_update(priv);
	mutex_unlock(&priv->lock);

	if (ret)
		dev_warn_ratelimited(priv->dev, "KT update failed: %d\n", ret);

	schedule_delayed_work(&priv->kt_work, EN7571_KT_PERIOD_S * HZ);
}

static int en7571_loop_init(struct en7571 *priv)
{
	u32 imax = FIELD_PREP(EN7571_IMAX_VAL, EN7571_IMAX_INIT);
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_TIA_CFG,
				 EN7571_TIA_CFG_GAIN |
				 EN7571_TIA_CFG_BANDWIDTH, 0);
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_IBIAS_LIMIT, EN7571_LIMIT_MIN,
			      FIELD_PREP(EN7571_LIMIT_MIN,
					 EN7571_IBIAS_LIMIT_MIN));
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_IMOD_LIMIT, EN7571_LIMIT_MIN,
			      FIELD_PREP(EN7571_LIMIT_MIN,
					 EN7571_IMOD_LIMIT_MIN));
	if (ret)
		return ret;

	ret = en7571_write32(priv, EN7571_IMAX_A, imax);
	if (ret)
		return ret;

	ret = en7571_write32(priv, EN7571_IMAX_B, imax);
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_CURRENT_CMD,
			      EN7571_CURRENT_CMD_IAV | EN7571_CURRENT_CMD_IMOD,
			      FIELD_PREP(EN7571_CURRENT_CMD_IAV,
					 EN7571_CURRENT_CMD_IAV_INIT) |
			      FIELD_PREP(EN7571_CURRENT_CMD_IMOD,
					 EN7571_CURRENT_CMD_IMOD_INIT));
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_STEP_A,
			      EN7571_STEP_A_MU | EN7571_STEP_A_PAV0 |
			      EN7571_STEP_A_MPDH0 | EN7571_STEP_A_PAV1,
			      FIELD_PREP(EN7571_STEP_A_MU,
					 EN7571_STEP_MU_INIT) |
			      FIELD_PREP(EN7571_STEP_A_PAV0,
					 EN7571_STEP_PAV_INIT) |
			      FIELD_PREP(EN7571_STEP_A_MPDH0,
					 EN7571_STEP_MPDH_INIT) |
			      FIELD_PREP(EN7571_STEP_A_PAV1,
					 EN7571_STEP_PAV_INIT));
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_STEP_B,
			      EN7571_STEP_B_MPDH1 | EN7571_STEP_B_PAV2 |
			      EN7571_STEP_B_MPDH2,
			      FIELD_PREP(EN7571_STEP_B_MPDH1,
					 EN7571_STEP_MPDH_INIT) |
			      FIELD_PREP(EN7571_STEP_B_PAV2,
					 EN7571_STEP_PAV_INIT) |
			      FIELD_PREP(EN7571_STEP_B_MPDH2,
					 EN7571_STEP_MPDH_INIT));
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_LOOP_DELTA,
			      EN7571_LOOP_DELTA_IAV | EN7571_LOOP_DELTA_IMOD |
			      EN7571_LOOP_DELTA_UPDATEPD,
			      FIELD_PREP(EN7571_LOOP_DELTA_IAV,
					 EN7571_LOOP_DELTA_IAV_MAX) |
			      FIELD_PREP(EN7571_LOOP_DELTA_IMOD,
					 EN7571_LOOP_DELTA_IMOD_MAX) |
			      FIELD_PREP(EN7571_LOOP_DELTA_UPDATEPD,
					 EN7571_LOOP_DELTA_UPDATEPD_INIT));
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_POWER_MODE,
				 EN7571_POWER_MODE_FORCE,
				 EN7571_POWER_MODE_FORCE);
	if (ret)
		return ret;

	ret = en7571_update32(priv, EN7571_P1_TIMER, EN7571_P1_TIMER_VAL,
			      EN7571_P1_TIMER_INIT);
	if (ret)
		return ret;

	return en7571_steps_run(priv, en7571_loop_steps,
				ARRAY_SIZE(en7571_loop_steps));
}

static int en7571_current_restore(struct en7571 *priv)
{
	u32 word = en7571_cal(priv, EN7571_CAL_IAV_IMOD);
	u32 val;
	int ret;

	if (word == EN7571_CAL_ERASED)
		return 0;

	val = FIELD_PREP(EN7571_CURRENT_CMD_IAV,
			 FIELD_GET(EN7571_CAL_IAV, word)) |
	      FIELD_PREP(EN7571_CURRENT_CMD_IMOD,
			 FIELD_GET(EN7571_CAL_IMOD, word));

	ret = en7571_write32(priv, EN7571_CURRENT_CMD, val);
	if (ret)
		return ret;

	return en7571_write32(priv, EN7571_CURRENT_MIRROR, val);
}

static int en7571_power_restore(struct en7571 *priv)
{
	u32 word = en7571_cal(priv, EN7571_CAL_PAV_P1);
	u32 pav, p1;
	int ret;

	if (word == EN7571_CAL_ERASED)
		return 0;

	pav = FIELD_GET(EN7571_CAL_PAV, word);
	p1 = FIELD_GET(EN7571_CAL_P1, word);

	ret = en7571_write32(priv, EN7571_POWER_CMD,
			     FIELD_PREP(EN7571_POWER_CMD_PAV, pav) |
			     FIELD_PREP(EN7571_POWER_CMD_P1, p1));
	if (ret)
		return ret;

	return en7571_write32(priv, EN7571_POWER_MIRROR,
			      FIELD_PREP(EN7571_POWER_MIRROR_PAV, pav) |
			      FIELD_PREP(EN7571_POWER_MIRROR_P1, p1));
}

static int en7571_seed_restore(struct en7571 *priv)
{
	u32 word = en7571_cal(priv, EN7571_CAL_SEED);
	int ret;

	if (word == EN7571_CAL_ERASED)
		return 0;

	ret = en7571_write16(priv, EN7571_IBIAS_SEED,
			     FIELD_PREP(EN7571_CURRENT_SEED,
					FIELD_GET(EN7571_CAL_SEED_IBIAS,
						  word)));
	if (ret)
		return ret;

	return en7571_write16(priv, EN7571_IMOD_SEED,
			      FIELD_PREP(EN7571_CURRENT_SEED,
					 FIELD_GET(EN7571_CAL_SEED_IMOD,
						   word)));
}

static int en7571_tia_restore(struct en7571 *priv)
{
	u32 word = en7571_cal(priv, EN7571_CAL_TIA);

	if (word == EN7571_CAL_ERASED)
		return 0;

	return regmap_update_bits(priv->map, EN7571_TIA_CFG,
				  EN7571_TIA_CFG_GAIN |
				  EN7571_TIA_CFG_BANDWIDTH,
				  FIELD_PREP(EN7571_TIA_CFG_GAIN,
					     FIELD_GET(EN7571_CAL_TIA_GAIN,
						       word)) |
				  FIELD_PREP(EN7571_TIA_CFG_BANDWIDTH,
					     FIELD_GET(EN7571_CAL_TIA_BANDWIDTH,
						       word)));
}

static int en7571_tiasd_write(struct en7571 *priv, u32 level)
{
	int ret;

	ret = regmap_write(priv->map, EN7571_TIASD_LO, level & U8_MAX);
	if (ret)
		return ret;

	return regmap_update_bits(priv->map, EN7571_TIASD_HI,
				  EN7571_TIASD_HI_BIT8,
				  level > U8_MAX ? EN7571_TIASD_HI_BIT8 : 0);
}

static int en7571_txsd_level_get(struct en7571 *priv, s32 flat, s32 detect,
				 u32 *level)
{
	u32 word = en7571_cal(priv, EN7571_CAL_PAV_P1);
	s64 pav_q20 = EN7571_TXSD_PAV_Q20;
	unsigned int tia;
	s64 sum;
	s32 pav;
	int ret;

	ret = regmap_read(priv->map, EN7571_TIA_CFG, &tia);
	if (ret)
		return ret;

	if (tia & EN7571_TIA_CFG_GAIN_HIGH)
		pav_q20 = EN7571_TXSD_PAV_GAIN_HIGH_Q20;

	pav = (FIELD_GET(EN7571_CAL_PAV, word) >> EN7571_TXSD_PAV_SHIFT) -
	      (priv->pwradc_dark >> EN7571_TXSD_DARK_SHIFT);
	sum = pav_q20 * pav + (s64)EN7571_TXSD_DELTA_Q20 * (flat - detect) +
	      ((s64)EN7571_TXSD_BASE << EN7571_TXSD_FRAC_BITS);

	*level = clamp(sum >> EN7571_TXSD_FRAC_BITS, 0, EN7571_TIASD_MAX);

	return 0;
}

static int en7571_txsd_calibrate(struct en7571 *priv)
{
	unsigned int tiamux;
	s32 flat, detect;
	u32 level;
	int ret;

	ret = en7571_tiasd_write(priv, 0);
	if (ret)
		return ret;

	ret = regmap_read(priv->map, EN7571_TIAMUX, &tiamux);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_TIAMUX, EN7571_TIAMUX_SEL,
				 FIELD_PREP(EN7571_TIAMUX_SEL,
					    EN7571_TIAMUX_SEL_TIAFLT));
	if (ret)
		return ret;

	usleep_range(EN7571_TXSD_SETTLE_US, 2 * EN7571_TXSD_SETTLE_US);

	ret = en7571_pwradc_sample(priv, &flat);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->map, EN7571_TIAMUX, EN7571_TIAMUX_SEL,
				 FIELD_PREP(EN7571_TIAMUX_SEL,
					    EN7571_TIAMUX_SEL_TIASD));
	if (ret)
		return ret;

	ret = en7571_pwradc_sample(priv, &detect);
	if (ret)
		return ret;

	ret = en7571_txsd_level_get(priv, flat, detect, &level);
	if (ret)
		return ret;

	ret = en7571_tiasd_write(priv, level);
	if (ret)
		return ret;

	return regmap_write(priv->map, EN7571_TIAMUX, tiamux);
}

static int en7571_los_init(struct en7571 *priv)
{
	u32 word = en7571_cal(priv, EN7571_CAL_LOS);
	u8 los = EN7571_LOS_LOS_THLD_DEFAULT;
	u8 sd = EN7571_LOS_SD_THLD_DEFAULT;
	int ret;

	ret = en7571_steps_run(priv, en7571_los_steps,
			       ARRAY_SIZE(en7571_los_steps));
	if (ret)
		return ret;

	if (word != EN7571_CAL_ERASED) {
		los = FIELD_GET(EN7571_CAL_LOS_LOS, word);
		sd = FIELD_GET(EN7571_CAL_LOS_SD, word);
	}

	ret = regmap_update_bits(priv->map, EN7571_LOS_LOS_THLD,
				 EN7571_LOS_THLD, los);
	if (ret)
		return ret;

	return regmap_update_bits(priv->map, EN7571_LOS_SD_THLD,
				  EN7571_LOS_THLD, sd);
}

static enum en7571_mode en7571_mode_get(struct en7571 *priv, u8 *delay)
{
	u32 magic = en7571_cal(priv, EN7571_CAL_MAGIC);
	u32 loop = en7571_cal(priv, EN7571_CAL_LOOP);

	switch (FIELD_GET(EN7571_CAL_MAGIC_PROFILE, magic)) {
	case EN7571_CAL_PROFILE_GPON:
		*delay = EN7571_TGEN_DELAY_GPON;
		break;
	case EN7571_CAL_PROFILE_XPON:
		*delay = EN7571_TGEN_DELAY_XPON;
		break;
	default:
		dev_err(priv->dev,
			"calibration magic 0x%08x, only the LOS detector runs\n",
			magic);
		return EN7571_MODE_LOS_ONLY;
	}

	if (loop == EN7571_CAL_LOOP_SINGLE || loop == EN7571_CAL_LOOP_OPEN) {
		dev_err(priv->dev,
			"loop mode %u is not supported, only the receiver runs\n",
			loop);
		return EN7571_MODE_RX_ONLY;
	}

	return EN7571_MODE_FULL;
}

static int en7571_monitor_init(struct en7571 *priv)
{
	int ret;

	ret = en7571_reset(priv);
	if (ret)
		return ret;

	ret = en7571_pwradc_dark_get(priv);
	if (ret)
		return ret;

	ret = en7571_adc_calibrate(priv);
	if (ret)
		return ret;

	ret = en7571_rssi_vref_get(priv);
	if (ret)
		return ret;

	return en7571_efuse_get(priv);
}

static int en7571_frontend_init(struct en7571 *priv, u8 delay)
{
	int ret;

	ret = en7571_tgen_restore(priv, delay);
	if (ret)
		return ret;

	ret = en7571_steps_run(priv, en7571_apd_steps,
			       ARRAY_SIZE(en7571_apd_steps));
	if (ret)
		return ret;

	return en7571_apd_update(priv);
}

static int en7571_rssi_gain_init(struct en7571 *priv)
{
	return regmap_update_bits(priv->map, EN7571_RSSI_GAIN,
				  EN7571_RSSI_GAIN_SEL, EN7571_RSSI_GAIN_MAX);
}

static int en7571_laser_quiesce(struct en7571 *priv)
{
	int ret;

	ret = regmap_update_bits(priv->map, EN7571_LOOP_RUN,
				 EN7571_LOOP_RUN_SET, 0);
	if (ret)
		return ret;

	ret = en7571_write32(priv, EN7571_CURRENT_CMD, 0);
	if (ret)
		return ret;

	return en7571_write32(priv, EN7571_POWER_CMD, 0);
}

static int en7571_laser_init(struct en7571 *priv)
{
	int ret;

	ret = en7571_loop_init(priv);
	if (ret)
		return ret;

	ret = en7571_current_restore(priv);
	if (ret)
		return ret;

	ret = en7571_power_restore(priv);
	if (ret)
		return ret;

	ret = en7571_seed_restore(priv);
	if (ret)
		return ret;

	ret = en7571_tia_restore(priv);
	if (ret)
		return ret;

	ret = en7571_txsd_calibrate(priv);
	if (ret)
		return ret;

	ret = en7571_rssi_gain_init(priv);
	if (ret)
		return ret;

	ret = en7571_los_init(priv);
	if (ret)
		return ret;

	ret = en7571_kt_update(priv);
	if (ret)
		return ret;

	return en7571_steps_run(priv, en7571_start_steps,
				ARRAY_SIZE(en7571_start_steps));
}

static int en7571_chip_init(struct en7571 *priv, u8 delay)
{
	int ret;

	ret = en7571_monitor_init(priv);
	if (ret)
		return ret;

	if (priv->mode != EN7571_MODE_FULL) {
		ret = en7571_laser_quiesce(priv);
		if (ret)
			return ret;
	}

	if (priv->mode != EN7571_MODE_LOS_ONLY) {
		ret = en7571_frontend_init(priv, delay);
		if (ret)
			return ret;
	}

	if (priv->mode == EN7571_MODE_FULL)
		return en7571_laser_init(priv);

	ret = en7571_rssi_gain_init(priv);
	if (ret)
		return ret;

	return en7571_los_init(priv);
}

/**
 * en7571_tx_supported() - tell whether an EN7571 can drive its laser
 * @dev: the I2C device of the chip, with its driver bound
 *
 * Return: true if the driver started the laser control loop, false if the
 * transmitter disable line of the board must stay active.
 */
bool en7571_tx_supported(struct device *dev)
{
	struct en7571 *priv = dev_get_drvdata(dev);

	return priv->mode == EN7571_MODE_FULL;
}
EXPORT_SYMBOL_GPL(en7571_tx_supported);

/**
 * en7571_tx_rearm() - rearm the transmitter of an EN7571
 * @dev: the I2C device of the chip
 *
 * The chip latches its safe circuit and its rogue ONU detector while the
 * transmitter disable line of the board is active. The latches keep the
 * laser off after the line is released. Call this function after each
 * release of the line.
 *
 * Return: 0 on success, -ENODEV if no driver is bound to @dev, -EOPNOTSUPP
 * if the driver did not start the laser control loop, or the error of the
 * I2C transfer.
 */
int en7571_tx_rearm(struct device *dev)
{
	struct en7571 *priv = dev_get_drvdata(dev);

	if (!priv)
		return -ENODEV;

	if (priv->mode != EN7571_MODE_FULL)
		return -EOPNOTSUPP;

	return en7571_steps_run(priv, en7571_rearm_steps,
				ARRAY_SIZE(en7571_rearm_steps));
}
EXPORT_SYMBOL_GPL(en7571_tx_rearm);

#if IS_ENABLED(CONFIG_HWMON)

static const char * const en7571_power_labels[] = {
	[EN7571_POWER_TX] = "tx_power",
	[EN7571_POWER_RX] = "rx_power",
};

static const struct hwmon_channel_info * const en7571_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT | HWMON_I_LABEL),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT | HWMON_C_LABEL),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL),
	NULL
};

static int en7571_hwmon_temp_read(struct en7571 *priv, long *val)
{
	s32 temp_mc;
	int ret;

	ret = en7571_temp_read(priv, &temp_mc);
	if (ret)
		return ret;

	*val = temp_mc;

	return 0;
}

static umode_t en7571_hwmon_is_visible(const void *data,
				       enum hwmon_sensor_types type, u32 attr,
				       int channel)
{
	const struct en7571 *priv = data;
	bool tx = type == hwmon_curr ||
		  (type == hwmon_power && channel == EN7571_POWER_TX);

	return tx && priv->mode != EN7571_MODE_FULL ? 0 : 0444;
}

static int en7571_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct en7571 *priv = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&priv->lock);

	switch (type) {
	case hwmon_temp:
		ret = en7571_hwmon_temp_read(priv, val);
		break;
	case hwmon_in:
		ret = en7571_vcc_read(priv, val);
		break;
	case hwmon_curr:
		ret = en7571_bias_read(priv, val);
		break;
	case hwmon_power:
		if (channel == EN7571_POWER_TX)
			ret = en7571_tx_power_read(priv, val);
		else
			ret = en7571_rx_power_read(priv, val);
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

	mutex_unlock(&priv->lock);

	return ret;
}

static int en7571_hwmon_read_string(struct device *dev,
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
		*str = en7571_power_labels[channel];
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_ops en7571_hwmon_ops = {
	.is_visible = en7571_hwmon_is_visible,
	.read = en7571_hwmon_read,
	.read_string = en7571_hwmon_read_string,
};

static const struct hwmon_chip_info en7571_hwmon_chip_info = {
	.ops = &en7571_hwmon_ops,
	.info = en7571_hwmon_info,
};

static int en7571_hwmon_register(struct en7571 *priv)
{
	struct device *hwmon;

	hwmon = devm_hwmon_device_register_with_info(priv->dev, "en7571", priv,
						     &en7571_hwmon_chip_info,
						     NULL);

	return PTR_ERR_OR_ZERO(hwmon);
}

#else

static int en7571_hwmon_register(struct en7571 *priv)
{
	return 0;
}

#endif

static int en7571_apd_work_start(struct en7571 *priv)
{
	int ret;

	ret = devm_delayed_work_autocancel(priv->dev, &priv->apd_work,
					   en7571_apd_work);
	if (ret)
		return ret;

	schedule_delayed_work(&priv->apd_work, priv->apd_period_s * HZ);

	return 0;
}

static int en7571_kt_work_start(struct en7571 *priv)
{
	int ret;

	ret = devm_delayed_work_autocancel(priv->dev, &priv->kt_work,
					   en7571_kt_work);
	if (ret)
		return ret;

	schedule_delayed_work(&priv->kt_work, EN7571_KT_PERIOD_S * HZ);

	return 0;
}

static int en7571_services_start(struct en7571 *priv)
{
	int ret;

	if (priv->mode == EN7571_MODE_LOS_ONLY)
		return 0;

	ret = en7571_apd_work_start(priv);
	if (ret)
		return ret;

	if (priv->mode == EN7571_MODE_FULL) {
		ret = en7571_kt_work_start(priv);
		if (ret)
			return ret;
	}

	ret = en7571_hwmon_register(priv);
	if (ret)
		dev_warn(priv->dev, "the diagnostics are not readable: %d\n",
			 ret);

	return 0;
}

static int en7571_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct en7571 *priv;
	u8 delay = 0;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	priv->map = devm_regmap_init_i2c(client, &en7571_regmap);
	if (IS_ERR(priv->map))
		return dev_err_probe(dev, PTR_ERR(priv->map),
				     "cannot reach the chip\n");

	ret = en7571_detect(priv);
	if (ret)
		return dev_err_probe(dev, ret, "no EN7571\n");

	ret = en7571_cal_get(priv);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		memset(priv->cal, U8_MAX, sizeof(priv->cal));

	priv->mode = en7571_mode_get(priv, &delay);
	en7571_cal_apply(priv);

	mutex_lock(&priv->lock);
	ret = en7571_chip_init(priv, delay);
	mutex_unlock(&priv->lock);
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the chip\n");

	ret = en7571_services_start(priv);
	if (ret)
		return ret;

	i2c_set_clientdata(client, priv);

	return 0;
}

static const struct of_device_id en7571_of_match[] = {
	{ .compatible = "econet,en7571" },
	{ }
};
MODULE_DEVICE_TABLE(of, en7571_of_match);

static struct i2c_driver en7571_driver = {
	.probe = en7571_probe,
	.driver = {
		.name = "en7571",
		.of_match_table = en7571_of_match,
	},
};
module_i2c_driver(en7571_driver);

MODULE_AUTHOR("John Crispin <john@phrozen.org>");
MODULE_DESCRIPTION("EcoNet EN7571 laser driver");
MODULE_LICENSE("GPL");
