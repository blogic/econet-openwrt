// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <net/pon.h>

#include "airoha_pon.h"

#define NET_MTU_MIN		68
#define NET_MTU_MAX		9198
#define NET_MTU_DEFAULT	2000

/**
 * net_open() - open the data network device
 * @dev: the data network device
 *
 * Implements ndo_open. net/pon owns the data netdev's carrier and keys it on
 * the activation state and the GEM ports, so open and close leave it alone;
 * otherwise an ifdown would drop it and an ifup would not bring it back.
 *
 * Context: Called with rtnl held.
 * Return: 0.
 */
static int net_open(struct net_device *dev)
{
	netif_start_queue(dev);
	return 0;
}

/**
 * net_stop() - close the data network device
 * @dev: the data network device
 *
 * Implements ndo_stop. Leaves the carrier to net/pon, as net_open() does.
 *
 * Context: Called with rtnl held.
 * Return: 0.
 */
static int net_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	return 0;
}

/**
 * net_tx_allowed() - test whether the ONU may send data upstream
 * @pon: the PON MAC
 *
 * The ONU may only transmit once it is ranged, in the Operation state O5.
 * See ITU-T G.9807.1 Table C.12.1. The activation engine writes both
 * fields under the instance lock, which the transmit path does not take.
 *
 * Context: The transmit path.
 * Return: true while the link is up and the ONU is in O5.
 */
static bool net_tx_allowed(struct airoha_pon *pon)
{
	return READ_ONCE(pon->onu.link_status) == AIROHA_PON_LINK_UP &&
	       READ_ONCE(pon->onu.state) == AIROHA_PON_STATE_O5;
}

/**
 * net_tx_info_fill() - build the conduit descriptor data of a data frame
 * @pon: the PON MAC
 * @skb: the frame
 * @gem_id: the GEM port the frame goes out on
 * @info: filled with the GEM port, the channel and the queue
 * @tcont_index: filled with the T-CONT index the GEM port rides, or NULL
 *
 * What the conduit needs for a data frame on one GEM port: the GEM tables
 * give the T-CONT channel the GEM rides; the frame's priority picks the
 * queue within it, as it does on the ethernet ports of the same QDMA.
 *
 * Context: The transmit path.
 * Return: 0, -ENOENT when the GEM port is gone, or -ENOLINK while it has no
 * upstream channel, is downstream only or carries the OMCC.
 */
static int net_tx_info_fill(struct airoha_pon *pon, const struct sk_buff *skb,
			    u16 gem_id, struct pon_tx_info *info,
			    u16 *tcont_index)
{
	struct airoha_pon_gem_tx gem;
	u8 ch;

	if (airoha_pon_gem_tx_get(pon, gem_id, &gem))
		return -ENOENT;
	ch = gem.channel;

	if (ch == AIROHA_PON_MULTICAST_CHANNEL ||
	    ch == AIROHA_PON_UNKNOWN_CHANNEL ||
	    READ_ONCE(pon->gem.alloc_id[ch]) == AIROHA_PON_ALLOC_UNASSIGNED ||
	    gem.omcc)
		return -ENOLINK;

	info->gem_id = gem_id;
	info->channel = ch;
	info->queue = skb->priority % AIROHA_PON_NUM_QOS_QUEUES;
	info->oam = false;
	if (tcont_index)
		*tcont_index = gem.tcont_index;

	return 0;
}

/**
 * net_send() - pad a data frame and hand it to the conduit
 * @pdev: the net/pon device
 * @skb: the frame, consumed whatever this returns
 * @info: the conduit descriptor data
 *
 * Pads to the Ethernet minimum and hands the frame to the conduit.
 *
 * Context: The transmit path.
 * Return: 0, -ENOMEM when the padding fails, or what pon_conduit_xmit()
 * returns.
 */
static int net_send(struct pon_dev *pdev, struct sk_buff *skb,
		    const struct pon_tx_info *info)
{
	if (skb_put_padto(skb, ETH_ZLEN))
		return -ENOMEM;

	return pon_conduit_xmit(pdev, skb, info);
}

/**
 * airoha_pon_net_gem_xmit() - send one frame on a named GEM port
 * @pdev: the net/pon device the GEM network device belongs to
 * @gem_id: the GEM port to send it on
 * @skb: the frame, consumed whatever this returns
 *
 * The 802.1p mapper of net/pon picks the GEM port for the data interface;
 * this is for a GEM or a gem-mapper network device, which names it.
 *
 * Context: ndo_start_xmit of a GEM network device, without the instance
 * lock.
 * Return: 0, -ENETDOWN outside O5, -EIO when the GEM port has no upstream
 * channel, or what net_send() returns.
 */
int airoha_pon_net_gem_xmit(struct pon_dev *pdev, u16 gem_id,
			    struct sk_buff *skb)
{
	struct airoha_pon *pon = pdev->drv_priv;
	struct pon_tx_info info;

	if (!net_tx_allowed(pon)) {
		dev_kfree_skb_any(skb);
		return -ENETDOWN;
	}

	if (net_tx_info_fill(pon, skb, gem_id, &info, NULL)) {
		dev_kfree_skb_any(skb);
		return -EIO;
	}

	return net_send(pdev, skb, &info);
}

/**
 * net_tcont_queue() - the transmit queue of a T-CONT
 * @dev: the data network device
 * @tcont_index: the T-CONT index
 *
 * The data interface has one transmit queue per T-CONT index, so that the
 * qdisc on a queue is the scheduler of that T-CONT.
 *
 * Return: @tcont_index, or 0 when the interface has no such queue.
 */
static u16 net_tcont_queue(const struct net_device *dev, u16 tcont_index)
{
	return tcont_index < dev->real_num_tx_queues ? tcont_index : 0;
}

/**
 * net_select_queue() - pick the transmit queue of a data frame
 * @dev: the data network device
 * @skb: the frame
 * @sb_dev: the subordinate device, unused
 *
 * Implements ndo_select_queue. The frame's GEM port, as the 802.1p mapper
 * of net/pon picks it, names the T-CONT.
 *
 * Context: The transmit path.
 * Return: the queue of the T-CONT of the frame's GEM port, or 0 when the
 * frame maps to none.
 */
static u16 net_select_queue(struct net_device *dev, struct sk_buff *skb,
			    struct net_device *sb_dev)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);
	struct airoha_pon_gem_tx gem;
	u16 gem_id;

	if (!pdev || pon_dev_map_gem(pdev, skb, &gem_id))
		return 0;

	if (airoha_pon_gem_tx_get(priv->pon, gem_id, &gem))
		return 0;

	return net_tcont_queue(dev, gem.tcont_index);
}

/**
 * net_xmit() - send one frame of the data interface
 * @skb: the frame
 * @dev: the data network device
 *
 * Implements ndo_start_xmit. The 802.1p mapper of net/pon picks the GEM
 * port. A frame that cannot go out is dropped and counted. So is a frame
 * whose GEM port rides another T-CONT than the queue the frame waited in:
 * a tc action between the queue selection and the transmission changed
 * its P-bit, and the scheduler of one T-CONT must not send for another.
 *
 * Context: The transmit path.
 * Return: NETDEV_TX_OK, always.
 */
static netdev_tx_t net_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct airoha_pon *pon = priv->pon;
	struct pon_dev *pdev = READ_ONCE(pon->pdev);
	struct pon_tx_info info;
	u16 gem_id, tcont_index;
	unsigned int len;

	if (!pdev || !net_tx_allowed(pon)) {
		dev_kfree_skb_any(skb);
		goto drop;
	}

	if (pon_dev_map_gem(pdev, skb, &gem_id) ||
	    net_tx_info_fill(pon, skb, gem_id, &info, &tcont_index) ||
	    net_tcont_queue(dev, tcont_index) != skb_get_queue_mapping(skb)) {
		dev_kfree_skb_any(skb);
		goto drop;
	}

	len = skb->len;
	if (net_send(pdev, skb, &info))
		goto drop;

	dev_sw_netstats_tx_add(dev, 1, len);
	return NETDEV_TX_OK;

drop:
	DEV_STATS_INC(dev, tx_dropped);
	return NETDEV_TX_OK;
}

/**
 * net_set_macaddr() - change the address of the data interface
 * @dev: the data network device
 * @new_addr: the new address, a struct sockaddr
 *
 * Implements ndo_set_mac_address. The conduit recognizes the ONU's frames by
 * the data interface's address, so a change here is a change on the conduit
 * first.
 *
 * Context: Called with rtnl held.
 * Return: 0, or what eth_prepare_mac_addr_change() or
 * pon_conduit_addr_set() returns.
 */
static int net_set_macaddr(struct net_device *dev, void *new_addr)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);
	struct sockaddr *addr = new_addr;
	int ret;

	ret = eth_prepare_mac_addr_change(dev, new_addr);
	if (ret)
		return ret;

	if (pdev) {
		ret = pon_conduit_addr_set(pdev, addr->sa_data);
		if (ret)
			return ret;
	}

	eth_hw_addr_set(dev, addr->sa_data);
	return 0;
}

/**
 * net_change_mtu() - change the MTU of the data interface
 * @dev: the data network device
 * @mtu: the new MTU
 *
 * Implements ndo_change_mtu. The conduit carries the frames of every PON
 * network device, so it must take the new MTU first.
 *
 * Context: Called with rtnl held.
 * Return: 0, or what pon_conduit_mtu_set() returns.
 */
static int net_change_mtu(struct net_device *dev, int mtu)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);
	int ret;

	if (pdev) {
		ret = pon_conduit_mtu_set(pdev, dev, mtu);
		if (ret)
			return ret;
	}

	WRITE_ONCE(dev->mtu, mtu);

	return 0;
}

/**
 * net_setup_tc() - offload tc configuration of the data interface
 * @dev: the data network device
 * @type: what tc is setting up
 * @type_data: the offload parameters
 *
 * Implements ndo_setup_tc. net/pon takes it: transmit queue N carries T-CONT
 * index N, so an ETS qdisc there is the scheduler of that T-CONT's queues.
 *
 * Context: Called with rtnl held.
 * Return: what pon_dev_setup_tc() returns, or -EOPNOTSUPP before the
 * device is registered with net/pon.
 */
static int net_setup_tc(struct net_device *dev, enum tc_setup_type type,
			void *type_data)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);

	if (!pdev)
		return -EOPNOTSUPP;

	return pon_dev_setup_tc(pdev, type, type_data);
}

/**
 * net_get_fec_stats() - report the downstream FEC counters to ethtool
 * @dev: the data network device
 * @fec_stats: filled by net/pon
 * @hist: the FEC histogram, not kept
 *
 * Implements the get_fec_stats op of struct ethtool_ops.
 *
 * Context: Called with rtnl held.
 */
static void net_get_fec_stats(struct net_device *dev,
			      struct ethtool_fec_stats *fec_stats,
			      struct ethtool_fec_hist *hist)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);

	if (pdev)
		pon_dev_fec_stats(pdev, fec_stats);
}

/**
 * net_get_fecparam() - report the FEC mode to ethtool
 * @dev: the data network device
 * @fec: filled by net/pon
 *
 * Implements the get_fecparam op of struct ethtool_ops.
 *
 * Context: Called with rtnl held.
 * Return: what pon_dev_fec_param() returns, or -ENODEV before the device is
 * registered with net/pon.
 */
static int net_get_fecparam(struct net_device *dev,
			    struct ethtool_fecparam *fec)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);
	struct pon_dev *pdev = READ_ONCE(priv->pon->pdev);

	if (!pdev)
		return -ENODEV;

	return pon_dev_fec_param(pdev, fec);
}

static void net_get_stats64(struct net_device *dev,
			    struct rtnl_link_stats64 *stats)
{
	struct airoha_pon_net_priv *priv = netdev_priv(dev);

	dev_get_tstats64(dev, stats);
	stats->rx_crc_errors = airoha_pon_tc_fcs_errors(priv->pon);
	stats->rx_errors += stats->rx_crc_errors;
}

static const struct ethtool_ops net_ethtool_ops = {
	.get_fecparam		= net_get_fecparam,
	.get_fec_stats		= net_get_fec_stats,
};

static const struct net_device_ops net_ndo = {
	.ndo_open		= net_open,
	.ndo_stop		= net_stop,
	.ndo_start_xmit		= net_xmit,
	.ndo_select_queue	= net_select_queue,
	.ndo_change_mtu		= net_change_mtu,
	.ndo_set_mac_address	= net_set_macaddr,
	.ndo_setup_tc		= net_setup_tc,
	.ndo_get_stats64	= net_get_stats64,
};

/**
 * airoha_pon_net_create() - create and register the PON data netdev
 * @pon: the PON MAC
 * @mac: the hardware address
 *
 * The netdev is named from the template pon%d and has one transmit queue per
 * T-CONT. Without a valid @mac it takes a random address, marked as such.
 * The carrier is off from the start: net/pon raises it.
 *
 * Context: Probe. Takes rtnl.
 * Return: 0, -ENOMEM, or what register_netdev() returns.
 */
int airoha_pon_net_create(struct airoha_pon *pon, const u8 *mac)
{
	struct airoha_pon_net_priv *priv;
	struct net_device *dev;
	int ret;

	dev = alloc_netdev_mqs(sizeof(*priv), "pon%d", NET_NAME_ENUM,
			       ether_setup, AIROHA_PON_MAX_TCONT, 1);
	if (!dev)
		return -ENOMEM;

	priv = netdev_priv(dev);
	priv->pon = pon;

	dev->addr_len = ETH_ALEN;
	if (is_valid_ether_addr(mac))
		eth_hw_addr_set(dev, mac);
	else
		eth_hw_addr_random(dev);
	dev->mtu = NET_MTU_DEFAULT;
	dev->min_mtu = NET_MTU_MIN;
	dev->max_mtu = NET_MTU_MAX;
	dev->netdev_ops = &net_ndo;
	dev->ethtool_ops = &net_ethtool_ops;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->netns_immutable = true;
	dev->hw_features = AIROHA_PON_HW_FEATURES;
	dev->features |= dev->hw_features;
	dev->vlan_features = dev->hw_features;

	SET_NETDEV_DEV(dev, pon->dev);
	netif_carrier_off(dev);

	ret = register_netdev(dev);
	if (ret) {
		free_netdev(dev);
		return ret;
	}

	pon->netdev = dev;
	return 0;
}

/**
 * airoha_pon_net_destroy() - unregister and free the PON data netdev
 * @pon: the PON MAC
 *
 * Context: Probe failure or removal. Takes rtnl.
 */
void airoha_pon_net_destroy(struct airoha_pon *pon)
{
	struct net_device *dev = pon->netdev;

	if (!dev)
		return;

	pon->netdev = NULL;
	unregister_netdev(dev);
	free_netdev(dev);
}
