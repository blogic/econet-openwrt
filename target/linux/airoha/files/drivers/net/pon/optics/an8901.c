// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/math.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/regmap.h>
#include <linux/sfp.h>
#include <linux/slab.h>

/**
 * DOC: Airoha AN8901
 *
 * The Airoha AN8901 laser driver and burst mode controller, the active part
 * of the optical module on an XGS-PON board. It answers on the two addresses
 * an SFF-8472 module uses: 0x50 for the serial identifier and 0x51 for the
 * diagnostics. It carries an on-chip microcontroller whose program and data
 * memory this driver loads before releasing it.
 * The module's own calibration lives in board flash rather than in the
 * module, so the driver writes it back into the module's tables at probe.
 * The serial identifier page identifies nothing beyond the vendor and part
 * names, so it is not an SFF-8472 identifier and the module cannot be driven
 * as an SFP. The lower diagnostics page is laid out as SFF-8472 says: the
 * thresholds at bytes 0 to 39; the live readings the microcontroller keeps
 * calibrated at bytes 96 to 105; the alarm and warning flags at bytes 112,
 * 113, 116 and 117. The driver exposes this page through hwmon.
 */

/* The register file is paged: 0x7f selects the page. Registers 0x80 and up
 * belong to it; everything below 0x80 is common. Pages 0x00 and 0x01
 * are the user EEPROM tables, 0x02 and 0x03 the control settings the
 * microcontroller runs from; 0x80 and up are the chip's.
 */
#define AN8901_REG_PAGE			0x7f
#define AN8901_PAGE_EEPROM0		0x00
#define AN8901_PAGE_EEPROM1		0x01
#define AN8901_PAGE_CTRL0		0x02
#define AN8901_PAGE_CTRL1		0x03
#define AN8901_PAGE_APD			0x80
#define AN8901_PAGE_RSSI		0x81
#define AN8901_PAGE_SYSTEM		0x85
#define AN8901_PAGE_CHIP		0x88
#define AN8901_PAGE_MD32		0xa0
#define AN8901_PAGE_UNKNOWN		0xff

/* Page AN8901_PAGE_CHIP. */
#define AN8901_REG_CHIP_RESET		0x80
#define   AN8901_CHIP_RESET		GENMASK(31, 30)
#define AN8901_REG_CHIP_ID		0x82
#define   AN8901_CHIP_ID_EXPECTED	0x72

/* Page AN8901_PAGE_APD, the analog control page, which also holds the
 * avalanche photodiode bias DAC.
 */
#define AN8901_REG_APD_DAC_CODE		0xe4
#define   AN8901_APD_DAC_EN		BIT(8)

/* Page AN8901_PAGE_RSSI, the received signal strength and its protection. */
#define AN8901_REG_RSSI_PWD		0x8c
#define   AN8901_RSSI_OCP_EN		BIT(3)

/* Page AN8901_PAGE_SYSTEM, the ring oscillator the microcontroller runs on. */
#define AN8901_REG_SYSTEM_CTRL_1	0xa0
#define   AN8901_SYSTEM_ROSC_EN		BIT(26)
#define AN8901_REG_SYSTEM_CTRL_2	0xa4
#define   AN8901_SYSTEM_ROSC_TRIM	GENMASK(4, 0)
#define   AN8901_SYSTEM_ROSC_TRIM_DEFAULT 19

/* Page AN8901_PAGE_MD32, the microcontroller. Program and data memory are
 * written through a data port with an address that steps on by itself, so
 * the whole image goes out without a register write per word.
 */
#define AN8901_REG_MD32_PM_CFG		0x80
#define AN8901_REG_MD32_PM_ADDR		0x84
#define AN8901_REG_MD32_PM_DATA		0x88
#define AN8901_REG_MD32_DM_CFG		0x8c
#define AN8901_REG_MD32_DM_ADDR		0x90
#define AN8901_REG_MD32_DM_DATA		0x94
#define AN8901_REG_MD32_EN_CFG		0x98
#define   AN8901_MD32_AUTO_INC		BIT(0)
#define   AN8901_MD32_EN		BIT(0)

/* How much of an image goes out in one transfer. The data port takes one
 * word at a time and refuses anything longer, so this is not a tunable.
 */
#define AN8901_LOAD_BLOCK		4

#define AN8901_PM_SIZE			(18 << 10)
#define AN8901_DM_SIZE			(2 << 10)

/* The calibration blob, as manufacturing writes it to flash. Each region is
 * copied into the module table named beside it. The reserved region at 640
 * is not written anywhere.
 */
#define AN8901_CAL_SIZE			1024
#define AN8901_CAL_A0			0
#define AN8901_CAL_A0_LEN		256
#define AN8901_CAL_A2			256
#define AN8901_CAL_EEPROM0		384
#define AN8901_CAL_EEPROM1		512
#define AN8901_CAL_CTRL0		768
#define AN8901_CAL_CTRL1		896
#define AN8901_CAL_PAGE_LEN		128

/* Whether manufacturing calibrated this module, inside the CTRL0 region. */
#define AN8901_REG_CAL_DONE		0xd7
#define AN8901_CAL_DONE_OFF		\
	(AN8901_CAL_CTRL0 + AN8901_REG_CAL_DONE - 0x80)
#define AN8901_CAL_DONE_CALIBRATED	1

#define AN8901_REG_EXT_CAL		0x34
#define AN8901_REG_CTRL0_EQC_AMP	0xcc
#define   AN8901_LA_DRV_ISS_MAIN	GENMASK(21, 16)
#define   AN8901_LA_DRV_ISS_EMPH	GENMASK(28, 24)
#define   AN8901_LA_DRV_ISS_MAIN_2DB	42
#define   AN8901_LA_DRV_ISS_EMPH_2DB	8
#define AN8901_REG_CTRL0_APD_VOLT	0xec
#define AN8901_REG_CTRL1_PRODUCT_NUM	0xe8
#define   AN8901_TEST_CHIP_PRODUCT_NUM	0x7573

/* The upper half of a page, where the module's tables live. */
#define AN8901_PAGE_UPPER		0x80

/* Each quantity has four thresholds in a row: high alarm; low alarm; high
 * warning; low warning. Its flag bit sits at the same position in the
 * alarm register and in the warning register four bytes above it.
 */
#define AN8901_THRESHOLD_CRIT		0
#define AN8901_THRESHOLD_LCRIT		2
#define AN8901_THRESHOLD_MAX		4
#define AN8901_THRESHOLD_MIN		6
#define AN8901_WARN_FROM_ALARM		(SFP_WARN0 - SFP_ALARM0)

/**
 * struct an8901 - the state of one AN8901
 * @dev: the I2C client's device
 * @a2: the regmap of the diagnostics address, 0x51
 * @a0: the regmap of the serial identifier address, 0x50
 * @a0_client: the ancillary I2C client of the serial identifier address
 * @page: the page last written to AN8901_REG_PAGE, or AN8901_PAGE_UNKNOWN
 *	  when the state of the page register is not known
 */
struct an8901 {
	struct device *dev;
	struct regmap *a2;
	struct regmap *a0;
	struct i2c_client *a0_client;
	u8 page;
};

/**
 * struct an8901_park_step - one enable bit that an8901_park() clears
 * @page: the page of the register
 * @reg: the first byte address of the 32-bit register
 * @mask: the enable bit
 */
struct an8901_park_step {
	u8 page;
	u8 reg;
	u32 mask;
};

static const struct an8901_park_step an8901_park_steps[] = {
	{ AN8901_PAGE_MD32, AN8901_REG_MD32_EN_CFG, AN8901_MD32_EN },
	{ AN8901_PAGE_RSSI, AN8901_REG_RSSI_PWD, AN8901_RSSI_OCP_EN },
	{ AN8901_PAGE_APD, AN8901_REG_APD_DAC_CODE, AN8901_APD_DAC_EN },
};

static const struct regmap_range an8901_noinc_ranges[] = {
	regmap_reg_range(AN8901_REG_MD32_PM_DATA, AN8901_REG_MD32_PM_DATA),
	regmap_reg_range(AN8901_REG_MD32_DM_DATA, AN8901_REG_MD32_DM_DATA),
};

static const struct regmap_access_table an8901_noinc_table = {
	.yes_ranges = an8901_noinc_ranges,
	.n_yes_ranges = ARRAY_SIZE(an8901_noinc_ranges),
};

static const struct regmap_config an8901_regmap_a2 = {
	.name = "a2",
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
	.wr_noinc_table = &an8901_noinc_table,
	.rd_noinc_table = &an8901_noinc_table,
	.precious_table = &an8901_noinc_table,
};

static const struct regmap_config an8901_regmap_a0 = {
	.name = "a0",
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static const u8 an8901_default_thresholds[] = {
	0x64, 0x00, 0xce, 0x00, 0x5f, 0x00, 0xd3, 0x00,
	0x90, 0x88, 0x71, 0x48, 0x8e, 0x94, 0x73, 0x3c,
	0xa6, 0x05, 0x01, 0xf4, 0x9c, 0x40, 0x02, 0xee,
	0xff, 0xff, 0x31, 0x2e, 0xff, 0xff, 0x3d, 0xb8,
	0x31, 0x24, 0x00, 0x01, 0x27, 0x10, 0x00, 0x03,
};

static const u8 an8901_default_ext_cal[] = {
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
};

static const u8 an8901_default_apd_volt[] = {
	0x9d, 0x00, 0x04, 0x01, 0x6c, 0x01, 0xd4, 0x01,
};

#if IS_ENABLED(CONFIG_HWMON)

/**
 * enum an8901_sensor - the quantities of the diagnostics page
 * @AN8901_SENSOR_TEMP: the module temperature
 * @AN8901_SENSOR_VCC: the supply voltage
 * @AN8901_SENSOR_BIAS: the laser bias current
 * @AN8901_SENSOR_TX_POWER: the transmitted optical power
 * @AN8901_SENSOR_RX_POWER: the received optical power
 */
enum an8901_sensor {
	AN8901_SENSOR_TEMP,
	AN8901_SENSOR_VCC,
	AN8901_SENSOR_BIAS,
	AN8901_SENSOR_TX_POWER,
	AN8901_SENSOR_RX_POWER,
};

/**
 * enum an8901_reading - what a hwmon attribute reads of a quantity
 * @AN8901_READING_INPUT: the live value
 * @AN8901_READING_CRIT: the high alarm threshold
 * @AN8901_READING_LCRIT: the low alarm threshold
 * @AN8901_READING_MAX: the high warning threshold
 * @AN8901_READING_MIN: the low warning threshold
 * @AN8901_READING_CRIT_ALARM: the high alarm flag
 * @AN8901_READING_LCRIT_ALARM: the low alarm flag
 * @AN8901_READING_MAX_ALARM: the high warning flag
 * @AN8901_READING_MIN_ALARM: the low warning flag
 * @AN8901_READING_NONE: an attribute the driver does not serve
 */
enum an8901_reading {
	AN8901_READING_INPUT,
	AN8901_READING_CRIT,
	AN8901_READING_LCRIT,
	AN8901_READING_MAX,
	AN8901_READING_MIN,
	AN8901_READING_CRIT_ALARM,
	AN8901_READING_LCRIT_ALARM,
	AN8901_READING_MAX_ALARM,
	AN8901_READING_MIN_ALARM,
	AN8901_READING_NONE,
};

/**
 * struct an8901_sensor_desc - where a quantity lives on the diagnostics page
 * @label: the hwmon label
 * @input: the address of the live value
 * @thresholds: the address of the high alarm threshold, the first of four
 * @alarms: the address of the alarm flags
 * @high: the flag bit of the high alarm and of the high warning
 * @low: the flag bit of the low alarm and of the low warning
 */
struct an8901_sensor_desc {
	const char *label;
	u8 input;
	u8 thresholds;
	u8 alarms;
	u8 high;
	u8 low;
};

static const struct an8901_sensor_desc an8901_sensors[] = {
	[AN8901_SENSOR_TEMP] = {
		.label = "temperature",
		.input = SFP_TEMP,
		.thresholds = offsetof(struct sfp_diag, temp_high_alarm),
		.alarms = SFP_ALARM0,
		.high = SFP_ALARM0_TEMP_HIGH,
		.low = SFP_ALARM0_TEMP_LOW,
	},
	[AN8901_SENSOR_VCC] = {
		.label = "VCC",
		.input = SFP_VCC,
		.thresholds = offsetof(struct sfp_diag, volt_high_alarm),
		.alarms = SFP_ALARM0,
		.high = SFP_ALARM0_VCC_HIGH,
		.low = SFP_ALARM0_VCC_LOW,
	},
	[AN8901_SENSOR_BIAS] = {
		.label = "bias",
		.input = SFP_TX_BIAS,
		.thresholds = offsetof(struct sfp_diag, bias_high_alarm),
		.alarms = SFP_ALARM0,
		.high = SFP_ALARM0_TX_BIAS_HIGH,
		.low = SFP_ALARM0_TX_BIAS_LOW,
	},
	[AN8901_SENSOR_TX_POWER] = {
		.label = "TX_power",
		.input = SFP_TX_POWER,
		.thresholds = offsetof(struct sfp_diag, txpwr_high_alarm),
		.alarms = SFP_ALARM0,
		.high = SFP_ALARM0_TXPWR_HIGH,
		.low = SFP_ALARM0_TXPWR_LOW,
	},
	[AN8901_SENSOR_RX_POWER] = {
		.label = "RX_power",
		.input = SFP_RX_POWER,
		.thresholds = offsetof(struct sfp_diag, rxpwr_high_alarm),
		.alarms = SFP_ALARM1,
		.high = SFP_ALARM1_RXPWR_HIGH,
		.low = SFP_ALARM1_RXPWR_LOW,
	},
};

#define AN8901_HWMON_TEMP						\
	(HWMON_T_INPUT | HWMON_T_CRIT | HWMON_T_LCRIT | HWMON_T_MAX |	\
	 HWMON_T_MIN | HWMON_T_CRIT_ALARM | HWMON_T_LCRIT_ALARM |	\
	 HWMON_T_MAX_ALARM | HWMON_T_MIN_ALARM | HWMON_T_LABEL)
#define AN8901_HWMON_IN							\
	(HWMON_I_INPUT | HWMON_I_CRIT | HWMON_I_LCRIT | HWMON_I_MAX |	\
	 HWMON_I_MIN | HWMON_I_CRIT_ALARM | HWMON_I_LCRIT_ALARM |	\
	 HWMON_I_MAX_ALARM | HWMON_I_MIN_ALARM | HWMON_I_LABEL)
#define AN8901_HWMON_CURR						\
	(HWMON_C_INPUT | HWMON_C_CRIT | HWMON_C_LCRIT | HWMON_C_MAX |	\
	 HWMON_C_MIN | HWMON_C_CRIT_ALARM | HWMON_C_LCRIT_ALARM |	\
	 HWMON_C_MAX_ALARM | HWMON_C_MIN_ALARM | HWMON_C_LABEL)
#define AN8901_HWMON_POWER						\
	(HWMON_P_INPUT | HWMON_P_CRIT | HWMON_P_LCRIT | HWMON_P_MAX |	\
	 HWMON_P_MIN | HWMON_P_CRIT_ALARM | HWMON_P_LCRIT_ALARM |	\
	 HWMON_P_MAX_ALARM | HWMON_P_MIN_ALARM | HWMON_P_LABEL)

static const struct hwmon_channel_info * const an8901_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, AN8901_HWMON_TEMP),
	HWMON_CHANNEL_INFO(in, AN8901_HWMON_IN),
	HWMON_CHANNEL_INFO(curr, AN8901_HWMON_CURR),
	HWMON_CHANNEL_INFO(power, AN8901_HWMON_POWER, AN8901_HWMON_POWER),
	NULL
};

/**
 * struct an8901_attr_reading - the reading one hwmon attribute serves
 * @type: the hwmon sensor type, enum hwmon_sensor_types
 * @attr: the attribute of that type
 * @reading: the reading, enum an8901_reading
 */
struct an8901_attr_reading {
	u8 type;
	u8 attr;
	u8 reading;
};

static const struct an8901_attr_reading an8901_attr_readings[] = {
	{ hwmon_temp, hwmon_temp_input, AN8901_READING_INPUT },
	{ hwmon_temp, hwmon_temp_crit, AN8901_READING_CRIT },
	{ hwmon_temp, hwmon_temp_lcrit, AN8901_READING_LCRIT },
	{ hwmon_temp, hwmon_temp_max, AN8901_READING_MAX },
	{ hwmon_temp, hwmon_temp_min, AN8901_READING_MIN },
	{ hwmon_temp, hwmon_temp_crit_alarm, AN8901_READING_CRIT_ALARM },
	{ hwmon_temp, hwmon_temp_lcrit_alarm, AN8901_READING_LCRIT_ALARM },
	{ hwmon_temp, hwmon_temp_max_alarm, AN8901_READING_MAX_ALARM },
	{ hwmon_temp, hwmon_temp_min_alarm, AN8901_READING_MIN_ALARM },
	{ hwmon_in, hwmon_in_input, AN8901_READING_INPUT },
	{ hwmon_in, hwmon_in_crit, AN8901_READING_CRIT },
	{ hwmon_in, hwmon_in_lcrit, AN8901_READING_LCRIT },
	{ hwmon_in, hwmon_in_max, AN8901_READING_MAX },
	{ hwmon_in, hwmon_in_min, AN8901_READING_MIN },
	{ hwmon_in, hwmon_in_crit_alarm, AN8901_READING_CRIT_ALARM },
	{ hwmon_in, hwmon_in_lcrit_alarm, AN8901_READING_LCRIT_ALARM },
	{ hwmon_in, hwmon_in_max_alarm, AN8901_READING_MAX_ALARM },
	{ hwmon_in, hwmon_in_min_alarm, AN8901_READING_MIN_ALARM },
	{ hwmon_curr, hwmon_curr_input, AN8901_READING_INPUT },
	{ hwmon_curr, hwmon_curr_crit, AN8901_READING_CRIT },
	{ hwmon_curr, hwmon_curr_lcrit, AN8901_READING_LCRIT },
	{ hwmon_curr, hwmon_curr_max, AN8901_READING_MAX },
	{ hwmon_curr, hwmon_curr_min, AN8901_READING_MIN },
	{ hwmon_curr, hwmon_curr_crit_alarm, AN8901_READING_CRIT_ALARM },
	{ hwmon_curr, hwmon_curr_lcrit_alarm, AN8901_READING_LCRIT_ALARM },
	{ hwmon_curr, hwmon_curr_max_alarm, AN8901_READING_MAX_ALARM },
	{ hwmon_curr, hwmon_curr_min_alarm, AN8901_READING_MIN_ALARM },
	{ hwmon_power, hwmon_power_input, AN8901_READING_INPUT },
	{ hwmon_power, hwmon_power_crit, AN8901_READING_CRIT },
	{ hwmon_power, hwmon_power_lcrit, AN8901_READING_LCRIT },
	{ hwmon_power, hwmon_power_max, AN8901_READING_MAX },
	{ hwmon_power, hwmon_power_min, AN8901_READING_MIN },
	{ hwmon_power, hwmon_power_crit_alarm, AN8901_READING_CRIT_ALARM },
	{ hwmon_power, hwmon_power_lcrit_alarm, AN8901_READING_LCRIT_ALARM },
	{ hwmon_power, hwmon_power_max_alarm, AN8901_READING_MAX_ALARM },
	{ hwmon_power, hwmon_power_min_alarm, AN8901_READING_MIN_ALARM },
};

#endif /* CONFIG_HWMON */

/**
 * an8901_page() - select a register page
 * @priv: the AN8901
 * @page: the page to select
 *
 * The page register reads back the selected page, but the page last written
 * is tracked here so that a select of the page already selected writes
 * nothing. A failed write leaves the tracked page AN8901_PAGE_UNKNOWN, so
 * the next call writes the page register again.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the I2C write.
 */
static int an8901_page(struct an8901 *priv, u8 page)
{
	int ret;

	if (priv->page == page)
		return 0;

	ret = regmap_write(priv->a2, AN8901_REG_PAGE, page);
	if (ret) {
		priv->page = AN8901_PAGE_UNKNOWN;
		dev_err_ratelimited(priv->dev, "page %02x select: %pe\n", page,
				    ERR_PTR(ret));
		return ret;
	}

	priv->page = page;
	return 0;
}

/**
 * an8901_read32() - read a 32-bit register of the selected page
 * @priv: the AN8901
 * @reg: the first byte address of the register
 * @val: set to the register value
 *
 * Registers wider than a byte are little endian on the wire.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the I2C read.
 */
static int an8901_read32(struct an8901 *priv, u8 reg, u32 *val)
{
	__le32 raw;
	int ret;

	ret = regmap_bulk_read(priv->a2, reg, &raw, sizeof(raw));
	if (ret) {
		dev_err_ratelimited(priv->dev, "read p%02x r%02x: %pe\n",
				    priv->page, reg, ERR_PTR(ret));
		return ret;
	}

	*val = le32_to_cpu(raw);
	return 0;
}

/**
 * an8901_write32() - write a 32-bit register of the selected page
 * @priv: the AN8901
 * @reg: the first byte address of the register
 * @val: the value, sent little endian
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the I2C write.
 */
static int an8901_write32(struct an8901 *priv, u8 reg, u32 val)
{
	__le32 raw = cpu_to_le32(val);
	int ret;

	ret = regmap_bulk_write(priv->a2, reg, &raw, sizeof(raw));
	if (ret) {
		dev_err_ratelimited(priv->dev, "write p%02x r%02x: %pe\n",
				    priv->page, reg, ERR_PTR(ret));
		return ret;
	}

	return 0;
}

/**
 * an8901_rmw32() - change the masked bits of a 32-bit register
 * @priv: the AN8901
 * @reg: the first byte address of the register in the selected page
 * @mask: the bits to change
 * @val: the new value of the bits in @mask
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the I2C read or write.
 */
static int an8901_rmw32(struct an8901 *priv, u8 reg, u32 mask, u32 val)
{
	u32 tmp;
	int ret;

	ret = an8901_read32(priv, reg, &tmp);
	if (ret)
		return ret;

	tmp = (tmp & ~mask) | (val & mask);

	return an8901_write32(priv, reg, tmp);
}

/**
 * an8901_write_block() - write a buffer one word per transfer
 * @map: the regmap of the address to write
 * @reg: the first register
 * @buf: the data
 * @len: the length of @buf, a multiple of AN8901_LOAD_BLOCK
 * @noinc: write every word to @reg, a data port, rather than to
 *	   consecutive registers
 *
 * The device takes one word per transfer and refuses anything longer, so
 * every block written to it goes out a word at a time.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the first I2C write that failed.
 */
static int an8901_write_block(struct regmap *map, u8 reg, const u8 *buf,
			      size_t len, bool noinc)
{
	size_t off;
	int ret;

	for (off = 0; off < len; off += AN8901_LOAD_BLOCK) {
		if (noinc)
			ret = regmap_noinc_write(map, reg, buf + off,
						 AN8901_LOAD_BLOCK);
		else
			ret = regmap_bulk_write(map, reg + off, buf + off,
						AN8901_LOAD_BLOCK);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * an8901_detect() - check the chip identifier
 * @priv: the AN8901
 *
 * Context: Process context, sleeps.
 * Return: 0, -ENODEV when the chip identifier is not
 * AN8901_CHIP_ID_EXPECTED, or the errno of the I2C access.
 */
static int an8901_detect(struct an8901 *priv)
{
	unsigned int id;
	int ret;

	ret = an8901_page(priv, AN8901_PAGE_CHIP);
	if (ret)
		return ret;

	ret = regmap_read(priv->a2, AN8901_REG_CHIP_ID, &id);
	if (ret)
		return ret;

	if (id != AN8901_CHIP_ID_EXPECTED)
		return dev_err_probe(priv->dev, -ENODEV,
				     "unknown chip id 0x%02x\n", id);

	return 0;
}

/**
 * an8901_park() - stop the microcontroller and the analog front end
 * @priv: the AN8901
 *
 * Stop the microcontroller and park the analog front end: the avalanche
 * photodiode bias and the over current protection both go down. Every step
 * of an8901_park_steps runs, also after a step that failed.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the first I2C access that failed.
 */
static int an8901_park(struct an8901 *priv)
{
	const struct an8901_park_step *step;
	unsigned int i;
	int ret = 0;
	int err;

	for (i = 0; i < ARRAY_SIZE(an8901_park_steps); i++) {
		step = &an8901_park_steps[i];

		err = an8901_page(priv, step->page);
		if (!err)
			err = an8901_rmw32(priv, step->reg, step->mask, 0);
		if (!ret)
			ret = err;
	}

	return ret;
}

/**
 * an8901_park_action() - park the AN8901 when the driver unbinds
 * @data: the AN8901
 *
 * The devm action that calls an8901_park().
 *
 * Context: Process context, sleeps.
 */
static void an8901_park_action(void *data)
{
	an8901_park(data);
}

/**
 * an8901_reset() - reset the chip ready for a firmware load
 * @priv: the AN8901
 *
 * Park the front end, take the chip through its reset and start the ring
 * oscillator the microcontroller runs on.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the first I2C access that failed.
 */
static int an8901_reset(struct an8901 *priv)
{
	int ret;

	ret = an8901_park(priv);
	if (ret)
		return ret;

	msleep(100);

	ret = an8901_page(priv, AN8901_PAGE_CHIP);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_CHIP_RESET,
				   AN8901_CHIP_RESET, 0);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_CHIP_RESET,
				   AN8901_CHIP_RESET,
				   FIELD_PREP(AN8901_CHIP_RESET, 3));
	if (ret)
		return ret;

	ret = an8901_page(priv, AN8901_PAGE_SYSTEM);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_SYSTEM_CTRL_1,
				   AN8901_SYSTEM_ROSC_EN,
				   AN8901_SYSTEM_ROSC_EN);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_SYSTEM_CTRL_2,
				   AN8901_SYSTEM_ROSC_TRIM,
				   FIELD_PREP(AN8901_SYSTEM_ROSC_TRIM,
					      AN8901_SYSTEM_ROSC_TRIM_DEFAULT));

	return ret;
}

/**
 * an8901_load_memory() - load one of the microcontroller's memories
 * @priv: the AN8901, with AN8901_PAGE_MD32 selected
 * @what: the memory's name for the log
 * @cfg_reg: the memory's configuration register
 * @addr_reg: the memory's address register
 * @data_reg: the memory's data port
 * @max: the size of the memory
 * @fw: the image
 *
 * The address register is set once and the data port steps on by itself,
 * so the image goes out through the data port without an address write per
 * word. The whole memory is written, the image zero padded, as the vendor
 * does: anything past the image is cleared rather than left as it was. A
 * working module reads back an address register of exactly that size.
 *
 * Context: Process context, sleeps.
 * Return: 0, -EINVAL when the image is larger than @max or not a whole
 * number of words, -ENOMEM, or the errno of the I2C access.
 */
static int an8901_load_memory(struct an8901 *priv, const char *what,
			      u8 cfg_reg, u8 addr_reg, u8 data_reg,
			      size_t max, const struct firmware *fw)
{
	u8 *image;
	int ret;

	if (fw->size > max || fw->size % 4)
		return dev_err_probe(priv->dev, -EINVAL,
				     "%s image is %zu bytes\n", what, fw->size);

	ret = an8901_rmw32(priv, cfg_reg, AN8901_MD32_AUTO_INC,
			   AN8901_MD32_AUTO_INC);
	if (!ret)
		ret = an8901_write32(priv, addr_reg, 0);
	if (ret)
		return ret;

	image = kzalloc(max, GFP_KERNEL);
	if (!image)
		return -ENOMEM;

	memcpy(image, fw->data, fw->size);
	ret = an8901_write_block(priv->a2, data_reg, image, max, true);
	kfree(image);
	if (ret)
		return dev_err_probe(priv->dev, ret, "%s load failed\n", what);

	return an8901_rmw32(priv, cfg_reg, AN8901_MD32_AUTO_INC, 0);
}

/**
 * an8901_load_firmware() - load the microcontroller's program and data
 * @priv: the AN8901
 *
 * Loads airoha/an8901-pm.bin into the program memory and
 * airoha/an8901-dm.bin into the data memory.
 *
 * Context: Process context, sleeps.
 * Return: 0, the errno of request_firmware(), or the errno of
 * an8901_load_memory().
 */
static int an8901_load_firmware(struct an8901 *priv)
{
	const struct firmware *pm, *dm;
	int ret;

	ret = request_firmware(&pm, "airoha/an8901-pm.bin", priv->dev);
	if (ret)
		return dev_err_probe(priv->dev, ret, "no program image\n");

	ret = request_firmware(&dm, "airoha/an8901-dm.bin", priv->dev);
	if (ret) {
		release_firmware(pm);
		return dev_err_probe(priv->dev, ret, "no data image\n");
	}

	ret = an8901_page(priv, AN8901_PAGE_MD32);
	if (!ret)
		ret = an8901_load_memory(priv, "program",
					 AN8901_REG_MD32_PM_CFG,
					 AN8901_REG_MD32_PM_ADDR,
					 AN8901_REG_MD32_PM_DATA,
					 AN8901_PM_SIZE, pm);
	if (!ret)
		ret = an8901_load_memory(priv, "data", AN8901_REG_MD32_DM_CFG,
					 AN8901_REG_MD32_DM_ADDR,
					 AN8901_REG_MD32_DM_DATA,
					 AN8901_DM_SIZE, dm);

	release_firmware(dm);
	release_firmware(pm);

	return ret;
}

/**
 * an8901_restore_page() - write one calibration region into a module page
 * @priv: the AN8901
 * @page: the page to write
 * @cal: the calibration blob
 * @off: the offset of the region in @cal
 *
 * Write one calibration region into the upper half of a module page.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the I2C write.
 */
static int an8901_restore_page(struct an8901 *priv, u8 page, const u8 *cal,
			       unsigned int off)
{
	int ret;

	ret = an8901_page(priv, page);
	if (ret)
		return ret;

	ret = an8901_write_block(priv->a2, AN8901_PAGE_UPPER, cal + off,
				 AN8901_CAL_PAGE_LEN, false);
	if (ret)
		return dev_err_probe(priv->dev, ret, "page %02x restore\n",
				     page);

	return 0;
}

/**
 * an8901_write_defaults() - set up an uncalibrated module
 * @priv: the AN8901
 *
 * Writes what the vendor driver writes for a module without calibration,
 * the vendor identifier excepted: the alarm and warning thresholds; the
 * external calibration constants; a receiver output emphasis of 2 dB; the
 * avalanche photodiode voltage table; the test chip product number. The
 * vendor's an8901_init() also writes "AIROHA" and "AN8900" at bytes 20 and
 * 40 of the A0 page first (Write_Vend_data()); this driver leaves A0 alone.
 *
 * The thresholds are the vendor's bytes, the TX power words excepted. The
 * low alarm, 1259.0 uW (+1.00 dBm), and the low warning, 1580.0 uW (+1.99
 * dBm), are the vendor's two values exchanged, so that on a falling power
 * the warning comes before the alarm. The high alarm and the high warning
 * are 6553.5 uW (+8.16 dBm), the largest value the 16 bit word holds. The
 * +9 dBm maximum mean launch power of ITU-T G.9807.1 Table B.9.4 does not
 * fit in the word, so neither flag rises for a power that the table allows.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the first I2C access that failed.
 */
static int an8901_write_defaults(struct an8901 *priv)
{
	u32 emphasis = FIELD_PREP(AN8901_LA_DRV_ISS_MAIN,
				  AN8901_LA_DRV_ISS_MAIN_2DB) |
		       FIELD_PREP(AN8901_LA_DRV_ISS_EMPH,
				  AN8901_LA_DRV_ISS_EMPH_2DB);
	int ret;

	ret = an8901_write_block(priv->a2, SFP_TEMP_HIGH_ALARM,
				 an8901_default_thresholds,
				 sizeof(an8901_default_thresholds), false);
	if (!ret)
		ret = an8901_write_block(priv->a2, AN8901_REG_EXT_CAL,
					 an8901_default_ext_cal,
					 sizeof(an8901_default_ext_cal), false);
	if (!ret)
		ret = an8901_page(priv, AN8901_PAGE_CTRL0);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_CTRL0_EQC_AMP,
				   AN8901_LA_DRV_ISS_MAIN |
				   AN8901_LA_DRV_ISS_EMPH, emphasis);
	if (!ret)
		ret = an8901_write_block(priv->a2, AN8901_REG_CTRL0_APD_VOLT,
					 an8901_default_apd_volt,
					 sizeof(an8901_default_apd_volt),
					 false);
	if (!ret)
		ret = an8901_page(priv, AN8901_PAGE_CTRL1);
	if (!ret)
		ret = an8901_write32(priv, AN8901_REG_CTRL1_PRODUCT_NUM,
				     AN8901_TEST_CHIP_PRODUCT_NUM);
	if (ret)
		return dev_err_probe(priv->dev, ret, "vendor defaults\n");

	return 0;
}

/**
 * an8901_restore_calibration() - put the module's calibration back
 * @priv: the AN8901
 * @cal: the calibration blob, AN8901_CAL_SIZE bytes
 *
 * Put the module's calibration back. It is kept in board flash rather than
 * in the module, so nothing in the module holds it across a power cycle.
 * Writes the serial identifier, the lower diagnostics page and the four
 * module pages. A blob whose calibration done byte is not
 * AN8901_CAL_DONE_CALIBRATED is left out; the module gets the vendor
 * defaults of an8901_write_defaults() instead.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the first I2C access that failed.
 */
static int an8901_restore_calibration(struct an8901 *priv, const u8 *cal)
{
	int ret;

	if (cal[AN8901_CAL_DONE_OFF] != AN8901_CAL_DONE_CALIBRATED) {
		dev_warn(priv->dev,
			 "module is not calibrated (0x%02x), writing the vendor defaults\n",
			 cal[AN8901_CAL_DONE_OFF]);
		return an8901_write_defaults(priv);
	}

	ret = an8901_write_block(priv->a0, 0, cal + AN8901_CAL_A0,
				 AN8901_CAL_A0_LEN, false);
	if (ret)
		return dev_err_probe(priv->dev, ret, "identifier restore\n");

	ret = an8901_write_block(priv->a2, 0, cal + AN8901_CAL_A2,
				 AN8901_CAL_PAGE_LEN, false);
	if (ret)
		return dev_err_probe(priv->dev, ret, "diagnostics restore\n");
	priv->page = AN8901_PAGE_UNKNOWN;

	ret = an8901_restore_page(priv, AN8901_PAGE_EEPROM0, cal,
				  AN8901_CAL_EEPROM0);
	if (!ret)
		ret = an8901_restore_page(priv, AN8901_PAGE_EEPROM1, cal,
					  AN8901_CAL_EEPROM1);
	if (!ret)
		ret = an8901_restore_page(priv, AN8901_PAGE_CTRL0, cal,
					  AN8901_CAL_CTRL0);
	if (!ret)
		ret = an8901_restore_page(priv, AN8901_PAGE_CTRL1, cal,
					  AN8901_CAL_CTRL1);

	return ret;
}

/**
 * an8901_calibration_get() - read the calibration blob from board flash
 * @priv: the AN8901
 * @cal: set to the blob, which the caller frees with kfree()
 *
 * Reads the "calibration" nvmem cell.
 *
 * Context: Process context, sleeps.
 * Return: 0, -EINVAL when the cell holds fewer than AN8901_CAL_SIZE bytes,
 * or the errno of the nvmem lookup or read (-EPROBE_DEFER included).
 */
static int an8901_calibration_get(struct an8901 *priv, u8 **cal)
{
	struct nvmem_cell *cell;
	size_t len;
	void *data;

	cell = nvmem_cell_get(priv->dev, "calibration");
	if (IS_ERR(cell))
		return dev_err_probe(priv->dev, PTR_ERR(cell),
				     "no calibration nvmem cell\n");

	data = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);

	if (IS_ERR(data))
		return dev_err_probe(priv->dev, PTR_ERR(data),
				     "cannot read the calibration\n");

	if (len < AN8901_CAL_SIZE) {
		kfree(data);
		return dev_err_probe(priv->dev, -EINVAL,
				     "calibration is %zu bytes\n", len);
	}

	*cal = data;
	return 0;
}

#if IS_ENABLED(CONFIG_HWMON)

/**
 * an8901_hwmon_sensor() - map a hwmon channel to a quantity
 * @type: the hwmon sensor type
 * @channel: the channel; for power, 0 is transmit and 1 receive
 *
 * Return: the enum an8901_sensor, or -EOPNOTSUPP for another type.
 */
static int an8901_hwmon_sensor(enum hwmon_sensor_types type, int channel)
{
	switch (type) {
	case hwmon_temp:
		return AN8901_SENSOR_TEMP;
	case hwmon_in:
		return AN8901_SENSOR_VCC;
	case hwmon_curr:
		return AN8901_SENSOR_BIAS;
	case hwmon_power:
		return channel ? AN8901_SENSOR_RX_POWER :
				 AN8901_SENSOR_TX_POWER;
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * an8901_hwmon_reading() - map a hwmon attribute to a reading
 * @type: the hwmon sensor type
 * @attr: the attribute of that type
 *
 * Looks the pair up in an8901_attr_readings, which gives the four sensor
 * types the same nine readings.
 *
 * Return: the reading, or AN8901_READING_NONE for an attribute the driver
 * does not serve.
 */
static enum an8901_reading an8901_hwmon_reading(enum hwmon_sensor_types type,
						u32 attr)
{
	const struct an8901_attr_reading *entry;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(an8901_attr_readings); i++) {
		entry = &an8901_attr_readings[i];
		if (entry->type == type && entry->attr == attr)
			return entry->reading;
	}

	return AN8901_READING_NONE;
}

/**
 * an8901_hwmon_scale() - convert a raw diagnostics value to hwmon units
 * @sensor: the quantity
 * @raw: the big-endian word from the diagnostics page, in host order
 *
 * From the SFF-8472 units (1/256 degC; 100 uV; 2 uA; 0.1 uW) to the hwmon
 * units (millidegrees; millivolts; milliamperes; microwatts).
 *
 * Return: the value in hwmon units.
 */
static long an8901_hwmon_scale(enum an8901_sensor sensor, u16 raw)
{
	long val = raw;

	switch (sensor) {
	case AN8901_SENSOR_TEMP:
		val = (s16)raw;
		return DIV_ROUND_CLOSEST(val * 1000, 256);
	case AN8901_SENSOR_VCC:
		return DIV_ROUND_CLOSEST(val, 10);
	case AN8901_SENSOR_BIAS:
		return DIV_ROUND_CLOSEST(val, 500);
	case AN8901_SENSOR_TX_POWER:
	case AN8901_SENSOR_RX_POWER:
		return DIV_ROUND_CLOSEST(val, 10);
	}

	return val;
}

/**
 * an8901_ddm_read() - read the lower diagnostics page with EEPROM0 selected
 * @priv: the AN8901
 * @reg: the first register
 * @buf: set to the data
 * @len: the number of bytes to read
 *
 * The registers below 0x80 are common to all pages, so the selected page does
 * not change the data read. The read goes out after an8901_page() selects
 * AN8901_PAGE_EEPROM0, which writes nothing when that page is already
 * selected. EEPROM0 is the page the vendor driver returns to after the
 * calibration restore and selects before it reads the live values. The
 * select also leaves a known page for the accesses to the upper half.
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the page select or of the I2C read.
 */
static int an8901_ddm_read(struct an8901 *priv, u8 reg, void *buf,
			   size_t len)
{
	int ret;

	ret = an8901_page(priv, AN8901_PAGE_EEPROM0);
	if (ret)
		return ret;

	return regmap_bulk_read(priv->a2, reg, buf, len);
}

/**
 * an8901_hwmon_flag() - read one alarm or warning flag
 * @priv: the AN8901
 * @reg: the flag register on the diagnostics page
 * @bit: the flag bit
 * @val: set to 1 when the flag is up, else 0
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of an8901_ddm_read().
 */
static int an8901_hwmon_flag(struct an8901 *priv, u8 reg, u8 bit, long *val)
{
	u8 flags;
	int ret;

	ret = an8901_ddm_read(priv, reg, &flags, sizeof(flags));
	if (ret)
		return ret;

	*val = !!(flags & bit);
	return 0;
}

/**
 * an8901_hwmon_read() - the read op of the hwmon device
 * @dev: the hwmon device
 * @type: the hwmon sensor type
 * @attr: the attribute of that type
 * @channel: the channel of that type
 * @val: set to the value in hwmon units
 *
 * Reads a live value, a threshold or a flag from the lower diagnostics
 * page through an8901_ddm_read().
 *
 * Context: Process context, sleeps.
 * Return: 0, -EOPNOTSUPP for an attribute the driver does not serve, or
 * the errno of an8901_ddm_read().
 */
static int an8901_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	int sensor = an8901_hwmon_sensor(type, channel);
	struct an8901 *priv = dev_get_drvdata(dev);
	const struct an8901_sensor_desc *desc;
	unsigned int reg;
	__be16 raw;
	int ret;

	if (sensor < 0)
		return sensor;
	desc = &an8901_sensors[sensor];

	switch (an8901_hwmon_reading(type, attr)) {
	case AN8901_READING_INPUT:
		reg = desc->input;
		break;
	case AN8901_READING_CRIT:
		reg = desc->thresholds + AN8901_THRESHOLD_CRIT;
		break;
	case AN8901_READING_LCRIT:
		reg = desc->thresholds + AN8901_THRESHOLD_LCRIT;
		break;
	case AN8901_READING_MAX:
		reg = desc->thresholds + AN8901_THRESHOLD_MAX;
		break;
	case AN8901_READING_MIN:
		reg = desc->thresholds + AN8901_THRESHOLD_MIN;
		break;
	case AN8901_READING_CRIT_ALARM:
		return an8901_hwmon_flag(priv, desc->alarms, desc->high, val);
	case AN8901_READING_LCRIT_ALARM:
		return an8901_hwmon_flag(priv, desc->alarms, desc->low, val);
	case AN8901_READING_MAX_ALARM:
		return an8901_hwmon_flag(priv,
					 desc->alarms + AN8901_WARN_FROM_ALARM,
					 desc->high, val);
	case AN8901_READING_MIN_ALARM:
		return an8901_hwmon_flag(priv,
					 desc->alarms + AN8901_WARN_FROM_ALARM,
					 desc->low, val);
	default:
		return -EOPNOTSUPP;
	}

	ret = an8901_ddm_read(priv, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*val = an8901_hwmon_scale(sensor, be16_to_cpu(raw));
	return 0;
}

/**
 * an8901_hwmon_read_string() - the read_string op of the hwmon device
 * @dev: the hwmon device
 * @type: the hwmon sensor type
 * @attr: the attribute of that type, a label
 * @channel: the channel of that type
 * @str: set to the label of the quantity
 *
 * Return: 0, or -EOPNOTSUPP for a type the driver does not serve.
 */
static int an8901_hwmon_read_string(struct device *dev,
				    enum hwmon_sensor_types type, u32 attr,
				    int channel, const char **str)
{
	int sensor = an8901_hwmon_sensor(type, channel);

	if (sensor < 0)
		return sensor;

	*str = an8901_sensors[sensor].label;
	return 0;
}

static const struct hwmon_ops an8901_hwmon_ops = {
	.visible = 0444,
	.read = an8901_hwmon_read,
	.read_string = an8901_hwmon_read_string,
};

static const struct hwmon_chip_info an8901_hwmon_chip_info = {
	.ops = &an8901_hwmon_ops,
	.info = an8901_hwmon_info,
};

/**
 * an8901_hwmon_register() - expose the diagnostics through hwmon
 * @priv: the AN8901
 *
 * Context: Process context, sleeps.
 * Return: 0, or the errno of the hwmon registration.
 */
static int an8901_hwmon_register(struct an8901 *priv)
{
	struct device *hwmon;

	hwmon = devm_hwmon_device_register_with_info(priv->dev, "an8901", priv,
						     &an8901_hwmon_chip_info,
						     NULL);

	return PTR_ERR_OR_ZERO(hwmon);
}

#else /* CONFIG_HWMON */

/**
 * an8901_hwmon_register() - expose the diagnostics through hwmon
 * @priv: the AN8901
 *
 * Without hwmon there is nothing to expose.
 *
 * Return: 0.
 */
static int an8901_hwmon_register(struct an8901 *priv)
{
	return 0;
}

#endif /* CONFIG_HWMON */

/**
 * an8901_client_unregister() - the devm action that releases the serial
 *				identifier address
 * @client: the ancillary I2C client of the serial identifier address
 */
static void an8901_client_unregister(void *client)
{
	i2c_unregister_device(client);
}

/**
 * an8901_probe() - bind the AN8901
 * @client: the I2C client at the diagnostics address
 *
 * Claims the serial identifier address, which has no driver of its own:
 * the a0 entry of reg in the device tree, or one below the diagnostics
 * address when the node names only that. It then checks the chip, reads
 * the calibration from board flash, resets the chip, loads the firmware,
 * restores the calibration or writes the vendor defaults, starts the
 * microcontroller and arranges for the chip to be parked on unbind. Last,
 * it registers the hwmon device. A failed hwmon registration only warns.
 *
 * Context: Process context, sleeps.
 * Return: 0, -ENOMEM, or the errno of the step that failed (-ENODEV for an
 * unknown chip, -EPROBE_DEFER from the nvmem lookup included).
 */
static int an8901_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct an8901 *priv;
	u8 *cal;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->page = AN8901_PAGE_UNKNOWN;

	priv->a2 = devm_regmap_init_i2c(client, &an8901_regmap_a2);
	if (IS_ERR(priv->a2))
		return dev_err_probe(dev, PTR_ERR(priv->a2),
				     "cannot reach the diagnostics address\n");

	priv->a0_client = i2c_new_ancillary_device(client, "a0",
						   client->addr - 1);
	if (IS_ERR(priv->a0_client))
		return dev_err_probe(dev, PTR_ERR(priv->a0_client),
				     "cannot claim the serial identifier\n");

	ret = devm_add_action_or_reset(dev, an8901_client_unregister,
				       priv->a0_client);
	if (ret)
		return ret;

	priv->a0 = devm_regmap_init_i2c(priv->a0_client, &an8901_regmap_a0);
	if (IS_ERR(priv->a0))
		return dev_err_probe(dev, PTR_ERR(priv->a0),
				     "cannot reach the serial identifier\n");

	ret = an8901_detect(priv);
	if (ret)
		return ret;

	ret = an8901_calibration_get(priv, &cal);
	if (ret)
		return ret;

	ret = an8901_reset(priv);
	if (!ret)
		ret = an8901_load_firmware(priv);
	if (!ret)
		ret = an8901_restore_calibration(priv, cal);
	kfree(cal);
	if (ret)
		return ret;

	ret = an8901_page(priv, AN8901_PAGE_MD32);
	if (!ret)
		ret = an8901_rmw32(priv, AN8901_REG_MD32_EN_CFG,
				   AN8901_MD32_EN, AN8901_MD32_EN);
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the controller\n");

	ret = devm_add_action_or_reset(dev, an8901_park_action, priv);
	if (ret)
		return ret;

	ret = an8901_hwmon_register(priv);
	if (ret)
		dev_warn(dev, "the diagnostics are not readable: %d\n", ret);

	dev_dbg(dev, "Airoha AN8901 optical module ready\n");
	return 0;
}

static const struct of_device_id an8901_of_match[] = {
	{ .compatible = "airoha,an8901" },
	{ }
};
MODULE_DEVICE_TABLE(of, an8901_of_match);

static struct i2c_driver an8901_driver = {
	.probe = an8901_probe,
	.driver = {
		.name = "an8901",
		.of_match_table = an8901_of_match,
	},
};
module_i2c_driver(an8901_driver);

MODULE_DESCRIPTION("Airoha AN8901 optical module driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("airoha/an8901-pm.bin");
MODULE_FIRMWARE("airoha/an8901-dm.bin");
