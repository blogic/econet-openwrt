// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on phy-airoha-xpon.c of https://github.com/openwrt/openwrt/pull/27122;
 * the read of the BIP counter is from patch 930-356 by Cristian Papa
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pon/optics.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/pon.h>

#define EN751221_XPON_DRV_NAME			"en751221-xpon-phy"

#define EN751221_XPON_REG_SIZE			0x600

#define EN751221_SCU_PHY_CTRL0			0x860
#define EN751221_SCU_PHY_CTRL0_DISABLE		BIT(10)
#define EN751221_SCU_PHY_CTRL1			0x92c
#define EN751221_SCU_PHY_CTRL1_DISABLE		BIT(2)

#define EN751221_XPON_PHYSET1			0x100
#define EN751221_XPON_PHYSET1_TX_LOCK_REF	BIT(24)

#define EN751221_XPON_FW_READY			0x104
#define EN751221_XPON_FW_READY_SET		BIT(0)

#define EN751221_XPON_PHYSET3			0x108
#define EN751221_XPON_PHYSET3_PLL_RST		BIT(31)
#define EN751221_XPON_PHYSET3_COUNTER_RST	BIT(27)
#define EN751221_XPON_PHYSET3_EPON		BIT(5)
#define EN751221_XPON_PHYSET3_INIT_CLEAR	BIT(2)

#define EN751221_XPON_PHYSET5			0x110
#define EN751221_XPON_PHYSET5_BIT_DELAY_EN	BIT(23)
#define EN751221_XPON_PHYSET5_BIT_DELAY		GENMASK(21, 19)

#define EN751221_XPON_PHYSET10			0x124
#define EN751221_XPON_PHYSET10_GPON		BIT(31)

#define EN751221_XPON_PHYSTA1			0x130
#define EN751221_XPON_PHYSTA1_STATE		GENMASK(20, 18)
#define EN751221_XPON_STATE_SYNCING		2
#define EN751221_XPON_STATE_READY		6

#define EN751221_XPON_SETTING			0x138
#define EN751221_XPON_SETTING_EN757X		0x10f
#define EN751221_XPON_SETTING_TX_SD_INV		BIT(4)
#define EN751221_XPON_SETTING_TX_FAULT_INV	BIT(5)
#define EN751221_XPON_SETTING_RX_SD_INV		BIT(6)
#define EN751221_XPON_SETTING_BURST_EN_INV	BIT(7)

#define EN751221_XPON_TDCSET2			0x1f8
#define EN751221_XPON_TDCSET2_EN7521		0x2d

#define EN751221_XPON_RX_STATUS			0x21c
#define EN751221_XPON_RX_STATUS_FEC		BIT(15)
#define EN751221_XPON_RX_STATUS_SYNC		GENMASK(3, 0)
#define EN751221_XPON_RX_SYNC_LOCKED		0xa

#define EN751221_XPON_RX_COUNTER_EN		0x230
#define EN751221_XPON_RX_COUNTER_EN_ALL		GENMASK(2, 0)

#define EN751221_XPON_RX_COUNTER_CMD		0x234
#define EN751221_XPON_RX_CMD_FEC_LATCH		BIT(0)
#define EN751221_XPON_RX_CMD_FEC_CLEAR		BIT(1)
#define EN751221_XPON_RX_CMD_BIP_LATCH		BIT(2)
#define EN751221_XPON_RX_CMD_BIP_CLEAR		BIT(3)
#define EN751221_XPON_RX_CMD_CLEAR_RX2		BIT(5)

#define EN751221_XPON_RX_FEC_BYTES		0x238
#define EN751221_XPON_RX_FEC_CORRECTED		0x23c
#define EN751221_XPON_RX_FEC_UNCORRECTABLE	0x240
#define EN751221_XPON_RX_FEC_CODEWORDS		0x244
#define EN751221_XPON_RX_FEC_SECONDS		0x248

#define EN751221_XPON_RX_BIP_COUNTER		0x24c

#define EN751221_XPON_RX_COUNTER_CMD2		0x298
#define EN751221_XPON_RX_CMD2_CLEAR_RX3		BIT(4)

#define EN751221_XPON_PREAMBLE			0x400
#define EN751221_XPON_PREAMBLE_TYPE3		GENMASK(31, 24)
#define EN751221_XPON_PREAMBLE_TYPE1_BITS	GENMASK(23, 16)
#define EN751221_XPON_PREAMBLE_TYPE2_BITS	GENMASK(15, 8)
#define EN751221_XPON_PREAMBLE_GUARD_BITS	GENMASK(7, 0)

#define EN751221_XPON_DELIMITER			0x404
#define EN751221_XPON_DELIMITER_TX_PATTERN	GENMASK(31, 24)
#define EN751221_XPON_DELIMITER_BYTES		GENMASK(23, 0)
#define EN751221_XPON_TX_PATTERN_ENABLE		0xaa
#define EN751221_XPON_DELIMITER_LEN		3

#define EN751221_XPON_EXT_PREAMBLE		0x408
#define EN751221_XPON_EXT_BURST_STATE		GENMASK(18, 17)
#define EN751221_XPON_EXT_ENABLE		BIT(16)
#define EN751221_XPON_EXT_TYPE3_OPERATION	GENMASK(15, 8)
#define EN751221_XPON_EXT_TYPE3_RANGING		GENMASK(7, 0)

#define EN751221_XPON_TX_COUNTER_CTRL		0x424
#define EN751221_XPON_TX_COUNTER_CLEAR		BIT(2)

#define EN751221_XPON_BIST_PATTERN		0x4a0
#define EN751221_XPON_BIST_PATTERN_IDLE		0
#define EN751221_XPON_BIST_PATTERN_PRBS23	6
#define EN751221_XPON_BIST_TX_EN		0x4a4
#define EN751221_XPON_BIST_TX_EN_SET		BIT(0)

#define EN751221_XPON_TRANS_STATUS		0x5e0
#define EN751221_XPON_TRANS_STATUS_LOS		BIT(0)

#define EN751221_XPON_INT_ENABLE		0x5f0
#define EN751221_XPON_INT_STATUS_CLR		0x5f4
#define EN751221_XPON_INT_STATUS		0x5f8
#define EN751221_XPON_INT_TRANS_FAULT		BIT(2)
#define EN751221_XPON_INT_TRANS_SD_FAIL		BIT(4)
#define EN751221_XPON_INT_TX_FAULTS		(EN751221_XPON_INT_TRANS_FAULT | \
						 EN751221_XPON_INT_TRANS_SD_FAIL)

#define EN751221_XPON_TX_FAULT_MAX		3

#define EN751221_XPON_BIT_DELAY_MAX		7

#define EN751221_XPON_LINE_RST_US		1
#define EN751221_XPON_SETTLE_US			1000
#define EN751221_XPON_POLL_MS			20
#define EN751221_XPON_SYNC_LOSS_POLLS		3
#define EN751221_XPON_RECOVER_MS		5000
#define EN751221_XPON_COUNTERS_MS		1000

enum en751221_xpon_link {
	EN751221_XPON_LINK_UNKNOWN,
	EN751221_XPON_LINK_UP,
	EN751221_XPON_LINK_DOWN,
};

enum en751221_xpon_burst_state {
	EN751221_XPON_BURST_OFF = 0,
	EN751221_XPON_BURST_RANGING = 2,
	EN751221_XPON_BURST_OPERATION = 3,
};

struct en751221_xpon_polarity {
	const char *property;
	u32 invert;
};

struct en751221_xpon_phy {
	struct device *dev;
	void __iomem *base;
	struct regmap *scu;
	struct reset_control *rst;
	struct gpio_desc *tx_disable;
	struct gpio_desc *vcc_disable;
	struct pon_optics *optics;
	struct pon_pcs pcs;
	struct delayed_work poll;
	struct mutex lock;
	enum en751221_xpon_link link;
	unsigned int sync_misses;
	unsigned long recover_at;
	unsigned long counters_at;
	u64 bip_errors;
	struct pon_fec_stats fec;
	u32 setting;
	unsigned int tx_faults;
	bool mode_set;
	bool powered;
	bool rx_only;
	bool tx_timed;
	bool tx_on;
};

static const u8 en751221_xpon_delimiter_default[EN751221_XPON_DELIMITER_LEN] = {
	0xab, 0x59, 0x83,
};

static const struct en751221_xpon_polarity en751221_xpon_polarities[] = {
	{ "econet,tx-sd-inverted", EN751221_XPON_SETTING_TX_SD_INV },
	{ "econet,tx-fault-inverted", EN751221_XPON_SETTING_TX_FAULT_INV },
	{ "econet,rx-sd-inverted", EN751221_XPON_SETTING_RX_SD_INV },
	{ "econet,burst-enable-inverted", EN751221_XPON_SETTING_BURST_EN_INV },
};

static u32 en751221_xpon_read(struct en751221_xpon_phy *phy, u32 reg)
{
	return readl(phy->base + reg);
}

static void en751221_xpon_write(struct en751221_xpon_phy *phy, u32 reg,
				u32 val)
{
	writel(val, phy->base + reg);
}

static void en751221_xpon_rmw(struct en751221_xpon_phy *phy, u32 reg, u32 mask,
			      u32 val)
{
	u32 tmp = en751221_xpon_read(phy, reg);

	tmp = (tmp & ~mask) | (val & mask);
	en751221_xpon_write(phy, reg, tmp);
}

static u32 en751221_xpon_state_get(struct en751221_xpon_phy *phy)
{
	return FIELD_GET(EN751221_XPON_PHYSTA1_STATE,
			 en751221_xpon_read(phy, EN751221_XPON_PHYSTA1));
}

static bool en751221_xpon_los(struct en751221_xpon_phy *phy)
{
	return !!(en751221_xpon_read(phy, EN751221_XPON_TRANS_STATUS) &
		  EN751221_XPON_TRANS_STATUS_LOS);
}

static bool en751221_xpon_synced(struct en751221_xpon_phy *phy)
{
	u32 sync;

	if (en751221_xpon_los(phy))
		return false;

	if (en751221_xpon_state_get(phy) != EN751221_XPON_STATE_READY)
		return false;

	sync = FIELD_GET(EN751221_XPON_RX_STATUS_SYNC,
			 en751221_xpon_read(phy, EN751221_XPON_RX_STATUS));

	return sync == EN751221_XPON_RX_SYNC_LOCKED;
}

static bool en751221_xpon_ds_fec(struct en751221_xpon_phy *phy)
{
	return !!(en751221_xpon_read(phy, EN751221_XPON_RX_STATUS) &
		  EN751221_XPON_RX_STATUS_FEC);
}

static void en751221_xpon_tx_apply(struct en751221_xpon_phy *phy)
{
	bool on = phy->powered && phy->tx_on &&
		  phy->tx_faults < EN751221_XPON_TX_FAULT_MAX;
	int ret;

	if (on)
		en751221_xpon_write(phy, EN751221_XPON_INT_STATUS_CLR,
				    EN751221_XPON_INT_TX_FAULTS);

	gpiod_set_value_cansleep(phy->tx_disable, !on);
	if (!on || !phy->optics)
		return;

	ret = phy->optics->ops->tx_rearm(phy->optics);
	if (ret)
		dev_warn_ratelimited(phy->dev,
				     "cannot rearm the transmitter: %d\n", ret);
}

static void en751221_xpon_tx_park(struct en751221_xpon_phy *phy)
{
	gpiod_set_value_cansleep(phy->tx_disable, 1);
}

static void en751221_xpon_tx_supply_set(struct en751221_xpon_phy *phy, bool on)
{
	gpiod_set_value_cansleep(phy->vcc_disable, !on);
}

/*
 * The laser driver measures its burst timing on a PRBS23 pattern, with the
 * transmit clock locked to the reference. The transmitter is parked, so the
 * pattern does not reach the fibre. The result does not depend on the state
 * of the PHY, one measurement is enough.
 */
static int en751221_xpon_tx_timing_calibrate(struct en751221_xpon_phy *phy)
{
	struct pon_optics *optics = phy->optics;
	int ret;

	if (phy->tx_timed || phy->rx_only || !optics ||
	    !optics->ops->tx_timing_calibrate)
		return 0;

	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET1,
			  EN751221_XPON_PHYSET1_TX_LOCK_REF,
			  EN751221_XPON_PHYSET1_TX_LOCK_REF);
	en751221_xpon_write(phy, EN751221_XPON_BIST_PATTERN,
			    EN751221_XPON_BIST_PATTERN_PRBS23);
	en751221_xpon_write(phy, EN751221_XPON_BIST_TX_EN,
			    EN751221_XPON_BIST_TX_EN_SET);

	ret = optics->ops->tx_timing_calibrate(optics);

	en751221_xpon_write(phy, EN751221_XPON_BIST_TX_EN, 0);
	en751221_xpon_write(phy, EN751221_XPON_BIST_PATTERN,
			    EN751221_XPON_BIST_PATTERN_IDLE);
	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET1,
			  EN751221_XPON_PHYSET1_TX_LOCK_REF, 0);

	if (ret) {
		dev_err(phy->dev, "cannot calibrate the burst timing: %d\n",
			ret);
		return ret;
	}

	phy->tx_timed = true;

	return 0;
}

static u32 en751221_xpon_bip_take(struct en751221_xpon_phy *phy)
{
	u32 count;

	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_BIP_LATCH);
	en751221_xpon_read(phy, EN751221_XPON_RX_BIP_COUNTER);
	count = en751221_xpon_read(phy, EN751221_XPON_RX_BIP_COUNTER);
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_BIP_CLEAR);

	return count;
}

static void en751221_xpon_bip_fold(struct en751221_xpon_phy *phy)
{
	phy->bip_errors += en751221_xpon_bip_take(phy);
}

static void en751221_xpon_fec_fold(struct en751221_xpon_phy *phy)
{
	struct pon_fec_stats *fec = &phy->fec;

	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_FEC_LATCH);
	fec->corrected_bytes +=
		en751221_xpon_read(phy, EN751221_XPON_RX_FEC_BYTES);
	fec->corrected_codewords +=
		en751221_xpon_read(phy, EN751221_XPON_RX_FEC_CORRECTED);
	fec->uncorrectable_codewords +=
		en751221_xpon_read(phy, EN751221_XPON_RX_FEC_UNCORRECTABLE);
	fec->total_codewords +=
		en751221_xpon_read(phy, EN751221_XPON_RX_FEC_CODEWORDS);
	fec->seconds += en751221_xpon_read(phy, EN751221_XPON_RX_FEC_SECONDS);
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_FEC_CLEAR);
}

static void en751221_xpon_counters_fold(struct en751221_xpon_phy *phy)
{
	en751221_xpon_bip_fold(phy);
	en751221_xpon_fec_fold(phy);
}

static void en751221_xpon_rx_counters_clear(struct en751221_xpon_phy *phy)
{
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_FEC_CLEAR);
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_BIP_CLEAR);
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD,
			    EN751221_XPON_RX_CMD_CLEAR_RX2);
}

static void en751221_xpon_counters_enable(struct en751221_xpon_phy *phy)
{
	en751221_xpon_rmw(phy, EN751221_XPON_RX_COUNTER_EN,
			  EN751221_XPON_RX_COUNTER_EN_ALL,
			  EN751221_XPON_RX_COUNTER_EN_ALL);
	en751221_xpon_rx_counters_clear(phy);
}

static void en751221_xpon_counters_clear(struct en751221_xpon_phy *phy)
{
	en751221_xpon_rx_counters_clear(phy);
	en751221_xpon_rmw(phy, EN751221_XPON_TX_COUNTER_CTRL,
			  EN751221_XPON_TX_COUNTER_CLEAR,
			  EN751221_XPON_TX_COUNTER_CLEAR);
	en751221_xpon_write(phy, EN751221_XPON_RX_COUNTER_CMD2,
			    EN751221_XPON_RX_CMD2_CLEAR_RX3);
}

static void en751221_xpon_overhead_set(struct en751221_xpon_phy *phy,
				       u8 guard_bits, u8 type1_bits,
				       u8 type2_bits, u8 type3_pattern)
{
	u32 val;

	val = FIELD_PREP(EN751221_XPON_PREAMBLE_GUARD_BITS, guard_bits) |
	      FIELD_PREP(EN751221_XPON_PREAMBLE_TYPE1_BITS, type1_bits) |
	      FIELD_PREP(EN751221_XPON_PREAMBLE_TYPE2_BITS, type2_bits) |
	      FIELD_PREP(EN751221_XPON_PREAMBLE_TYPE3, type3_pattern);

	en751221_xpon_write(phy, EN751221_XPON_PREAMBLE, val);
}

static void en751221_xpon_delimiter_set(struct en751221_xpon_phy *phy,
					const u8 *delimiter)
{
	u32 val;

	val = FIELD_PREP(EN751221_XPON_DELIMITER_TX_PATTERN,
			 EN751221_XPON_TX_PATTERN_ENABLE) |
	      FIELD_PREP(EN751221_XPON_DELIMITER_BYTES,
			 get_unaligned_be24(delimiter));

	en751221_xpon_write(phy, EN751221_XPON_DELIMITER, val);
}

static void
en751221_xpon_ext_preamble_set(struct en751221_xpon_phy *phy,
			       const struct phy_pon_gpon_overhead *overhead)
{
	u32 mask, val = 0;

	mask = EN751221_XPON_EXT_TYPE3_RANGING |
	       EN751221_XPON_EXT_TYPE3_OPERATION |
	       EN751221_XPON_EXT_ENABLE;

	if (overhead->extended)
		val = FIELD_PREP(EN751221_XPON_EXT_TYPE3_RANGING,
				 overhead->type3_preranged) |
		      FIELD_PREP(EN751221_XPON_EXT_TYPE3_OPERATION,
				 overhead->type3_ranged) |
		      EN751221_XPON_EXT_ENABLE;

	en751221_xpon_rmw(phy, EN751221_XPON_EXT_PREAMBLE, mask, val);
}

static void en751221_xpon_burst_state_set(struct en751221_xpon_phy *phy,
					  enum en751221_xpon_burst_state state)
{
	u32 mask = EN751221_XPON_EXT_BURST_STATE;

	if (state == EN751221_XPON_BURST_OFF)
		mask |= EN751221_XPON_EXT_TYPE3_RANGING |
			EN751221_XPON_EXT_TYPE3_OPERATION |
			EN751221_XPON_EXT_ENABLE;

	en751221_xpon_rmw(phy, EN751221_XPON_EXT_PREAMBLE, mask,
			  FIELD_PREP(EN751221_XPON_EXT_BURST_STATE, state));
}

static int en751221_xpon_bit_delay_set(struct en751221_xpon_phy *phy,
				       u8 bits)
{
	if (bits > EN751221_XPON_BIT_DELAY_MAX)
		return -ERANGE;

	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET5,
			  EN751221_XPON_PHYSET5_BIT_DELAY |
			  EN751221_XPON_PHYSET5_BIT_DELAY_EN,
			  FIELD_PREP(EN751221_XPON_PHYSET5_BIT_DELAY, bits) |
			  EN751221_XPON_PHYSET5_BIT_DELAY_EN);

	return 0;
}

static void en751221_xpon_pll_pulse(struct en751221_xpon_phy *phy)
{
	u32 val = en751221_xpon_read(phy, EN751221_XPON_PHYSET3);

	en751221_xpon_write(phy, EN751221_XPON_PHYSET3,
			    val | EN751221_XPON_PHYSET3_PLL_RST |
			    EN751221_XPON_PHYSET3_COUNTER_RST);
	usleep_range(EN751221_XPON_SETTLE_US, 2 * EN751221_XPON_SETTLE_US);
	en751221_xpon_write(phy, EN751221_XPON_PHYSET3, val);
}

static int en751221_xpon_line_pulse(struct en751221_xpon_phy *phy)
{
	int ret;

	ret = reset_control_assert(phy->rst);
	if (ret)
		return ret;

	udelay(EN751221_XPON_LINE_RST_US);

	ret = reset_control_deassert(phy->rst);
	if (ret)
		return ret;

	usleep_range(EN751221_XPON_SETTLE_US, 2 * EN751221_XPON_SETTLE_US);

	return 0;
}

static int en751221_xpon_hw_init(struct en751221_xpon_phy *phy)
{
	int ret;

	en751221_xpon_rmw(phy, EN751221_XPON_FW_READY,
			  EN751221_XPON_FW_READY_SET, 0);
	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET3,
			  EN751221_XPON_PHYSET3_INIT_CLEAR, 0);

	ret = regmap_clear_bits(phy->scu, EN751221_SCU_PHY_CTRL1,
				EN751221_SCU_PHY_CTRL1_DISABLE);
	if (ret)
		return ret;

	ret = regmap_clear_bits(phy->scu, EN751221_SCU_PHY_CTRL0,
				EN751221_SCU_PHY_CTRL0_DISABLE);
	if (ret)
		return ret;

	en751221_xpon_counters_enable(phy);
	en751221_xpon_delimiter_set(phy, en751221_xpon_delimiter_default);
	en751221_xpon_counters_clear(phy);

	en751221_xpon_write(phy, EN751221_XPON_TDCSET2,
			    EN751221_XPON_TDCSET2_EN7521);

	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET3,
			  EN751221_XPON_PHYSET3_EPON, 0);
	en751221_xpon_rmw(phy, EN751221_XPON_PHYSET10,
			  EN751221_XPON_PHYSET10_GPON,
			  EN751221_XPON_PHYSET10_GPON);

	en751221_xpon_write(phy, EN751221_XPON_SETTING, phy->setting);

	en751221_xpon_pll_pulse(phy);

	en751221_xpon_write(phy, EN751221_XPON_INT_STATUS_CLR,
			    en751221_xpon_read(phy, EN751221_XPON_INT_STATUS));
	en751221_xpon_write(phy, EN751221_XPON_INT_ENABLE, 0);

	en751221_xpon_rmw(phy, EN751221_XPON_FW_READY,
			  EN751221_XPON_FW_READY_SET,
			  EN751221_XPON_FW_READY_SET);

	return 0;
}

static int en751221_xpon_start(struct en751221_xpon_phy *phy)
{
	int ret;

	en751221_xpon_tx_park(phy);
	en751221_xpon_tx_supply_set(phy, !phy->rx_only);

	ret = en751221_xpon_hw_init(phy);
	if (ret)
		goto err_supply_off;

	ret = en751221_xpon_tx_timing_calibrate(phy);
	if (ret)
		goto err_supply_off;

	en751221_xpon_burst_state_set(phy, EN751221_XPON_BURST_OFF);
	en751221_xpon_bit_delay_set(phy, 0);

	WRITE_ONCE(phy->link, EN751221_XPON_LINK_UNKNOWN);
	phy->sync_misses = 0;
	phy->recover_at = jiffies + msecs_to_jiffies(EN751221_XPON_RECOVER_MS);
	phy->counters_at = jiffies +
			   msecs_to_jiffies(EN751221_XPON_COUNTERS_MS);

	WRITE_ONCE(phy->powered, true);
	en751221_xpon_tx_apply(phy);

	return 0;

err_supply_off:
	en751221_xpon_tx_supply_set(phy, false);

	return ret;
}

static void en751221_xpon_stop(struct en751221_xpon_phy *phy)
{
	WRITE_ONCE(phy->powered, false);
	en751221_xpon_tx_park(phy);
	en751221_xpon_tx_supply_set(phy, false);
	en751221_xpon_rmw(phy, EN751221_XPON_FW_READY,
			  EN751221_XPON_FW_READY_SET, 0);
	en751221_xpon_write(phy, EN751221_XPON_INT_ENABLE, 0);
}

static void en751221_xpon_link_update(struct en751221_xpon_phy *phy)
{
	bool los = en751221_xpon_los(phy);
	bool sync = en751221_xpon_synced(phy);

	phy->sync_misses = sync ? 0 : min(phy->sync_misses + 1,
					  EN751221_XPON_SYNC_LOSS_POLLS);

	if (sync && phy->link != EN751221_XPON_LINK_UP) {
		WRITE_ONCE(phy->link, EN751221_XPON_LINK_UP);
		pon_pcs_change(&phy->pcs, true);
		return;
	}

	if (phy->link == EN751221_XPON_LINK_UP &&
	    (los || phy->sync_misses == EN751221_XPON_SYNC_LOSS_POLLS)) {
		WRITE_ONCE(phy->link, EN751221_XPON_LINK_DOWN);
		pon_pcs_change(&phy->pcs, false);
		return;
	}

	if (los && phy->link == EN751221_XPON_LINK_UNKNOWN) {
		WRITE_ONCE(phy->link, EN751221_XPON_LINK_DOWN);
		pon_pcs_change(&phy->pcs, false);
	}
}

static void en751221_xpon_tx_watch(struct en751221_xpon_phy *phy)
{
	u32 status;

	if (!phy->tx_on || phy->link != EN751221_XPON_LINK_UP ||
	    phy->tx_faults == EN751221_XPON_TX_FAULT_MAX)
		return;

	status = en751221_xpon_read(phy, EN751221_XPON_INT_STATUS) &
		 EN751221_XPON_INT_TX_FAULTS;
	if (!status)
		return;

	en751221_xpon_write(phy, EN751221_XPON_INT_STATUS_CLR, status);
	phy->tx_faults++;
	dev_warn_ratelimited(phy->dev, "transmitter fault %#x, %u of %u\n",
			     status, phy->tx_faults,
			     EN751221_XPON_TX_FAULT_MAX);
	if (phy->tx_faults < EN751221_XPON_TX_FAULT_MAX)
		return;

	dev_err(phy->dev,
		"transmitter held off after %u faults until the next power on\n",
		phy->tx_faults);
	en751221_xpon_tx_park(phy);
}

static void en751221_xpon_recover(struct en751221_xpon_phy *phy)
{
	if (time_before(jiffies, phy->recover_at))
		return;

	phy->recover_at = jiffies + msecs_to_jiffies(EN751221_XPON_RECOVER_MS);

	if (en751221_xpon_los(phy))
		return;

	if (en751221_xpon_state_get(phy) != EN751221_XPON_STATE_SYNCING)
		return;

	en751221_xpon_counters_fold(phy);
	en751221_xpon_pll_pulse(phy);
}

static void en751221_xpon_counters_poll(struct en751221_xpon_phy *phy)
{
	if (time_before(jiffies, phy->counters_at))
		return;

	phy->counters_at = jiffies +
			   msecs_to_jiffies(EN751221_XPON_COUNTERS_MS);

	if (phy->link == EN751221_XPON_LINK_UP)
		en751221_xpon_counters_fold(phy);
}

static void en751221_xpon_poll(struct work_struct *work)
{
	struct en751221_xpon_phy *phy = container_of(to_delayed_work(work),
						     struct en751221_xpon_phy,
						     poll);

	mutex_lock(&phy->lock);

	if (!phy->powered)
		goto out;

	en751221_xpon_link_update(phy);
	en751221_xpon_tx_watch(phy);
	en751221_xpon_recover(phy);
	en751221_xpon_counters_poll(phy);

	schedule_delayed_work(&phy->poll,
			      msecs_to_jiffies(EN751221_XPON_POLL_MS));
out:
	mutex_unlock(&phy->lock);
}

static int en751221_xpon_burst_state_get(enum phy_pon_gpon_burst burst,
					 enum en751221_xpon_burst_state *state)
{
	switch (burst) {
	case PHY_PON_GPON_BURST_OFF:
		*state = EN751221_XPON_BURST_OFF;
		return 0;
	case PHY_PON_GPON_BURST_PRERANGED:
		*state = EN751221_XPON_BURST_RANGING;
		return 0;
	case PHY_PON_GPON_BURST_RANGED:
		*state = EN751221_XPON_BURST_OPERATION;
		return 0;
	default:
		return -EINVAL;
	}
}

static void
en751221_xpon_gpon_overhead_apply(struct en751221_xpon_phy *phy,
				  const struct phy_pon_gpon_overhead *overhead)
{
	en751221_xpon_overhead_set(phy, overhead->guard_bits,
				   overhead->type1_bits, overhead->type2_bits,
				   overhead->type3_pattern);
	en751221_xpon_delimiter_set(phy, overhead->delimiter);
	en751221_xpon_ext_preamble_set(phy, overhead);
}

static int en751221_xpon_gpon_apply(struct en751221_xpon_phy *phy,
				    const struct phy_configure_opts_pon *pon)
{
	enum en751221_xpon_burst_state state = EN751221_XPON_BURST_OFF;
	int ret;

	if (pon->set_gpon_bit_delay &&
	    pon->gpon_bit_delay > EN751221_XPON_BIT_DELAY_MAX)
		return -ERANGE;

	if (pon->set_gpon_burst) {
		ret = en751221_xpon_burst_state_get(pon->gpon_burst, &state);
		if (ret)
			return ret;
	}

	if (!phy->powered)
		return -ENETDOWN;

	if (pon->set_gpon_overhead)
		en751221_xpon_gpon_overhead_apply(phy, &pon->gpon_overhead);

	if (pon->set_gpon_burst)
		en751221_xpon_burst_state_set(phy, state);

	if (pon->set_gpon_bit_delay)
		en751221_xpon_bit_delay_set(phy, pon->gpon_bit_delay);

	return 0;
}

static int en751221_xpon_op_init(struct phy *gphy)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);
	int ret;

	mutex_lock(&phy->lock);
	ret = en751221_xpon_line_pulse(phy);
	mutex_unlock(&phy->lock);

	return ret;
}

static int en751221_xpon_op_exit(struct phy *gphy)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);
	int ret;

	mutex_lock(&phy->lock);
	phy->mode_set = false;
	ret = reset_control_assert(phy->rst);
	mutex_unlock(&phy->lock);

	return ret;
}

static int en751221_xpon_op_set_mode(struct phy *gphy, enum phy_mode mode,
				     int submode)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);

	if (mode != PHY_MODE_PON || submode != PON_MODE_GPON)
		return -EOPNOTSUPP;

	mutex_lock(&phy->lock);
	phy->mode_set = true;
	mutex_unlock(&phy->lock);

	return 0;
}

static int en751221_xpon_op_power_on(struct phy *gphy)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);
	int ret;

	mutex_lock(&phy->lock);
	phy->tx_faults = 0;
	if (phy->mode_set)
		ret = en751221_xpon_start(phy);
	else
		ret = -EINVAL;
	mutex_unlock(&phy->lock);

	if (ret)
		return ret;

	mod_delayed_work(system_percpu_wq, &phy->poll, 0);

	return 0;
}

static int en751221_xpon_op_power_off(struct phy *gphy)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);

	mutex_lock(&phy->lock);
	if (phy->powered)
		en751221_xpon_counters_fold(phy);
	en751221_xpon_stop(phy);
	mutex_unlock(&phy->lock);

	cancel_delayed_work_sync(&phy->poll);

	return 0;
}

static int en751221_xpon_op_reset(struct phy *gphy)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);
	bool running;
	int ret;

	mutex_lock(&phy->lock);

	running = phy->powered;
	if (running) {
		en751221_xpon_counters_fold(phy);
		en751221_xpon_stop(phy);
	}

	ret = en751221_xpon_line_pulse(phy);
	if (!ret && running)
		ret = en751221_xpon_start(phy);

	mutex_unlock(&phy->lock);

	if (!running)
		return ret;

	pon_pcs_change(&phy->pcs, false);
	if (!ret)
		mod_delayed_work(system_percpu_wq, &phy->poll, 0);

	return ret;
}

static int en751221_xpon_tx_set(struct en751221_xpon_phy *phy, bool on)
{
	if (on && phy->rx_only)
		return -EOPNOTSUPP;

	phy->tx_on = on;
	en751221_xpon_tx_apply(phy);

	return 0;
}

static int en751221_xpon_op_configure(struct phy *gphy,
				      union phy_configure_opts *opts)
{
	struct en751221_xpon_phy *phy = phy_get_drvdata(gphy);
	const struct phy_configure_opts_pon *pon = &opts->pon;
	int ret = 0;
	int tx_ret;

	if (pon->set_burst_profile)
		return -EOPNOTSUPP;

	if (pon->set_ds_fec && pon->ds_fec != PHY_PON_FEC_AUTO)
		return -EOPNOTSUPP;

	mutex_lock(&phy->lock);

	if (pon->set_gpon_overhead || pon->set_gpon_burst ||
	    pon->set_gpon_bit_delay)
		ret = en751221_xpon_gpon_apply(phy, pon);

	if (pon->set_tx_enable) {
		tx_ret = en751221_xpon_tx_set(phy, pon->tx_enable);
		if (!ret)
			ret = tx_ret;
	}

	mutex_unlock(&phy->lock);

	return ret;
}

static int en751221_xpon_pcs_get_state(struct pon_pcs *pcs,
				       struct pon_pcs_state *state)
{
	struct en751221_xpon_phy *phy = container_of(pcs,
						     struct en751221_xpon_phy,
						     pcs);

	state->signal = false;
	state->sync = false;
	state->fec = false;

	if (!READ_ONCE(phy->powered))
		return 0;

	state->signal = !en751221_xpon_los(phy);
	state->sync = state->signal &&
		      (en751221_xpon_synced(phy) ||
		       READ_ONCE(phy->link) == EN751221_XPON_LINK_UP);
	state->fec = state->sync && en751221_xpon_ds_fec(phy);

	return 0;
}

static int en751221_xpon_pcs_get_fec_stats(struct pon_pcs *pcs,
					   struct pon_fec_stats *stats)
{
	struct en751221_xpon_phy *phy = container_of(pcs,
						     struct en751221_xpon_phy,
						     pcs);

	mutex_lock(&phy->lock);
	if (phy->powered && phy->link == EN751221_XPON_LINK_UP)
		en751221_xpon_fec_fold(phy);
	*stats = phy->fec;
	mutex_unlock(&phy->lock);

	return 0;
}

static int en751221_xpon_pcs_get_bip_errors(struct pon_pcs *pcs, u32 *errors)
{
	struct en751221_xpon_phy *phy = container_of(pcs,
						     struct en751221_xpon_phy,
						     pcs);

	mutex_lock(&phy->lock);
	if (phy->powered && phy->link == EN751221_XPON_LINK_UP)
		en751221_xpon_bip_fold(phy);
	*errors = lower_32_bits(phy->bip_errors);
	mutex_unlock(&phy->lock);

	return 0;
}

static const struct phy_ops en751221_xpon_phy_ops = {
	.init		= en751221_xpon_op_init,
	.exit		= en751221_xpon_op_exit,
	.power_on	= en751221_xpon_op_power_on,
	.power_off	= en751221_xpon_op_power_off,
	.set_mode	= en751221_xpon_op_set_mode,
	.configure	= en751221_xpon_op_configure,
	.reset		= en751221_xpon_op_reset,
	.owner		= THIS_MODULE,
};

static const struct pon_pcs_ops en751221_xpon_pcs_ops = {
	.pcs_get_state		= en751221_xpon_pcs_get_state,
	.pcs_get_fec_stats	= en751221_xpon_pcs_get_fec_stats,
	.pcs_get_bip_errors	= en751221_xpon_pcs_get_bip_errors,
};

static void en751221_xpon_optics_put(void *optics)
{
	put_device(optics);
}

static int en751221_xpon_optics_get(struct en751221_xpon_phy *phy)
{
	struct device *dev = phy->dev;
	struct i2c_client *client;
	struct device_node *np;
	int ret;

	np = of_parse_phandle(dev->of_node, "econet,optics", 0);
	if (!np)
		return 0;

	client = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!client)
		return -EPROBE_DEFER;

	ret = devm_add_action_or_reset(dev, en751221_xpon_optics_put,
				       &client->dev);
	if (ret)
		return ret;

	if (!device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;

	if (!i2c_get_clientdata(client))
		return -EPROBE_DEFER;

	phy->optics = i2c_get_clientdata(client);
	phy->rx_only = !phy->optics->ops->tx_supported(phy->optics);
	if (phy->rx_only)
		dev_warn(dev, "the transmitter stays off, the laser driver cannot start it\n");

	return 0;
}

static u32 en751221_xpon_setting_get(struct device *dev)
{
	u32 setting = EN751221_XPON_SETTING_EN757X;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(en751221_xpon_polarities); i++)
		if (device_property_read_bool(dev,
					      en751221_xpon_polarities[i].property))
			setting |= en751221_xpon_polarities[i].invert;

	return setting;
}

static int en751221_xpon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct en751221_xpon_phy *phy;
	struct resource *res;
	struct phy *gphy;
	int ret;

	phy = devm_kzalloc(dev, sizeof(*phy), GFP_KERNEL);
	if (!phy)
		return -ENOMEM;

	phy->dev = dev;
	phy->setting = en751221_xpon_setting_get(dev);
	INIT_DELAYED_WORK(&phy->poll, en751221_xpon_poll);

	ret = devm_mutex_init(dev, &phy->lock);
	if (ret)
		return ret;

	phy->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(phy->base))
		return PTR_ERR(phy->base);

	if (resource_size(res) < EN751221_XPON_REG_SIZE)
		return dev_err_probe(dev, -EINVAL, "register window %pR\n",
				     res);

	phy->scu = syscon_regmap_lookup_by_phandle(dev->of_node, "econet,scu");
	if (IS_ERR(phy->scu))
		return dev_err_probe(dev, PTR_ERR(phy->scu),
				     "no econet,scu syscon\n");

	phy->rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(phy->rst))
		return dev_err_probe(dev, PTR_ERR(phy->rst), "no reset\n");

	phy->tx_disable = devm_gpiod_get(dev, "tx-disable", GPIOD_OUT_HIGH);
	if (IS_ERR(phy->tx_disable))
		return dev_err_probe(dev, PTR_ERR(phy->tx_disable),
				     "no tx-disable gpio\n");

	phy->vcc_disable = devm_gpiod_get_optional(dev, "vcc-disable",
						   GPIOD_OUT_HIGH);
	if (IS_ERR(phy->vcc_disable))
		return dev_err_probe(dev, PTR_ERR(phy->vcc_disable),
				     "cannot get the vcc-disable gpio\n");

	ret = en751221_xpon_optics_get(phy);
	if (ret)
		return dev_err_probe(dev, ret, "no working laser driver\n");

	platform_set_drvdata(pdev, phy);

	gphy = devm_phy_create(dev, NULL, &en751221_xpon_phy_ops);
	if (IS_ERR(gphy))
		return dev_err_probe(dev, PTR_ERR(gphy),
				     "cannot create the PHY\n");

	phy_set_drvdata(gphy, phy);

	phy->pcs.ops = &en751221_xpon_pcs_ops;
	ret = pon_pcs_register(&phy->pcs, gphy);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot register the PON PCS\n");

	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(provider))
		return dev_err_probe(dev, PTR_ERR(provider),
				     "cannot register the PHY provider\n");

	return 0;
}

static void en751221_xpon_remove(struct platform_device *pdev)
{
	struct en751221_xpon_phy *phy = platform_get_drvdata(pdev);

	mutex_lock(&phy->lock);
	WRITE_ONCE(phy->powered, false);
	en751221_xpon_tx_park(phy);
	en751221_xpon_tx_supply_set(phy, false);
	phy->mode_set = false;
	mutex_unlock(&phy->lock);

	cancel_delayed_work_sync(&phy->poll);
}

static const struct of_device_id en751221_xpon_of_match[] = {
	{ .compatible = "econet,en751221-xpon-phy" },
	{ }
};
MODULE_DEVICE_TABLE(of, en751221_xpon_of_match);

static struct platform_driver en751221_xpon_driver = {
	.probe		= en751221_xpon_probe,
	.remove		= en751221_xpon_remove,
	.shutdown	= en751221_xpon_remove,
	.driver		= {
		.name		= EN751221_XPON_DRV_NAME,
		.of_match_table	= en751221_xpon_of_match,
	},
};
module_platform_driver(en751221_xpon_driver);

MODULE_AUTHOR("John Crispin <john@phrozen.org>");
MODULE_DESCRIPTION("EcoNet EN751221 xPON PHY driver");
MODULE_LICENSE("GPL");
