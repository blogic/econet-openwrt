// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/netdevice.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/time64.h>
#include <net/pon/phy.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

/**
 * DOC: Airoha AN7581 XG(S)-PON MAC driver
 *
 * The platform driver: the board facts; the hardware reset; the data network
 * device; the bring-up and teardown of the activation core; the link enable
 * userspace drives through net/pon.
 */

/* The upstream response time of XGS-PON, in the MAC's time units. */
#define PON_RSP_TIME_XGSPON		0x1544
#define PON_RSP_WORD_BITS		64
#define PON_US_RATE_BPS_XGSPON		9953280000ULL

#define PON_ONU_TYPE_MODE		GENMASK(7, 4)
#define   PON_ONU_TYPE_MODE_XGSPON	7
#define PON_ONU_TYPE_COMBO		BIT(2)

/**
 * airoha_pon_dev_mode() - the operating mode of the MAC
 * @pon: the PON MAC
 *
 * The driver brings XGS-PON up only; airoha_pon_onu_type_check() refuses a
 * board whose flash selects another line mode.
 *
 * Return: PON_MODE_XGS_PON.
 */
u32 airoha_pon_dev_mode(struct airoha_pon *pon)
{
	return PON_MODE_XGS_PON;
}

/**
 * airoha_pon_response_time_ns() - the response time the MAC applies
 * @pon: the PON MAC
 *
 * The register counts upstream line words, 64 bits wide at the XGS-PON
 * rate. ITU-T G.9807.1 clause C.13.1.1 requires 35 +/- 1 us.
 *
 * Return: T_resp in nanoseconds.
 */
u32 airoha_pon_response_time_ns(struct airoha_pon *pon)
{
	u64 bits = (u64)airoha_pon_response_time_get(pon) * PON_RSP_WORD_BITS;

	return div64_u64(bits * NSEC_PER_SEC, PON_US_RATE_BPS_XGSPON);
}

/**
 * airoha_pon_phy_park() - power the PHY off when the MAC powered it on
 * @pon: the PON MAC
 *
 * Context: Process context. May sleep.
 */
static void airoha_pon_phy_park(struct airoha_pon *pon)
{
	if (!pon->phy_powered)
		return;

	phy_power_off(pon->phy);
	pon->phy_powered = false;
}

/**
 * airoha_pon_phy_run() - power the PHY on from a known off state
 * @pon: the PON MAC
 *
 * Context: Process context. May sleep.
 * Return: 0, or the error of phy_power_on().
 */
static int airoha_pon_phy_run(struct airoha_pon *pon)
{
	int ret;

	airoha_pon_phy_park(pon);

	ret = phy_power_on(pon->phy);
	if (ret)
		return ret;

	pon->phy_powered = true;

	return 0;
}

/**
 * airoha_pon_start() - run the PON, or park it
 * @pon: the PON MAC
 * @on: bring the link up when true, park it when false
 *
 * Enabling selects the operating mode, resets the MAC into O1 and starts
 * the PHY, which then reports sync and drives the activation. Parking stops
 * the PHY and the timers and leaves the MAC in reset. An ONU the OLT
 * disabled is in O7 after either, with the transmitter off; the MAC stays
 * as it was, out of reset once the PHY reported sync in O7.
 *
 * Context: With the net/pon instance lock held. May sleep.
 * Return: 0, the PHY's refusal of the operating mode, or the error of its
 * power on.
 */
int airoha_pon_start(struct airoha_pon *pon, bool on)
{
	int ret;

	if (on) {
		ret = pon_phy_mode_set(pon->phy, airoha_pon_dev_mode(pon));
		if (ret)
			return ret;

		airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_LINK_ON);
		pon->ploam.link_enabled = true;
		airoha_pon_ploam_sync_check(pon);

		ret = airoha_pon_phy_run(pon);
		if (ret) {
			pon->ploam.link_enabled = false;
			return ret;
		}

		airoha_pon_ploam_tc_fold_start(pon);

		return 0;
	}

	airoha_pon_phy_park(pon);
	pon->ploam.link_enabled = false;
	airoha_pon_ploam_link_clear(pon);

	airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_LINK_OFF);
	airoha_pon_ploam_timers_stop(pon);
	airoha_pon_security_stop(pon);

	return 0;
}

/**
 * airoha_pon_dev_init() - bring the PON MAC up
 * @pon: the PON MAC
 *
 * Sets the tables and the engines up, creates the data interface, applies
 * the identity and the MAC settings, starts the activation core and
 * registers with net/pon. The link stays parked until userspace enables it.
 *
 * The core owns the MAC settings and the interrupt, so it has to be running
 * before the settings are applied and before the interrupt sources are
 * enabled. The interrupt comes last, because it reports into net/pon and the
 * device it reports to has to exist first.
 *
 * Context: Probe. May sleep.
 * Return: 0, or the error of the data interface, of the activation core or
 * of the net/pon registration.
 */
static int airoha_pon_dev_init(struct airoha_pon *pon)
{
	int ret;

	if (!is_valid_ether_addr(pon->plat.mac))
		dev_warn(pon->dev, "no MAC address in flash, using a random one\n");

	airoha_pon_tc_rebase(pon);
	airoha_pon_gem_tables_init(pon);
	airoha_pon_security_init(pon);
	airoha_pon_ploam_init(pon);

	ret = airoha_pon_net_create(pon, pon->plat.mac);
	if (ret)
		goto err_gem_tables;

	airoha_pon_response_time_set(pon, PON_RSP_TIME_XGSPON);
	airoha_pon_ploam_filter_set(pon, false, false);
	airoha_pon_o52_idle_only_set(pon, true);
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX | AIROHA_PON_IF_MPI_RX,
			     false);

	airoha_pon_security_start(pon);

	ret = airoha_pon_ploam_register(pon);
	if (ret) {
		dev_err(pon->dev, "the activation core failed to start: %d\n",
			ret);
		goto err_security;
	}

	airoha_pon_mac_init(pon);
	airoha_pon_reset_ctrl(pon, true);

	ret = airoha_pon_ops_register(pon);
	if (ret) {
		dev_err(pon->dev, "net/pon registration failed: %d\n", ret);
		goto err_ploam;
	}

	airoha_pon_ploam_int_init(pon);

	return 0;

err_ploam:
	airoha_pon_ploam_unregister(pon);
err_security:
	airoha_pon_security_exit(pon);
	airoha_pon_net_destroy(pon);
err_gem_tables:
	airoha_pon_gem_tables_exit(pon);
	return ret;
}

/**
 * airoha_pon_dev_exit() - take the PON MAC down
 * @pon: the PON MAC
 *
 * Undoes airoha_pon_dev_init(), with the MAC held in reset and the
 * transmitter off.
 *
 * net/pon goes first: it stops the link. No request of userspace can start
 * it again once it has returned. What the interrupt and the
 * activation timers report from then on is refused, until they are
 * released in turn. The device is given back last, once nothing names it.
 *
 * Context: Probe failure or remove. May sleep.
 */
static void airoha_pon_dev_exit(struct airoha_pon *pon)
{
	airoha_pon_ops_unregister(pon);

	airoha_pon_reset_ctrl(pon, true);
	pon_phy_tx_enable(pon->phy, false);

	airoha_pon_ploam_unregister(pon);
	airoha_pon_security_exit(pon);
	airoha_pon_net_destroy(pon);
	airoha_pon_ops_release(pon);
	airoha_pon_gem_tables_exit(pon);
}

/**
 * airoha_pon_cell_read() - read one nvmem cell of the device
 * @dev: the device that names the cell
 * @name: the cell name
 * @len: filled with the length of the data
 *
 * Context: Process context. May sleep.
 * Return: the data, which the caller frees with kfree(), or an ERR_PTR.
 */
static void *airoha_pon_cell_read(struct device *dev, const char *name,
				  size_t *len)
{
	struct nvmem_cell *cell;
	void *data;

	cell = nvmem_cell_get(dev, name);
	if (IS_ERR(cell))
		return ERR_CAST(cell);

	data = nvmem_cell_read(cell, len);
	nvmem_cell_put(cell);

	return data;
}

/**
 * airoha_pon_onu_type_check() - refuse a line mode the driver does not run
 * @pon: the PON MAC
 *
 * The line mode is programmed into flash in manufacturing and reaches us as
 * the onu-type nvmem cell, which is optional: without it the MAC runs
 * XGS-PON. The cell holds the type in bits 1:0, combo PON in 2, BBF.247 in
 * 3 and the line mode in 7:4. A combo unit can only come up on XGS-PON, the
 * 1G module having gone with the GPON support.
 *
 * Context: Probe. May sleep.
 * Return: 0 without the cell or for XGS-PON, -EINVAL for an empty cell or
 * another line mode, -EPROBE_DEFER, or the error of the cell read.
 */
static int airoha_pon_onu_type_check(struct airoha_pon *pon)
{
	struct device *dev = pon->dev;
	bool combo;
	size_t len;
	u8 *raw;
	u8 mode;

	raw = airoha_pon_cell_read(dev, "onu-type", &len);
	if (PTR_ERR(raw) == -ENOENT)
		return 0;
	if (IS_ERR(raw))
		return dev_err_probe(dev, PTR_ERR(raw),
				     "bad onu-type nvmem cell\n");
	if (len < 1) {
		kfree(raw);
		return -EINVAL;
	}

	mode = FIELD_GET(PON_ONU_TYPE_MODE, raw[0]);
	combo = raw[0] & PON_ONU_TYPE_COMBO;
	kfree(raw);

	if (combo || mode == PON_ONU_TYPE_MODE_XGSPON)
		return 0;

	return dev_err_probe(dev, -EINVAL, "ONU mode %u is not supported\n",
			     mode);
}

/**
 * airoha_pon_platform_get() - read the board facts
 * @pon: the PON MAC
 *
 * The board facts the PON MAC cannot read from its own registers: the line
 * mode, which airoha_pon_onu_type_check() checks; the address it answers
 * on, which comes the way any network device's does. A MAC address that
 * cannot be read leaves @pon->plat.mac zero.
 *
 * Context: Probe. May sleep.
 * Return: 0, -EPROBE_DEFER, or what airoha_pon_onu_type_check() returns.
 */
static int airoha_pon_platform_get(struct airoha_pon *pon)
{
	int ret;

	ret = airoha_pon_onu_type_check(pon);
	if (ret)
		return ret;

	ret = of_get_mac_address(pon->dev->of_node, pon->plat.mac);
	if (ret == -EPROBE_DEFER)
		return ret;

	return 0;
}

/**
 * airoha_pon_hw_reset() - reset the MAC and the PHY together
 * @pon: the PON MAC
 *
 * Points the WAN mux at the PON. Then holds the MAC in reset across the
 * PHY's own reset so that the two leave it together. Then brings the PHY's
 * serdes back up before anything is asked of the MAC interfaces that face
 * it. The mux has to be right first: the PHY parks and restores it around
 * its reset.
 *
 * Context: Probe. May sleep.
 * Return: 0, the errno of the PHY reset, or the PHY's refusal of the
 * operating mode.
 */
static int airoha_pon_hw_reset(struct airoha_pon *pon)
{
	int ret;

	regmap_update_bits(pon->scu, PON_SCU_WAN_CONF, PON_SCU_WAN_SEL,
			   FIELD_PREP(PON_SCU_WAN_SEL, PON_SCU_WAN_SEL_XGSPON));

	regmap_set_bits(pon->scu, PON_SCU_RSTCTRL1, PON_SCU_PON_MAC_RST);
	ret = phy_reset(pon->phy);
	regmap_clear_bits(pon->scu, PON_SCU_RSTCTRL1, PON_SCU_PON_MAC_RST);
	if (ret)
		return dev_err_probe(pon->dev, ret, "PHY reset failed\n");

	return pon_phy_mode_set(pon->phy, airoha_pon_dev_mode(pon));
}

/**
 * airoha_pon_dying_gasp_isr() - acknowledge the dying gasp interrupt
 * @irq: the interrupt
 * @arg: the PON MAC
 *
 * Clears the dying gasp status in the system control unit. The MAC sends
 * the dying gasp indication itself when airoha_pon_dying_gasp_set() armed
 * it.
 *
 * Context: Hard interrupt.
 * Return: IRQ_HANDLED.
 */
static irqreturn_t airoha_pon_dying_gasp_isr(int irq, void *arg)
{
	struct airoha_pon *pon = arg;

	regmap_set_bits(pon->scu, PON_SCU_DMTC, PON_SCU_DYING_GASP_STATUS);

	return IRQ_HANDLED;
}

/**
 * airoha_pon_phy_exit() - the devm action that undoes phy_init()
 * @phy: the generic PHY
 */
static void airoha_pon_phy_exit(void *phy)
{
	phy_exit(phy);
}

/**
 * airoha_pon_probe() - bind the PON MAC
 * @pdev: the platform device
 *
 * The dying gasp interrupt is optional.
 *
 * The probe waits on what is needed rather than ordering the drivers. It
 * waits on the PHY, because the MAC has nothing to bring up without one.
 * The ethernet device the frames ride is not waited for: it registers
 * itself with net/pon as the conduit, in either order.
 *
 * Context: Process context. May sleep.
 * Return: 0, -EPROBE_DEFER while the PHY, the system control unit, an
 * nvmem cell or an interrupt is missing, or a negative errno.
 */
static int airoha_pon_probe(struct platform_device *pdev)
{
	struct airoha_pon *pon;
	struct phy *phy;
	int ret;

	phy = devm_phy_get(&pdev->dev, "pon");
	if (IS_ERR(phy))
		return dev_err_probe(&pdev->dev, PTR_ERR(phy), "no PON PHY\n");

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;
	pon->phy = phy;

	pon->pcs = pon_pcs_lookup(&pdev->dev, phy);
	if (IS_ERR(pon->pcs))
		return dev_err_probe(&pdev->dev, PTR_ERR(pon->pcs),
				     "the PHY has no PON PCS\n");

	ret = phy_init(phy);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(&pdev->dev, airoha_pon_phy_exit, phy);
	if (ret)
		return ret;

	pon->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pon->base))
		return PTR_ERR(pon->base);

	pon->irq = platform_get_irq(pdev, 0);
	if (pon->irq < 0)
		return pon->irq;

	pon->dgasp_irq = platform_get_irq_byname_optional(pdev, "dying-gasp");
	if (pon->dgasp_irq < 0 && pon->dgasp_irq != -ENXIO)
		return dev_err_probe(&pdev->dev, pon->dgasp_irq,
				     "bad dying gasp interrupt\n");

	ret = airoha_pon_cmac_init(pon);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, pon);

	pon->scu = syscon_regmap_lookup_by_phandle(pdev->dev.of_node,
						   "airoha,scu");
	if (IS_ERR(pon->scu))
		return dev_err_probe(&pdev->dev, PTR_ERR(pon->scu),
				     "no airoha,scu syscon\n");

	ret = airoha_pon_platform_get(pon);
	if (ret)
		return ret;

	ret = airoha_pon_hw_reset(pon);
	if (ret)
		return ret;

	ret = airoha_pon_dev_init(pon);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "PON device initialization failed\n");

	if (pon->dgasp_irq > 0) {
		regmap_set_bits(pon->scu, PON_SCU_DMTC,
				PON_SCU_DYING_GASP_STATUS);
		ret = devm_request_irq(&pdev->dev, pon->dgasp_irq,
				       airoha_pon_dying_gasp_isr, 0,
				       "airoha-pon-dying-gasp", pon);
		if (ret) {
			airoha_pon_dev_exit(pon);
			return dev_err_probe(&pdev->dev, ret,
					     "cannot take the dying gasp interrupt\n");
		}
	}

	dev_dbg(&pdev->dev, "PON MAC ready\n");
	return 0;
}

/**
 * airoha_pon_remove() - unbind the PON MAC
 * @pdev: the platform device
 *
 * Frees the dying gasp interrupt before the MAC goes down.
 *
 * Context: Process context. May sleep.
 */
static void airoha_pon_remove(struct platform_device *pdev)
{
	struct airoha_pon *pon = platform_get_drvdata(pdev);

	if (pon->dgasp_irq > 0)
		devm_free_irq(&pdev->dev, pon->dgasp_irq, pon);
	airoha_pon_dev_exit(pon);
}

static const struct of_device_id airoha_pon_of_match[] = {
	{ .compatible = "airoha,an7581-pon" },
	{ }
};
MODULE_DEVICE_TABLE(of, airoha_pon_of_match);

static struct platform_driver airoha_pon_driver = {
	.probe	= airoha_pon_probe,
	.remove	= airoha_pon_remove,
	.driver	= {
		.name		= "airoha-pon",
		.of_match_table	= airoha_pon_of_match,
	},
};
module_platform_driver(airoha_pon_driver);

MODULE_DESCRIPTION("Airoha AN7581 XG(S)-PON MAC driver");
MODULE_LICENSE("GPL");
