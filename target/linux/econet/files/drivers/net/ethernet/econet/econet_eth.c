// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_eth.c in Linux for the probe; hardware facts from
 * https://github.com/cjdelisle/econet_eth
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "econet_eth.h"
#include "econet_ppe.h"

#define ECONET_RESET_DELAY_MS		100

#define ECONET_GSW_CPU_PORT		6
#define ECONET_GSW_GDM_PORT		5
#define ECONET_GSW_FLOOD_ALL		0xff
#define ECONET_GSW_IFG_64BIT		2
#define ECONET_GSW_GFCCR0_FIELD1	0x30
#define ECONET_GSW_GFCCR0_FIELD0	0x20

#define ECONET_GSW_PMCR_FIXED_LINK	\
	(GSW_PMCR_MAC_MODE_MASK | GSW_PMCR_FORCE_MODE_MASK | \
	 GSW_PMCR_TX_EN_MASK | GSW_PMCR_RX_EN_MASK | \
	 GSW_PMCR_BACKOFF_EN_MASK | GSW_PMCR_BACKPR_EN_MASK | \
	 GSW_PMCR_FORCE_SPEED_1000_MASK | GSW_PMCR_FORCE_FDX_MASK | \
	 GSW_PMCR_FORCE_LNK_MASK | \
	 FIELD_PREP(GSW_PMCR_IFG_XMIT_MASK, ECONET_GSW_IFG_64BIT))

#define ECONET_GSW_MFC_UNMANAGED	\
	(FIELD_PREP(GSW_MFC_BC_FFP_MASK, ECONET_GSW_FLOOD_ALL) | \
	 FIELD_PREP(GSW_MFC_UNM_FFP_MASK, ECONET_GSW_FLOOD_ALL) | \
	 FIELD_PREP(GSW_MFC_UNU_FFP_MASK, ECONET_GSW_FLOOD_ALL) | \
	 GSW_MFC_CPU_EN_MASK | \
	 FIELD_PREP(GSW_MFC_CPU_PORT_MASK, ECONET_GSW_CPU_PORT))

#define ECONET_GSW_GFCCR0_BUFFER_MASK	\
	(GSW_GFCCR0_FIELD1_MASK | GSW_GFCCR0_FIELD0_MASK)

#define ECONET_GSW_GFCCR0_BUFFER	\
	(FIELD_PREP(GSW_GFCCR0_FIELD1_MASK, ECONET_GSW_GFCCR0_FIELD1) | \
	 FIELD_PREP(GSW_GFCCR0_FIELD0_MASK, ECONET_GSW_GFCCR0_FIELD0))

static const char * const econet_reset_names[ECONET_NUM_RESETS] = {
	"fe", "qdma0", "qdma1", "gsw",
};

static int econet_hw_reset(struct econet_eth *eth)
{
	int err;

	err = reset_control_bulk_assert(eth->num_rsts, eth->rsts);
	if (err)
		return err;

	msleep(ECONET_RESET_DELAY_MS);
	err = reset_control_bulk_deassert(eth->num_rsts, eth->rsts);
	if (err)
		return err;

	msleep(ECONET_RESET_DELAY_MS);

	return 0;
}

static void econet_gsw_init(struct econet_eth *eth)
{
	if (!eth->gsw)
		return;

	econet_wr(eth->gsw, REG_GSW_PMCR(ECONET_GSW_GDM_PORT),
		  ECONET_GSW_PMCR_FIXED_LINK);
	econet_wr(eth->gsw, REG_GSW_PMCR(ECONET_GSW_CPU_PORT),
		  ECONET_GSW_PMCR_FIXED_LINK);
	econet_wr(eth->gsw, REG_GSW_MFC, ECONET_GSW_MFC_UNMANAGED);
	econet_rmw(eth->gsw, REG_GSW_GFCCR0, ECONET_GSW_GFCCR0_BUFFER_MASK,
		   ECONET_GSW_GFCCR0_BUFFER);
}

static void econet_hw_cleanup(struct econet_eth *eth)
{
	int i;

	reset_control_bulk_assert(ECONET_NUM_QDMA,
				  &eth->rsts[ECONET_RESET_QDMA]);

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		econet_qdma_cleanup(&eth->qdma[i]);
}

static int econet_hw_init(struct platform_device *pdev,
			  struct econet_eth *eth)
{
	int err, irq, i;

	err = econet_hw_reset(eth);
	if (err)
		return err;

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		irq = platform_get_irq(pdev, i);
		if (irq < 0)
			return irq;

		err = econet_qdma_init(eth, &eth->qdma[i], irq);
		if (err)
			return err;
	}

	econet_gsw_init(eth);

	return 0;
}

static int econet_ports_alloc(struct econet_eth *eth)
{
	int err;

	for_each_available_child_of_node_scoped(eth->dev->of_node, np) {
		if (!of_device_is_compatible(np, "econet,eth-mac"))
			continue;

		err = econet_port_alloc(eth, np);
		if (err)
			return err;
	}

	return 0;
}

static void econet_ports_unregister(struct econet_eth *eth)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++)
		if (eth->ports[i])
			econet_port_unregister(eth->ports[i]);
}

static int econet_ports_register(struct econet_eth *eth)
{
	int err, i;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		if (!eth->ports[i])
			continue;

		err = econet_port_register(eth->ports[i]);
		if (err)
			return err;
	}

	return 0;
}

static int econet_resources_get(struct platform_device *pdev,
				struct econet_eth *eth)
{
	struct resource *res;
	int i;

	eth->regs = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(eth->regs))
		return PTR_ERR(eth->regs);

	if (resource_size(res) < ECONET_GSW_BASE)
		return -EINVAL;

	eth->num_rsts = ECONET_NUM_FE_RESETS;
	if (resource_size(res) >= ECONET_REG_SIZE) {
		eth->gsw = eth->regs + ECONET_GSW_BASE;
		eth->num_rsts = ECONET_NUM_RESETS;
	}

	eth->scu = syscon_regmap_lookup_by_phandle(eth->dev->of_node,
						   "econet,scu");
	if (IS_ERR(eth->scu))
		return PTR_ERR(eth->scu);

	for (i = 0; i < eth->num_rsts; i++)
		eth->rsts[i].id = econet_reset_names[i];

	return devm_reset_control_bulk_get_exclusive(eth->dev, eth->num_rsts,
						     eth->rsts);
}

static void econet_debugfs_init(struct econet_eth *eth)
{
	eth->debugfs = debugfs_create_dir(KBUILD_MODNAME, NULL);
	econet_ppe_debugfs_init(eth->ppe, eth->debugfs);
}

static int econet_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct econet_eth *eth;
	int err;

	eth = devm_kzalloc(dev, sizeof(*eth), GFP_KERNEL);
	if (!eth)
		return -ENOMEM;

	eth->dev = dev;
	platform_set_drvdata(pdev, eth);

	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (err)
		return err;

	err = econet_resources_get(pdev, eth);
	if (err)
		return dev_err_probe(dev, err, "failed to get resources\n");

	eth->napi_dev = alloc_netdev_dummy(0);
	if (!eth->napi_dev)
		return -ENOMEM;

	eth->napi_dev->threaded = true;
	strscpy(eth->napi_dev->name, "econet_eth",
		sizeof(eth->napi_dev->name));

	err = econet_ports_alloc(eth);
	if (err)
		goto err_cleanup;

	err = econet_hw_init(pdev, eth);
	if (err)
		goto err_cleanup;

	err = econet_ppe_init(eth);
	if (err)
		goto err_cleanup;

	err = econet_ports_register(eth);
	if (err)
		goto err_unregister;

	econet_debugfs_init(eth);

	return 0;

err_unregister:
	econet_ports_unregister(eth);
	econet_ppe_deinit(eth);
err_cleanup:
	econet_hw_cleanup(eth);
	free_netdev(eth->napi_dev);

	return dev_err_probe(dev, err, "failed to probe\n");
}

static void econet_remove(struct platform_device *pdev)
{
	struct econet_eth *eth = platform_get_drvdata(pdev);

	debugfs_remove(eth->debugfs);
	econet_ports_unregister(eth);
	econet_ppe_deinit(eth);
	econet_hw_cleanup(eth);
	free_netdev(eth->napi_dev);
}

static const struct of_device_id econet_of_match[] = {
	{ .compatible = "econet,en751221-eth" },
	{ }
};
MODULE_DEVICE_TABLE(of, econet_of_match);

static struct platform_driver econet_driver = {
	.probe	= econet_probe,
	.remove	= econet_remove,
	.driver	= {
		.name		= KBUILD_MODNAME,
		.of_match_table	= econet_of_match,
	},
};
module_platform_driver(econet_driver);

MODULE_AUTHOR("John Crispin <john@phrozen.org>");
MODULE_DESCRIPTION("EcoNet EN751221 Ethernet driver");
MODULE_LICENSE("GPL");
