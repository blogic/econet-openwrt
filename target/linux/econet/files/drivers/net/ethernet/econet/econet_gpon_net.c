// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <linux/of_net.h>
#include <linux/skbuff.h>
#include <net/pon.h>

#include "econet_eth.h"
#include "econet_gpon.h"

#define GPON_OMCI_DEV_BASELINE		0x0a
#define GPON_OMCI_DEV_EXTENDED		0x0b
#define GPON_OMCI_BASELINE_LEN		44
#define GPON_OMCI_CRC_SEED		GENMASK(31, 0)

struct gpon_omci_hdr {
	__be16 tci;
	u8 msg_type;
	u8 dev_id;
	__be32 me_id;
	__be16 content_len;
} __packed;

struct gpon_net_priv {
	struct econet_gpon *gpon;
};

static struct econet_gpon *gpon_net_gpon(struct net_device *dev)
{
	struct gpon_net_priv *priv = netdev_priv(dev);

	return priv->gpon;
}

static int gpon_omci_len_get(const struct sk_buff *skb, unsigned int *len)
{
	const struct gpon_omci_hdr *hdr = (const void *)skb->data;

	if (skb->len < sizeof(*hdr))
		return -EINVAL;

	switch (hdr->dev_id) {
	case GPON_OMCI_DEV_BASELINE:
		*len = GPON_OMCI_BASELINE_LEN;
		return 0;
	case GPON_OMCI_DEV_EXTENDED:
		*len = sizeof(*hdr) + be16_to_cpu(hdr->content_len);
		return 0;
	default:
		return -EINVAL;
	}
}

int econet_gpon_omci_verify(struct pon_dev *pdev, struct sk_buff *skb)
{
	unsigned int len;
	__be32 crc;
	int ret;

	ret = gpon_omci_len_get(skb, &len);
	if (ret)
		return ret;

	if (skb->len == len)
		return 0;

	if (skb->len != len + sizeof(crc))
		return -EINVAL;

	crc = cpu_to_be32(~crc32_be(GPON_OMCI_CRC_SEED, skb->data, len));
	if (memcmp(&crc, skb->data + len, sizeof(crc)))
		return -EBADMSG;

	skb_trim(skb, len);

	return 0;
}

int econet_gpon_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct pon_tx_info info = {
		.gem_id = gpon->omcc_port,
		.oam = true,
	};

	if (gpon->ploam.state != PON_PLOAM_STATE_O5 || !gpon->omcc_on) {
		kfree_skb(skb);
		return -ENETDOWN;
	}

	return econet_gpon_conduit_xmit(gpon, skb, &info);
}

static int gpon_net_open(struct net_device *dev)
{
	netif_tx_start_all_queues(dev);

	return 0;
}

static int gpon_net_stop(struct net_device *dev)
{
	netif_tx_stop_all_queues(dev);

	return 0;
}

static u16 gpon_net_select_queue(struct net_device *dev, struct sk_buff *skb,
				 struct net_device *sb_dev)
{
	struct econet_gpon *gpon = gpon_net_gpon(dev);
	struct pon_dev *pdev = READ_ONCE(gpon->pdev);
	struct pon_tx_info info;
	u16 gem_id, index;

	if (!pdev || pon_dev_map_gem(pdev, skb, &gem_id))
		return 0;

	if (econet_gpon_gem_tx_get(gpon, gem_id, &info, &index))
		return 0;

	if (index >= dev->real_num_tx_queues)
		return 0;

	return index;
}

static netdev_tx_t gpon_net_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct econet_gpon *gpon = gpon_net_gpon(dev);
	struct pon_dev *pdev = READ_ONCE(gpon->pdev);
	unsigned int len = skb->len;
	struct pon_tx_info info;
	u16 gem_id;

	if (!pdev || pon_dev_map_gem(pdev, skb, &gem_id) ||
	    econet_gpon_gem_tx_get(gpon, gem_id, &info, NULL)) {
		dev_kfree_skb_any(skb);
		goto drop;
	}

	if (econet_gpon_conduit_xmit(gpon, skb, &info))
		goto drop;

	dev_sw_netstats_tx_add(dev, 1, len);

	return NETDEV_TX_OK;

drop:
	DEV_STATS_INC(dev, tx_dropped);

	return NETDEV_TX_OK;
}

static void gpon_net_tx_timeout(struct net_device *dev, unsigned int queue)
{
	econet_pon_tx_timeout(gpon_net_gpon(dev)->irq, dev, queue);
}

static int gpon_net_set_mac_address(struct net_device *dev, void *p)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);
	struct sockaddr *addr = p;
	int ret;

	if (!pdev)
		return -ENODEV;

	ret = eth_prepare_mac_addr_change(dev, p);
	if (ret)
		return ret;

	ret = pon_conduit_addr_set(pdev, addr->sa_data);
	if (ret)
		return ret;

	eth_hw_addr_set(dev, addr->sa_data);

	netif_addr_lock_bh(dev);
	econet_pon_uc_set(gpon_net_gpon(dev)->irq, dev->dev_addr, &dev->uc);
	netif_addr_unlock_bh(dev);

	return 0;
}

static void gpon_net_set_rx_mode(struct net_device *dev,
				 struct netdev_hw_addr_list *uc,
				 struct netdev_hw_addr_list *mc)
{
	econet_pon_uc_set(gpon_net_gpon(dev)->irq, dev->dev_addr, uc);
}

static int gpon_net_change_mtu(struct net_device *dev, int mtu)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);
	int ret;

	if (!pdev)
		return -ENODEV;

	ret = pon_conduit_mtu_set(pdev, dev, mtu);
	if (ret)
		return ret;

	WRITE_ONCE(dev->mtu, mtu);

	return 0;
}

static int gpon_net_setup_tc(struct net_device *dev, enum tc_setup_type type,
			     void *type_data)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);

	if (!pdev)
		return -EOPNOTSUPP;

	return pon_dev_setup_tc(pdev, type, type_data);
}

static void gpon_net_get_stats64(struct net_device *dev,
				 struct rtnl_link_stats64 *stats)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);

	dev_get_tstats64(dev, stats);
	if (pdev)
		pon_conduit_stats_add(pdev, stats);
}

static void gpon_net_get_fec_stats(struct net_device *dev,
				   struct ethtool_fec_stats *fec_stats,
				   struct ethtool_fec_hist *hist)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);

	if (pdev)
		pon_dev_fec_stats(pdev, fec_stats);
}

static int gpon_net_get_fecparam(struct net_device *dev,
				 struct ethtool_fecparam *fec)
{
	struct pon_dev *pdev = READ_ONCE(gpon_net_gpon(dev)->pdev);

	if (!pdev)
		return -ENODEV;

	return pon_dev_fec_param(pdev, fec);
}

static const struct ethtool_ops gpon_net_ethtool_ops = {
	.get_fecparam		= gpon_net_get_fecparam,
	.get_fec_stats		= gpon_net_get_fec_stats,
};

static const struct net_device_ops gpon_net_ops = {
	.ndo_open		= gpon_net_open,
	.ndo_stop		= gpon_net_stop,
	.ndo_start_xmit		= gpon_net_xmit,
	.ndo_tx_timeout		= gpon_net_tx_timeout,
	.ndo_select_queue	= gpon_net_select_queue,
	.ndo_change_mtu		= gpon_net_change_mtu,
	.ndo_set_mac_address	= gpon_net_set_mac_address,
	.ndo_set_rx_mode_async	= gpon_net_set_rx_mode,
	.ndo_get_stats64	= gpon_net_get_stats64,
	.ndo_setup_tc		= gpon_net_setup_tc,
};

int econet_gpon_net_create(struct econet_gpon *gpon)
{
	struct gpon_net_priv *priv;
	struct net_device *dev;
	int ret;

	dev = alloc_netdev_mqs(sizeof(*priv), "pon%d", NET_NAME_ENUM,
			       ether_setup, ECONET_GPON_NUM_SLOTS, 1);
	if (!dev)
		return -ENOMEM;

	priv = netdev_priv(dev);
	priv->gpon = gpon;

	ret = of_get_ethdev_address(gpon->dev->of_node, dev);
	if (ret == -EPROBE_DEFER)
		goto err_free;

	if (ret)
		eth_hw_addr_random(dev);

	dev->netdev_ops = &gpon_net_ops;
	dev->ethtool_ops = &gpon_net_ethtool_ops;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->netns_immutable = true;
	dev->max_mtu = ECONET_GPON_MAX_MTU;
	dev->features |= NETIF_F_HW_TC;
	SET_NETDEV_DEV(dev, gpon->dev);
	netif_carrier_off(dev);

	ret = register_netdev(dev);
	if (ret)
		goto err_free;

	gpon->netdev = dev;

	return 0;

err_free:
	free_netdev(dev);

	return ret;
}

void econet_gpon_net_destroy(struct econet_gpon *gpon)
{
	unregister_netdev(gpon->netdev);
	free_netdev(gpon->netdev);
}
