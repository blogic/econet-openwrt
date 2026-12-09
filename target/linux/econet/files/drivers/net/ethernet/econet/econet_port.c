// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_eth.c in Linux for the statistics; hardware facts from
 * https://github.com/cjdelisle/econet_eth
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/property.h>
#include <net/dsa.h>
#include <net/netdev_queues.h>
#include <net/pkt_cls.h>

#include "econet_eth.h"
#include "econet_ppe.h"

#define ECONET_GDM_SHORT_LEN		60
#define ECONET_WATCHDOG_TIMEOUT		(5 * HZ)

#define ECONET_GDM2_FWD_RX_MASK		\
	(GDM_DROP_RUNT_MASK | GDM_DROP_CRC_MASK | GDM_STRIP_CRC_MASK)
#define ECONET_GDM_MAC_LSB_MASK		\
	(GDM_MAC_BYTE2_MASK | GDM_MAC_BYTE3_MASK | \
	 GDM_MAC_BYTE4_MASK | GDM_MAC_BYTE5_MASK)
#define ECONET_GDM_MAC_MSB_MASK		\
	(GDM_MAC_BYTE0_MASK | GDM_MAC_BYTE1_MASK)

static void econet_port_mac_set(struct econet_port *port, const u8 *addr)
{
	void __iomem *gsw = port->eth->gsw;
	u32 lsb = FIELD_PREP(GDM_MAC_BYTE2_MASK, addr[2]) |
		  FIELD_PREP(GDM_MAC_BYTE3_MASK, addr[3]) |
		  FIELD_PREP(GDM_MAC_BYTE4_MASK, addr[4]) |
		  FIELD_PREP(GDM_MAC_BYTE5_MASK, addr[5]);
	u32 msb = FIELD_PREP(GDM_MAC_BYTE0_MASK, addr[0]) |
		  FIELD_PREP(GDM_MAC_BYTE1_MASK, addr[1]);

	econet_rmw(port->regs, REG_GDM_MAC_LSB, ECONET_GDM_MAC_LSB_MASK, lsb);
	econet_rmw(port->regs, REG_GDM_MAC_MSB, ECONET_GDM_MAC_MSB_MASK, msb);

	if (econet_port_is_gdm2(port) || !gsw)
		return;

	econet_wr(gsw, REG_GSW_MAC_LSB, lsb);
	econet_wr(gsw, REG_GSW_MAC_MSB, msb);
}

/**
 * econet_port_uc_set() - match further unicast addresses as the port's own
 * @port:	the port
 * @addr:	the address of the port
 * @uc:		the further addresses
 *
 * The hardware holds one address and a compare mask for its last byte. An
 * address that differs from @addr in another byte is not matched. The mask can
 * match more addresses than @uc holds.
 *
 * Context: Called with rtnl held.
 */
void econet_port_uc_set(struct econet_port *port, const u8 *addr,
			const struct netdev_hw_addr_list *uc)
{
	const struct netdev_hw_addr *ha;
	u8 cmp = U8_MAX;

	netdev_hw_addr_list_for_each(ha, uc) {
		if (!memcmp(ha->addr, addr, ETH_ALEN - 1))
			cmp &= ~(ha->addr[ETH_ALEN - 1] ^ addr[ETH_ALEN - 1]);
	}

	econet_rmw(port->regs, REG_GDM_MAC_MSB, GDM_MAC_BYTE5_CMP_MASK,
		   FIELD_PREP(GDM_MAC_BYTE5_CMP_MASK, cmp));
}

static void econet_port_len_set(struct econet_port *port, unsigned int mtu)
{
	econet_rmw(port->regs, REG_GDM_LEN_CFG,
		   GDM_LONG_LEN_MASK | GDM_SHORT_LEN_MASK,
		   FIELD_PREP(GDM_LONG_LEN_MASK,
			      mtu + ECONET_FRAME_OVERHEAD) |
		   FIELD_PREP(GDM_SHORT_LEN_MASK, ECONET_GDM_SHORT_LEN));
}

static int econet_port_init(struct net_device *netdev)
{
	struct econet_port *port = netdev_priv(netdev);
	u32 fport = ECONET_FPORT_QDMA0_CPU;
	u32 fwd = GDM_DROP_OVERSIZE_MASK;

	if (econet_port_is_gdm2(port)) {
		fport = ECONET_FPORT_QDMA1_CPU;
		fwd |= ECONET_GDM2_FWD_RX_MASK;
	}

	econet_port_mac_set(port, netdev->dev_addr);
	econet_rmw(port->regs, REG_GDM_FWD_CFG, ECONET_GDM_FPORT_MASK,
		   fwd | econet_gdm_fport(fport));
	port->vlan_check = econet_rr(port->regs, REG_GDM_VLAN_CHECK);

	return 0;
}

static bool econet_port_has_dsa_user(struct econet_port *port)
{
	struct net_device *upper;
	struct list_head *iter;
	bool found = false;

	rcu_read_lock();
	netdev_for_each_upper_dev_rcu(port->netdev, upper, iter) {
		found = dsa_user_dev_check(upper);
		if (found)
			break;
	}
	rcu_read_unlock();

	return found;
}

static int econet_port_user_link_update(struct econet_port *port,
					struct net_device *dev)
{
	struct ethtool_link_ksettings ks;
	struct dsa_port *dp;
	u32 kbps = 0;

	if (!IS_ENABLED(CONFIG_NET_DSA) || econet_port_is_gdm2(port) ||
	    !dsa_user_dev_check(dev))
		return NOTIFY_DONE;

	dp = dsa_port_from_netdev(dev);
	if (IS_ERR(dp) || dsa_port_to_conduit(dp) != port->netdev ||
	    dp->index >= ECONET_LAN_NUM_CHANNELS)
		return NOTIFY_DONE;

	if (netif_running(dev) && netif_carrier_ok(dev) &&
	    !__ethtool_get_link_ksettings(dev, &ks))
		kbps = econet_port_rate_get(ks.base.speed);

	if (econet_qdma_channel_rate_set(port->qdma, dp->index, kbps))
		netdev_warn(dev, "transmit rate of channel %d not set\n",
			    dp->index);

	return NOTIFY_OK;
}

static int econet_port_features_update(struct econet_port *port,
				       struct net_device *dev)
{
	if (dev != port->netdev || econet_port_is_gdm2(port) ||
	    tc_can_offload(dev))
		return NOTIFY_DONE;

	econet_ppe_flow_flush(port->eth->ppe, PON_GEM_ANY);

	return NOTIFY_OK;
}

static int econet_port_netdev_event(struct notifier_block *nb,
				    unsigned long event, void *ptr)
{
	struct econet_port *port = container_of(nb, struct econet_port,
						netdev_nb);
	struct netdev_notifier_changeupper_info *info = ptr;
	u32 check = port->vlan_check;

	if (event == NETDEV_CHANGE || event == NETDEV_DOWN)
		return econet_port_user_link_update(port,
				netdev_notifier_info_to_dev(ptr));

	if (event == NETDEV_FEAT_CHANGE)
		return econet_port_features_update(port,
				netdev_notifier_info_to_dev(ptr));

	if (event != NETDEV_CHANGEUPPER ||
	    netdev_notifier_info_to_dev(ptr) != port->netdev ||
	    econet_port_is_gdm2(port) || !dsa_user_dev_check(info->upper_dev))
		return NOTIFY_DONE;

	if (econet_port_has_dsa_user(port))
		check = GDM_VLAN_CHECK_STAG_MASK;

	econet_wr(port->regs, REG_GDM_VLAN_CHECK, check);

	return NOTIFY_OK;
}

static int econet_port_open(struct net_device *netdev)
{
	struct econet_port *port = netdev_priv(netdev);

	econet_port_len_set(port, netdev->mtu);
	econet_pon_open(port);
	econet_qdma_start(port->qdma);
	netif_tx_start_all_queues(netdev);

	if (!econet_port_is_gdm2(port))
		econet_ppe_arm(port->eth->ppe);

	return 0;
}

static int econet_port_stop(struct net_device *netdev)
{
	struct econet_port *port = netdev_priv(netdev);

	if (!econet_port_is_gdm2(port))
		econet_ppe_disarm(port->eth->ppe);

	netif_tx_disable(netdev);
	econet_pon_stop(port);
	econet_qdma_stop(port->qdma);

	return 0;
}

static int econet_port_mac_addr_set(struct net_device *netdev, void *addr)
{
	struct econet_port *port = netdev_priv(netdev);
	int err;

	if (econet_port_is_gdm2(port))
		econet_ppe_pon_hold(port->eth->ppe, true);

	err = eth_mac_addr(netdev, addr);
	if (!err)
		econet_port_mac_set(port, netdev->dev_addr);

	if (econet_port_is_gdm2(port))
		econet_ppe_pon_hold(port->eth->ppe, false);

	return err;
}

static int econet_port_mtu_change(struct net_device *netdev, int mtu)
{
	struct econet_port *port = netdev_priv(netdev);

	econet_port_len_set(port, mtu);
	WRITE_ONCE(netdev->mtu, mtu);
	econet_ppe_mtu_update(port->eth->ppe);

	return 0;
}

static int econet_port_setup_tc(struct net_device *netdev,
				enum tc_setup_type type, void *type_data)
{
	struct econet_port *port = netdev_priv(netdev);

	if (type != TC_SETUP_FT || econet_port_is_gdm2(port))
		return -EOPNOTSUPP;

	return econet_ppe_setup_tc(port->eth->ppe, type_data);
}

static netdev_tx_t econet_port_xmit(struct sk_buff *skb,
				    struct net_device *netdev)
{
	struct econet_port *port = netdev_priv(netdev);
	u16 queue = skb_get_queue_mapping(skb);
	struct netdev_queue *txq;
	int err;

	if (port->pon_conduit || skb_linearize(skb))
		goto drop;

	if (skb_put_padto(skb, ETH_ZLEN)) {
		DEV_STATS_INC(netdev, tx_dropped);
		return NETDEV_TX_OK;
	}

	txq = netdev_get_tx_queue(netdev, queue);
	err = econet_qdma_xmit(port->qdma, ECONET_TX_RING_DATA, skb,
			       econet_port_msg0_get(queue));
	if (err == -EBUSY) {
		netif_txq_try_stop(txq, econet_qdma_tx_free(port->qdma),
				   ECONET_TX_WAKE_THR);
		return NETDEV_TX_BUSY;
	}

	if (err)
		goto drop;

	netif_txq_maybe_stop(txq, econet_qdma_tx_free(port->qdma),
			     ECONET_TX_STOP_THR, ECONET_TX_WAKE_THR);

	return NETDEV_TX_OK;

drop:
	dev_kfree_skb_any(skb);
	DEV_STATS_INC(netdev, tx_dropped);

	return NETDEV_TX_OK;
}

static u16 econet_port_queue_select(struct net_device *netdev,
				    struct sk_buff *skb,
				    struct net_device *sb_dev)
{
	return econet_port_queue_get(skb, netdev_uses_dsa(netdev));
}

static void econet_port_tx_timeout(struct net_device *netdev,
				   unsigned int queue)
{
	struct econet_port *port = netdev_priv(netdev);

	econet_qdma_tx_timeout(port->qdma, netdev, queue);
}

static void econet_port_stats_update(struct econet_port *port)
{
	struct econet_port_stats *stats = &port->stats;
	void __iomem *regs = port->regs;
	u32 err, over;

	spin_lock(&stats->lock);
	u64_stats_update_begin(&stats->syncp);

	err = econet_rr(regs, REG_GDM_RX_ERR_DROP_CNT);
	over = econet_rr(regs, REG_GDM_RX_OVER_DROP_CNT);

	stats->tx_packets += econet_rr(regs, REG_GDM_TX_OK_PKT_CNT);
	stats->tx_bytes += econet_rr(regs, REG_GDM_TX_OK_BYTE_CNT);
	stats->tx_dropped += econet_rr(regs, REG_GDM_TX_DROP_CNT);
	stats->rx_packets += econet_rr(regs, REG_GDM_RX_OK_PKT_CNT);
	stats->rx_bytes += econet_rr(regs, REG_GDM_RX_OK_BYTE_CNT);
	stats->rx_errors += err;
	stats->rx_over_errors += over;

	if (econet_port_is_gdm2(port)) {
		stats->rx_dropped += econet_rr(regs, REG_GDM2_RX_ETH_DROP_CNT);
		stats->multicast += econet_rr(regs, REG_GDM2_RX_ETH_MC_CNT);
		stats->rx_crc_errors +=
			econet_rr(regs, REG_GDM2_RX_ETH_CRC_CNT);
	} else {
		stats->rx_dropped += err + over +
				     econet_rr(regs, REG_GDM_RX_FC_DROP_CNT) +
				     econet_rr(regs, REG_GDM_RX_RC_DROP_CNT);
	}

	econet_wr(regs, REG_GDM_CNT_CLEAR,
		  GDM_CNT_CLEAR_RX_MASK | GDM_CNT_CLEAR_TX_MASK);

	u64_stats_update_end(&stats->syncp);
	spin_unlock(&stats->lock);
}

void econet_port_tx_totals_get(struct econet_port *port,
			       struct econet_tx_totals *totals)
{
	struct econet_port_stats *stats = &port->stats;
	unsigned int start;

	econet_port_stats_update(port);

	do {
		start = u64_stats_fetch_begin(&stats->syncp);
		totals->packets = stats->tx_packets;
		totals->bytes = stats->tx_bytes;
	} while (u64_stats_fetch_retry(&stats->syncp, start));
}

static void econet_port_stats_get(struct net_device *netdev,
				  struct rtnl_link_stats64 *storage)
{
	struct econet_port *port = netdev_priv(netdev);
	struct econet_port_stats *stats = &port->stats;
	unsigned int start;

	econet_port_stats_update(port);

	do {
		start = u64_stats_fetch_begin(&stats->syncp);
		storage->rx_packets = stats->rx_packets;
		storage->tx_packets = stats->tx_packets;
		storage->rx_bytes = stats->rx_bytes;
		storage->tx_bytes = stats->tx_bytes;
		storage->rx_errors = stats->rx_errors;
		storage->rx_dropped = stats->rx_dropped;
		storage->tx_dropped = stats->tx_dropped;
		storage->rx_over_errors = stats->rx_over_errors;
		storage->rx_crc_errors = stats->rx_crc_errors;
		storage->multicast = stats->multicast;
	} while (u64_stats_fetch_retry(&stats->syncp, start));

	storage->rx_dropped += DEV_STATS_READ(netdev, rx_dropped);
	storage->tx_dropped += DEV_STATS_READ(netdev, tx_dropped);
	storage->rx_crc_errors += DEV_STATS_READ(netdev, rx_crc_errors);
	storage->rx_length_errors = DEV_STATS_READ(netdev, rx_length_errors);
}

static const struct net_device_ops econet_netdev_ops = {
	.ndo_init		= econet_port_init,
	.ndo_open		= econet_port_open,
	.ndo_stop		= econet_port_stop,
	.ndo_start_xmit		= econet_port_xmit,
	.ndo_select_queue	= econet_port_queue_select,
	.ndo_tx_timeout		= econet_port_tx_timeout,
	.ndo_get_stats64	= econet_port_stats_get,
	.ndo_set_mac_address	= econet_port_mac_addr_set,
	.ndo_change_mtu		= econet_port_mtu_change,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_setup_tc		= econet_port_setup_tc,
};

static const char econet_port_stats_names[][ETH_GSTRING_LEN] = {
	"tx_restart_limits",
	"tx_close_held",
	"tx_close_held_total",
};

static void econet_port_drvinfo_get(struct net_device *netdev,
				    struct ethtool_drvinfo *info)
{
	struct econet_port *port = netdev_priv(netdev);
	struct device *dev = port->eth->dev;

	strscpy(info->driver, dev->driver->name, sizeof(info->driver));
	strscpy(info->bus_info, dev_name(dev), sizeof(info->bus_info));
}

static int econet_port_stats_count_get(struct net_device *netdev, int set)
{
	if (set != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return ARRAY_SIZE(econet_port_stats_names);
}

static void econet_port_stats_names_get(struct net_device *netdev, u32 set,
					u8 *data)
{
	int i;

	if (set != ETH_SS_STATS)
		return;

	for (i = 0; i < ARRAY_SIZE(econet_port_stats_names); i++)
		ethtool_puts(&data, econet_port_stats_names[i]);
}

static void econet_port_ethtool_stats_get(struct net_device *netdev,
					  struct ethtool_stats *stats,
					  u64 *data)
{
	struct econet_port *port = netdev_priv(netdev);

	data[0] = READ_ONCE(port->qdma->tx_restart_limits);
	data[1] = READ_ONCE(port->qdma->tx_close_held);
	data[2] = READ_ONCE(port->qdma->tx_close_held_total);
}

static const struct ethtool_ops econet_ethtool_ops = {
	.get_drvinfo	= econet_port_drvinfo_get,
	.get_link	= ethtool_op_get_link,
	.get_sset_count	= econet_port_stats_count_get,
	.get_strings	= econet_port_stats_names_get,
	.get_ethtool_stats = econet_port_ethtool_stats_get,
};

void econet_port_rx(struct econet_port *port, struct napi_struct *napi,
		    struct sk_buff *skb, u32 msg0, u32 msg1)
{
	struct net_device *netdev = port->netdev;

	skb->dev = netdev;
	if (econet_pon_rx(port, napi, skb, msg0, msg1))
		return;

	skb->protocol = eth_type_trans(skb, netdev);
	econet_ppe_rx_check(port->eth->ppe, skb, msg1);
	napi_gro_receive(napi, skb);
}

static int econet_port_addr_init(struct econet_port *port,
				 struct device_node *np)
{
	struct net_device *netdev = port->netdev;
	int err;

	err = of_get_ethdev_address(np, netdev);
	if (err == -EPROBE_DEFER)
		return err;

	if (!err)
		return 0;

	eth_hw_addr_random(netdev);
	dev_info(port->eth->dev, "generated random MAC address %pM\n",
		 netdev->dev_addr);

	return 0;
}

int econet_port_alloc(struct econet_eth *eth, struct device_node *np)
{
	struct net_device *netdev;
	struct econet_port *port;
	u32 id;
	int err;

	err = of_property_read_u32(np, "reg", &id);
	if (err)
		return err;

	if (id >= ECONET_NUM_PORTS || eth->ports[id])
		return -EINVAL;

	netdev = devm_alloc_etherdev_mqs(eth->dev, sizeof(*port),
					 ECONET_LAN_NUM_TXQ, 1);
	if (!netdev)
		return -ENOMEM;

	netdev->netdev_ops = &econet_netdev_ops;
	netdev->ethtool_ops = &econet_ethtool_ops;
	netdev->max_mtu = ECONET_MAX_MTU;
	netdev->watchdog_timeo = ECONET_WATCHDOG_TIMEOUT;
	netdev->priv_flags |= IFF_LIVE_ADDR_CHANGE;
	SET_NETDEV_DEV(netdev, eth->dev);
	device_set_node(&netdev->dev, of_fwnode_handle(np));

	port = netdev_priv(netdev);
	u64_stats_init(&port->stats.syncp);
	spin_lock_init(&port->stats.lock);
	spin_lock_init(&port->pon_lock);
	err = devm_mutex_init(eth->dev, &port->pon_channel_lock);
	if (err)
		return err;

	port->netdev = netdev;
	port->eth = eth;
	port->qdma = &eth->qdma[id];
	port->id = id ? ECONET_FPORT_GDM2 : ECONET_FPORT_GDM1;
	port->regs = eth->regs + (id ? ECONET_GDM2_BASE : ECONET_GDM1_BASE);
	port->pon_conduit = IS_ENABLED(CONFIG_PON) && id == ECONET_QDMA_PON &&
			    of_property_present(np, "pon-handle");

	if (!econet_port_is_gdm2(port)) {
		netdev->hw_features |= NETIF_F_HW_TC;
		netdev->features |= NETIF_F_HW_TC;
	}

	err = econet_port_addr_init(port, np);
	if (err)
		return err;

	port->qdma->port = port;
	eth->ports[id] = port;

	return 0;
}

int econet_port_register(struct econet_port *port)
{
	int err;

	port->netdev_nb.notifier_call = econet_port_netdev_event;
	err = register_netdevice_notifier(&port->netdev_nb);
	if (err)
		return err;

	err = register_netdev(port->netdev);
	if (err)
		goto err_notifier;

	err = econet_pon_register(port);
	if (err)
		goto err_netdev;

	return 0;

err_netdev:
	unregister_netdev(port->netdev);
err_notifier:
	unregister_netdevice_notifier(&port->netdev_nb);

	return err;
}

void econet_port_unregister(struct econet_port *port)
{
	if (port->netdev->reg_state != NETREG_REGISTERED)
		return;

	econet_pon_unregister(port);
	unregister_netdev(port->netdev);
	unregister_netdevice_notifier(&port->netdev_nb);
}
