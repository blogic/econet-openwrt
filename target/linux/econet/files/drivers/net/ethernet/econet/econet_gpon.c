// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_xpon.c of https://github.com/cjdelisle/econet_xpon
 */

#include <linux/bitfield.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kfifo.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <net/pon.h>

#include "econet_eth.h"
#include "econet_gpon.h"
#include "econet_gpon_regs.h"

#define ECONET_GPON_DRV_NAME		"en751221-gpon"

#define GPON_RESTART_RETRY_MS		1000
#define GPON_RESTART_MSG_INTERVAL	(60 * HZ)

void econet_gpon_state_report(struct econet_gpon *gpon,
			      enum pon_ploam_state state)
{
	pon_dev_state_report(gpon->pdev, state);
}

void econet_gpon_omcc_report(struct econet_gpon *gpon)
{
	pon_dev_omcc_update(gpon->pdev);
}

void econet_gpon_alarm_set(struct econet_gpon *gpon, enum pon_alarm alarm,
			   bool raised)
{
	pon_dev_alarm_set(gpon->pdev, alarm, raised);
}

int econet_gpon_bip_errors_get(struct econet_gpon *gpon, u32 *errors)
{
	return pon_dev_pcs_bip_errors(gpon->pdev, errors);
}

void econet_gpon_timer_start(struct econet_gpon *gpon,
			     enum econet_gpon_timer timer, unsigned int ms)
{
	pon_delayed_work_queue(gpon->pdev, &gpon->timers[timer].dwork,
			       msecs_to_jiffies(ms));
}

void econet_gpon_timer_stop(struct econet_gpon *gpon,
			    enum econet_gpon_timer timer)
{
	pon_delayed_work_cancel(gpon->pdev, &gpon->timers[timer].dwork);
}

void econet_gpon_restart(struct econet_gpon *gpon)
{
	pon_delayed_work_queue(gpon->pdev, &gpon->restart_work, 0);
}

static void gpon_timer_work(struct pon_dev *pdev, struct pon_work *work)
{
	struct econet_gpon_timer_work *timer;

	timer = container_of(work, struct econet_gpon_timer_work, dwork.work);
	econet_gpon_ploam_timeout(timer->gpon, timer->id);
}

static void gpon_gtc_work_queue(struct econet_gpon *gpon)
{
	pon_delayed_work_queue(gpon->pdev, &gpon->gtc_work,
			       msecs_to_jiffies(ECONET_GPON_GTC_FOLD_MS));
}

static void gpon_gtc_work(struct pon_dev *pdev, struct pon_work *work)
{
	struct econet_gpon *gpon = pdev->drv_priv;

	econet_gpon_gtc_fold(gpon);
	gpon_gtc_work_queue(gpon);
}

static void gpon_report_work(struct pon_dev *pdev, struct pon_work *work)
{
	struct econet_gpon *gpon = pdev->drv_priv;

	econet_gpon_state_report(gpon, gpon->ploam.state);
}

static void gpon_irq_work(struct pon_dev *pdev, struct pon_work *work)
{
	econet_gpon_ploam_queue_run(pdev->drv_priv);
}

static irqreturn_t gpon_irq(int irq, void *data)
{
	struct econet_gpon *gpon = data;
	u32 status = econet_gpon_hw_irq_ack(gpon);

	if (!status)
		return IRQ_NONE;

	econet_gpon_hw_events_queue(gpon, status);
	pon_work_queue(gpon->pdev, &gpon->irq_work);

	return IRQ_HANDLED;
}

static irqreturn_t gpon_gasp_irq(int irq, void *data)
{
	struct econet_gpon *gpon = data;
	struct pon_gpon_ploam_up msg = {
		.onu_id = READ_ONCE(gpon->ploam.onu_id),
		.msg_id = PON_GPON_PLOAM_UP_DYING_GASP,
	};
	u8 body[PON_GPON_PLOAM_BODY_LEN];

	regmap_write_bits(gpon->scu, GPON_SCU_DYING_GASP,
			  GPON_SCU_DYING_GASP_STATUS,
			  GPON_SCU_DYING_GASP_STATUS);

	if (READ_ONCE(gpon->ploam.state) != PON_PLOAM_STATE_O5)
		return IRQ_HANDLED;

	if (pon_gpon_ploam_up_build(body, sizeof(body), &msg) < 0)
		return IRQ_HANDLED;

	atomic_add(econet_gpon_hw_ploam_send(gpon, body,
					     ECONET_GPON_PLOAM_REPEAT),
		   &gpon->ploam.stats.tx_dying_gasp);

	return IRQ_HANDLED;
}

static void gpon_wan_mode_set(struct econet_gpon *gpon)
{
	regmap_update_bits(gpon->scu, GPON_SCU_WAN_CONF, GPON_SCU_WAN_MODE,
			   FIELD_PREP(GPON_SCU_WAN_MODE,
				      GPON_SCU_WAN_MODE_GPON));
}

static int gpon_mac_start(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	econet_gpon_hw_tx_set(gpon, false);

	ret = econet_gpon_hw_start(gpon);
	if (ret)
		goto err_stop;

	econet_gpon_gem_counters_reset(gpon);
	econet_gpon_gtc_sync(gpon);
	gpon_gtc_work_queue(gpon);
	econet_gpon_hw_serial_set(gpon, ploam->serial);
	econet_gpon_hw_key_load(gpon, ploam->key);
	econet_gpon_ploam_start(gpon);

	kfifo_reset(&gpon->rx_fifo);
	econet_gpon_hw_irq_unmask(gpon);

	return 0;

err_stop:
	econet_gpon_hw_stop(gpon);

	return ret;
}

static void gpon_mac_stop(struct econet_gpon *gpon)
{
	econet_gpon_hw_irq_mask(gpon);
	synchronize_irq(gpon->irq);
	pon_work_cancel(gpon->pdev, &gpon->irq_work);
	kfifo_reset(&gpon->rx_fifo);

	econet_gpon_gtc_fold(gpon);
	econet_gpon_ploam_stop(gpon);
	pon_delayed_work_cancel(gpon->pdev, &gpon->gtc_work);
	pon_delayed_work_cancel(gpon->pdev, &gpon->restart_work);
	econet_gpon_hw_stop(gpon);
}

static int gpon_start(struct econet_gpon *gpon,
		      struct netlink_ext_ack *extack)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	if (ploam->running)
		return 0;

	if (!ploam->serial_set) {
		NL_SET_ERR_MSG(extack, "the serial number is not set");
		return -ENODATA;
	}

	gpon_wan_mode_set(gpon);

	ret = phy_power_on(gpon->phy);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the PHY did not power on");
		return ret;
	}

	ret = gpon_mac_start(gpon);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the MAC did not leave the stop state");
		phy_power_off(gpon->phy);
		return ret;
	}

	pon_delayed_work_cancel(gpon->pdev, &gpon->restart_work);

	return 0;
}

static void gpon_stop(struct econet_gpon *gpon)
{
	pon_delayed_work_cancel(gpon->pdev, &gpon->restart_work);
	econet_gpon_alarm_set(gpon, PON_ALARM_SUF, false);

	if (!gpon->ploam.running)
		return;

	gpon_mac_stop(gpon);
	phy_power_off(gpon->phy);
}

static int gpon_restart_prepare(struct econet_gpon *gpon)
{
	if (!gpon->ploam.running)
		return phy_power_on(gpon->phy);

	pon_dev_session_end(gpon->pdev);
	gpon_mac_stop(gpon);

	return 0;
}

static int gpon_mac_restart(struct econet_gpon *gpon)
{
	int ret;

	ret = econet_gpon_hw_reset(gpon);
	if (ret)
		goto err_power_off;

	econet_gpon_gem_ports_forget(gpon);

	ret = gpon_mac_start(gpon);
	if (ret)
		goto err_power_off;

	return 0;

err_power_off:
	phy_power_off(gpon->phy);

	return ret;
}

static void gpon_restart_work(struct pon_dev *pdev, struct pon_work *work)
{
	static DEFINE_RATELIMIT_STATE(msg_limit, GPON_RESTART_MSG_INTERVAL, 1);
	struct econet_gpon *gpon = pdev->drv_priv;
	int ret;

	ret = gpon_restart_prepare(gpon);
	if (!ret)
		ret = gpon_mac_restart(gpon);

	if (!ret)
		return;

	if (__ratelimit(&msg_limit))
		dev_err(gpon->dev, "the MAC did not restart: %d\n", ret);
	pon_delayed_work_queue(pdev, &gpon->restart_work,
			       msecs_to_jiffies(GPON_RESTART_RETRY_MS));
}

static int gpon_enable(struct pon_dev *pdev, bool on,
		       struct netlink_ext_ack *extack)
{
	struct econet_gpon *gpon = pdev->drv_priv;

	if (!READ_ONCE(gpon->pdev)) {
		NL_SET_ERR_MSG(extack, "the device is not ready");
		return -EAGAIN;
	}

	if (on)
		return gpon_start(gpon, extack);

	gpon_stop(gpon);

	return 0;
}

static int gpon_set_identity(struct pon_dev *pdev,
			     const struct pon_identity *id,
			     struct netlink_ext_ack *extack)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (!READ_ONCE(gpon->pdev)) {
		NL_SET_ERR_MSG(extack, "the device is not ready");
		return -EAGAIN;
	}

	if (id->mode_set && id->mode != PON_MODE_GPON) {
		NL_SET_ERR_MSG(extack, "the MAC runs the GPON mode only");
		return -EOPNOTSUPP;
	}

	if (id->serial_set && ploam->running &&
	    memcmp(ploam->serial, id->serial, sizeof(ploam->serial))) {
		NL_SET_ERR_MSG(extack,
			       "the serial number cannot change while the link is enabled");
		return -EBUSY;
	}

	if (id->serial_set) {
		memcpy(ploam->serial, id->serial, sizeof(ploam->serial));
		ploam->serial_set = true;
	}

	if (id->reg_id_set)
		memcpy(ploam->password, id->reg_id, sizeof(ploam->password));

	if (id->disabled)
		econet_gpon_ploam_disable(gpon);

	return 0;
}

static void gpon_pcs_link(struct pon_dev *pdev, bool up)
{
	econet_gpon_ploam_link(pdev->drv_priv, up);
}

static int gpon_response_time(struct pon_dev *pdev, u32 *ns)
{
	return econet_gpon_hw_response_time_get(pdev->drv_priv, ns);
}

static int gpon_default_alloc_id(struct pon_dev *pdev, u16 *alloc_id)
{
	const struct econet_gpon *gpon = pdev->drv_priv;
	u8 onu_id = gpon->ploam.onu_id;

	if (onu_id == PON_GPON_PLOAM_ONU_ID_UNASSIGNED)
		return -ENODATA;

	*alloc_id = onu_id;

	return 0;
}

static int gpon_omcc_port(struct pon_dev *pdev, u16 *port_id)
{
	const struct econet_gpon *gpon = pdev->drv_priv;

	if (!gpon->omcc_on)
		return -ENODATA;

	*port_id = gpon->omcc_port;

	return 0;
}

static int gpon_upstream_fec(struct pon_dev *pdev, bool *on)
{
	struct econet_gpon *gpon = pdev->drv_priv;

	if (gpon->ploam.state != PON_PLOAM_STATE_O5)
		return -ENETDOWN;

	*on = econet_gpon_hw_upstream_fec_get(gpon);

	return 0;
}

static int gpon_tc_stats(struct pon_dev *pdev, struct pon_tc_stats *stats)
{
	econet_gpon_ploam_stats_get(pdev->drv_priv, stats);
	econet_gpon_gtc_stats_get(pdev->drv_priv, stats);

	return 0;
}

static const struct pon_dev_caps econet_gpon_caps = {
	.modes		= BIT(PON_MODE_GPON),
	.max_tconts	= ECONET_GPON_NUM_SLOTS,
	.max_gems	= ECONET_GPON_NUM_GEMS,
};

static const struct pon_dev_ops econet_gpon_ops = {
	.enable		= gpon_enable,
	.set_identity	= gpon_set_identity,
	.tcont_set	= econet_gpon_tcont_set,
	.tcont_clear	= econet_gpon_tcont_clear,
	.tcont_channel	= econet_gpon_tcont_channel,
	.gem_add	= econet_gpon_gem_add,
	.gem_del	= econet_gpon_gem_del,
	.gem_stats	= econet_gpon_gem_stats,
	.gem_encrypted	= econet_gpon_gem_encrypted,
	.gem_xmit	= econet_gpon_gem_xmit,
	.pcs_link	= gpon_pcs_link,
	.upstream_fec	= gpon_upstream_fec,
	.tc_stats	= gpon_tc_stats,
	.response_time	= gpon_response_time,
	.default_alloc_id = gpon_default_alloc_id,
	.omcc_port	= gpon_omcc_port,
	.omci_xmit	= econet_gpon_omci_xmit,
	.omci_verify	= econet_gpon_omci_verify,
};

static void gpon_works_init(struct econet_gpon *gpon)
{
	unsigned int id;

	pon_delayed_work_init(&gpon->restart_work, gpon_restart_work);
	pon_delayed_work_init(&gpon->gtc_work, gpon_gtc_work);
	pon_work_init(&gpon->report_work, gpon_report_work);
	pon_work_init(&gpon->irq_work, gpon_irq_work);

	for (id = 0; id < ECONET_GPON_NUM_TIMERS; id++) {
		gpon->timers[id].gpon = gpon;
		gpon->timers[id].id = id;
		pon_delayed_work_init(&gpon->timers[id].dwork,
				      gpon_timer_work);
	}
}

static void gpon_works_shutdown(struct econet_gpon *gpon)
{
	unsigned int id;

	pon_delayed_work_shutdown(&gpon->restart_work);
	pon_delayed_work_shutdown(&gpon->gtc_work);

	for (id = 0; id < ECONET_GPON_NUM_TIMERS; id++)
		pon_delayed_work_shutdown(&gpon->timers[id].dwork);
}

static int gpon_dev_register(struct econet_gpon *gpon)
{
	struct pon_dev *pdev;
	int ret;

	pdev = pon_dev_create(gpon->netdev, gpon->dev, &econet_gpon_ops,
			      &econet_gpon_caps, PON_MODE_GPON, gpon);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	ret = pon_dev_pcs_attach(pdev, gpon->pcs);
	if (ret) {
		pon_dev_unregister(pdev);
		pon_dev_put(pdev);
		return ret;
	}

	WRITE_ONCE(gpon->pdev, pdev);

	return 0;
}

static void gpon_dev_unregister(struct econet_gpon *gpon)
{
	pon_dev_unregister(gpon->pdev);
	pon_dev_pcs_detach(gpon->pdev);
}

static void gpon_dev_release(struct econet_gpon *gpon)
{
	struct pon_dev *pdev = gpon->pdev;

	gpon_works_shutdown(gpon);
	econet_gpon_net_destroy(gpon);
	WRITE_ONCE(gpon->pdev, NULL);
	pon_dev_put(pdev);
	econet_gpon_tables_exit(gpon);
}

static int gpon_irqs_request(struct econet_gpon *gpon)
{
	struct device *dev = gpon->dev;
	int ret;

	ret = devm_request_irq(dev, gpon->irq, gpon_irq, 0,
			       ECONET_GPON_DRV_NAME, gpon);
	if (ret)
		return ret;

	regmap_write_bits(gpon->scu, GPON_SCU_DYING_GASP,
			  GPON_SCU_DYING_GASP_STATUS,
			  GPON_SCU_DYING_GASP_STATUS);

	return devm_request_irq(dev, gpon->gasp_irq, gpon_gasp_irq, 0,
				ECONET_GPON_DRV_NAME "-gasp", gpon);
}

static void gpon_irqs_free(struct econet_gpon *gpon)
{
	devm_free_irq(gpon->dev, gpon->gasp_irq, gpon);
	devm_free_irq(gpon->dev, gpon->irq, gpon);
}

static void gpon_phy_exit(void *phy)
{
	phy_exit(phy);
}

static int gpon_phy_get(struct econet_gpon *gpon)
{
	struct device *dev = gpon->dev;
	int ret;

	gpon->phy = devm_phy_get(dev, NULL);
	if (IS_ERR(gpon->phy))
		return dev_err_probe(dev, PTR_ERR(gpon->phy), "no PON PHY\n");

	gpon->pcs = pon_pcs_lookup(dev, gpon->phy);
	if (IS_ERR(gpon->pcs))
		return dev_err_probe(dev, PTR_ERR(gpon->pcs),
				     "the PHY has no PON PCS\n");

	ret = phy_init(gpon->phy);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, gpon_phy_exit, gpon->phy);
	if (ret)
		return ret;

	return pon_phy_mode_set(gpon->phy, PON_MODE_GPON);
}

static int gpon_mac_irq_get(struct platform_device *pdev,
			    struct econet_gpon *gpon)
{
	struct device *eth;

	gpon->irq = platform_get_irq_byname(pdev, "mac");
	if (gpon->irq < 0)
		return gpon->irq;

	eth = econet_qdma_pon_irq_dev(gpon->irq);
	if (IS_ERR(eth))
		return dev_err_probe(gpon->dev, PTR_ERR(eth),
				     "the MAC interrupt is not from the Ethernet device\n");

	if (!device_link_add(gpon->dev, eth, DL_FLAG_AUTOREMOVE_CONSUMER))
		return dev_err_probe(gpon->dev, -EINVAL,
				     "no device link to the Ethernet device\n");

	return 0;
}

static int gpon_resources_get(struct platform_device *pdev,
			      struct econet_gpon *gpon)
{
	struct device *dev = gpon->dev;
	int ret;

	gpon->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(gpon->base))
		return PTR_ERR(gpon->base);

	ret = gpon_mac_irq_get(pdev, gpon);
	if (ret)
		return ret;

	gpon->gasp_irq = platform_get_irq_byname(pdev, "dying-gasp");
	if (gpon->gasp_irq < 0)
		return gpon->gasp_irq;

	gpon->scu = syscon_regmap_lookup_by_phandle(dev->of_node,
						    "econet,scu");
	if (IS_ERR(gpon->scu))
		return dev_err_probe(dev, PTR_ERR(gpon->scu),
				     "no econet,scu syscon\n");

	gpon->rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(gpon->rst))
		return dev_err_probe(dev, PTR_ERR(gpon->rst),
				     "no MAC reset\n");

	return reset_control_deassert(gpon->rst);
}

static int econet_gpon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct econet_gpon *gpon;
	int ret;

	gpon = devm_kzalloc(dev, sizeof(*gpon), GFP_KERNEL);
	if (!gpon)
		return -ENOMEM;

	gpon->dev = dev;
	spin_lock_init(&gpon->tx_lock);
	INIT_KFIFO(gpon->rx_fifo);
	platform_set_drvdata(pdev, gpon);

	ret = gpon_resources_get(pdev, gpon);
	if (ret)
		return ret;

	ret = gpon_phy_get(gpon);
	if (ret)
		return ret;

	gpon_wan_mode_set(gpon);
	econet_gpon_hw_irq_mask(gpon);
	econet_gpon_ploam_init(gpon);
	econet_gpon_tables_init(gpon);
	gpon_works_init(gpon);

	ret = gpon_irqs_request(gpon);
	if (ret)
		goto err_tables;

	ret = econet_gpon_net_create(gpon);
	if (ret)
		goto err_irqs;

	ret = gpon_dev_register(gpon);
	if (ret)
		goto err_net;

	pon_work_queue(gpon->pdev, &gpon->report_work);

	return 0;

err_net:
	econet_gpon_net_destroy(gpon);
err_irqs:
	gpon_irqs_free(gpon);
err_tables:
	econet_gpon_tables_exit(gpon);

	return ret;
}

static void econet_gpon_remove(struct platform_device *pdev)
{
	struct econet_gpon *gpon = platform_get_drvdata(pdev);

	gpon_dev_unregister(gpon);
	gpon_irqs_free(gpon);
	gpon_dev_release(gpon);
}

static const struct of_device_id econet_gpon_of_match[] = {
	{ .compatible = "econet,en751221-gpon" },
	{ }
};
MODULE_DEVICE_TABLE(of, econet_gpon_of_match);

static struct platform_driver econet_gpon_driver = {
	.probe	= econet_gpon_probe,
	.remove	= econet_gpon_remove,
	.driver	= {
		.name		= ECONET_GPON_DRV_NAME,
		.of_match_table	= econet_gpon_of_match,
	},
};
module_platform_driver(econet_gpon_driver);

MODULE_AUTHOR("John Crispin <john@phrozen.org>");
MODULE_DESCRIPTION("EcoNet EN751221 GPON MAC driver");
MODULE_LICENSE("GPL");
