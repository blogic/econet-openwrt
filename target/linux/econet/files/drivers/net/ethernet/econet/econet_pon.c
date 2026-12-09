// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on the GDM2 channel retire of patch 930-386 by Ifran Ali; hardware
 * facts from econet_eth and https://github.com/Sirherobrine23/openwrt
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <net/pkt_cls.h>
#include <net/pon.h>

#include "econet_eth.h"
#include "econet_ppe.h"

#define ECONET_PON_STRICT_FIRST_QUEUE	7
#define ECONET_PON_OMCI_QUEUE		ECONET_PON_STRICT_FIRST_QUEUE
#define ECONET_PON_OMCI_DATA_QUEUE_MAX	6
#define ECONET_PON_CONTROL_QUEUE	7

#define ECONET_PON_GDM_TX_FCS_LEN	0

#define ECONET_PON_RETIRE_CHN_THR	1
#define ECONET_PON_RETIRE_TOTAL_THR	0x40
#define ECONET_PON_RETIRE_SETTLE_US	1000
#define ECONET_PON_RETIRE_TIMEOUT_US	(10 * USEC_PER_MSEC)

#define ECONET_PON_BUF_MANY_CHANNELS	16
#define ECONET_PON_BUF_MANY_CHN_THR	4
#define ECONET_PON_BUF_MANY_TOTAL_THR	0xe0
#define ECONET_PON_BUF_CHN_THR_MAX	0x20
#define ECONET_PON_BUF_TOTAL_THR	0x80

#define ECONET_PON_CHN_RLS_MASK		\
	(GDM_CHN_RLS_CHANNEL_MASK | GDM_CHN_RLS_DONE_MASK | \
	 GDM_CHN_RLS_RELEASE_MASK)

static void econet_pon_buf_set(struct econet_port *port)
{
	unsigned int open = bitmap_weight(port->pon_channels,
					  ECONET_NUM_CHANNELS);
	u32 chn = ECONET_PON_BUF_MANY_CHN_THR;
	u32 total = ECONET_PON_BUF_MANY_TOTAL_THR;
	unsigned int data = open;

	lockdep_assert_held(&port->pon_lock);

	if (port->pon_retiring) {
		chn = ECONET_PON_RETIRE_CHN_THR;
		total = ECONET_PON_RETIRE_TOTAL_THR;
	} else if (open < ECONET_PON_BUF_MANY_CHANNELS) {
		chn = min_t(u32, ECONET_PON_BUF_CHN_THR_MAX,
			    ECONET_PON_BUF_TOTAL_THR / max(open, 1U));
		total = ECONET_PON_BUF_TOTAL_THR;
	}

	econet_rmw(port->qdma->regs, REG_QDMA_PSE_BUF_CFG,
		   QDMA_PSE_BUF_CTRL_EN_MASK | QDMA_PSE_BUF_CHN_THR_MASK |
		   QDMA_PSE_BUF_TOTAL_THR_MASK,
		   QDMA_PSE_BUF_CTRL_EN_MASK |
		   FIELD_PREP(QDMA_PSE_BUF_CHN_THR_MASK, chn) |
		   FIELD_PREP(QDMA_PSE_BUF_TOTAL_THR_MASK, total));

	if (test_bit(ECONET_PON_OMCI_CHANNEL, port->pon_channels))
		data--;
	econet_qdma_data_channels_set(port->qdma, data);
}

static void econet_pon_channel_update(struct econet_port *port, u8 channel,
				      bool enable)
{
	u32 val = enable ? BIT(channel) : 0;

	lockdep_assert_held(&port->pon_lock);

	econet_rmw(port->regs, REG_GDM_TXCHN_EN, BIT(channel), val);
	econet_rmw(port->regs, REG_CDM_HWF_CHN_EN, BIT(channel), val);
	__assign_bit(channel, port->pon_channels, enable);
	econet_pon_buf_set(port);
}

static void econet_pon_channel_set(struct econet_port *port, u8 channel,
				   bool enable)
{
	spin_lock_bh(&port->pon_lock);
	econet_pon_channel_update(port, channel, enable);
	spin_unlock_bh(&port->pon_lock);
}

static bool econet_pon_channel_retired(struct econet_port *port, u8 channel)
{
	u32 rls = econet_rr(port->regs, REG_GDM_CHN_RLS);
	u32 vld = econet_rr(port->regs, REG_GDM_TX_CHN_VLD);

	return (rls & GDM_CHN_RLS_DONE_MASK) && !(vld & BIT(channel));
}

static void econet_pon_retire_start(struct econet_port *port, u8 channel)
{
	spin_lock_bh(&port->pon_lock);
	port->pon_retiring = true;
	econet_rmw(port->regs, REG_CDM_HWF_CHN_EN, BIT(channel), 0);
	econet_pon_buf_set(port);
	spin_unlock_bh(&port->pon_lock);
}

static void econet_pon_retire_end(struct econet_port *port, u8 channel)
{
	spin_lock_bh(&port->pon_lock);
	port->pon_retiring = false;
	econet_pon_channel_update(port, channel, false);
	spin_unlock_bh(&port->pon_lock);
}

static int econet_pon_channel_retire(struct econet_port *port, u8 channel)
{
	bool done;
	int err;

	econet_pon_retire_start(port, channel);
	usleep_range(ECONET_PON_RETIRE_SETTLE_US,
		     2 * ECONET_PON_RETIRE_SETTLE_US);

	econet_rmw(port->regs, REG_GDM_CHN_RLS, ECONET_PON_CHN_RLS_MASK,
		   FIELD_PREP(GDM_CHN_RLS_CHANNEL_MASK, channel) |
		   GDM_CHN_RLS_RELEASE_MASK);
	err = read_poll_timeout(econet_pon_channel_retired, done, done,
				USEC_PER_MSEC, ECONET_PON_RETIRE_TIMEOUT_US,
				true, port, channel);
	econet_rmw(port->regs, REG_GDM_CHN_RLS, ECONET_PON_CHN_RLS_MASK, 0);

	econet_pon_retire_end(port, channel);

	return err;
}

static void econet_pon_mode_set(struct econet_port *port)
{
	spin_lock_bh(&port->pon_lock);
	econet_wr(port->regs, REG_GDM_TXCHN_EN, 0);
	econet_wr(port->regs, REG_GDM_RXCHN_EN, 0);
	econet_wr(port->regs, REG_CDM_HWF_CHN_EN, 0);
	bitmap_zero(port->pon_channels, ECONET_NUM_CHANNELS);
	econet_pon_buf_set(port);
	spin_unlock_bh(&port->pon_lock);
}

static int econet_pon_channel_close(struct econet_port *port, u8 channel)
{
	if (!test_bit(channel, port->pon_channels))
		return 0;

	return econet_pon_channel_retire(port, channel);
}

static void econet_pon_rx_update(struct econet_port *port)
{
	u32 val = 0;

	lockdep_assert_held(&port->pon_channel_lock);

	if (port->pon_open && !port->pon_rx_stop)
		val = GDM_RXCHN_GPON_MASK;

	econet_rmw(port->regs, REG_GDM_RXCHN_EN, GDM_RXCHN_GPON_MASK, val);
}

void econet_pon_open(struct econet_port *port)
{
	if (!port->pon_conduit)
		return;

	mutex_lock(&port->pon_channel_lock);
	econet_pon_mode_set(port);
	port->pon_open = true;
	econet_pon_rx_update(port);
	mutex_unlock(&port->pon_channel_lock);

	econet_ppe_pon_update(port->eth->ppe);
}

void econet_pon_stop(struct econet_port *port)
{
	unsigned int channel;

	if (!port->pon_conduit)
		return;

	econet_ppe_pon_update(port->eth->ppe);
	econet_ppe_flow_flush(port->eth->ppe, PON_GEM_ANY);
	synchronize_net();

	mutex_lock(&port->pon_channel_lock);
	port->pon_open = false;
	econet_pon_rx_update(port);

	for (channel = 0; channel < ECONET_NUM_CHANNELS; channel++) {
		if (econet_pon_channel_close(port, channel))
			netdev_warn(port->netdev,
				    "channel %u was not retired\n", channel);
	}
	mutex_unlock(&port->pon_channel_lock);
}

/**
 * econet_pon_rx_set() - stop or start the receive channels behind a PON MAC
 * @virq:	the interrupt of the PON MAC, from the domain of this driver
 * @on:		false to stop the channels, true to let them receive again
 *
 * A stop outlives a close and an open of the conduit. While the conduit is
 * closed the channels are off, whatever @on says.
 *
 * Context: Process context. Sleeps.
 */
void econet_pon_rx_set(unsigned int virq, bool on)
{
	struct econet_qdma *qdma = irq_get_chip_data(virq);
	struct econet_port *port = qdma->port;

	if (!port || !port->pon_conduit)
		return;

	mutex_lock(&port->pon_channel_lock);
	port->pon_rx_stop = !on;
	econet_pon_rx_update(port);
	mutex_unlock(&port->pon_channel_lock);
}
EXPORT_SYMBOL_GPL(econet_pon_rx_set);

static u8 econet_pon_hw_queue(u8 queue)
{
	return queue ^ ECONET_PON_STRICT_FIRST_QUEUE ^ (ECONET_NUM_QUEUES - 1);
}

static u8 econet_pon_data_queue(u8 channel, u8 queue)
{
	if (channel == ECONET_PON_OMCI_CHANNEL)
		queue = min_t(u8, queue, ECONET_PON_OMCI_DATA_QUEUE_MAX);

	return econet_pon_hw_queue(queue);
}

static u8 econet_pon_skb_queue(const struct pon_tx_info *info,
			       const struct sk_buff *skb)
{
	if (econet_skb_is_control(skb))
		return ECONET_PON_CONTROL_QUEUE;

	return info->queue;
}

static int econet_pon_msg_get(const struct pon_tx_info *info, u8 queue,
			      u32 *msg0, u8 *channel)
{
	if (info->gem_id > FIELD_MAX(QDMA_TX_MSG0_GEM_MASK))
		return -EINVAL;

	*msg0 = FIELD_PREP(QDMA_TX_MSG0_GEM_MASK, info->gem_id);
	if (info->oam) {
		*channel = ECONET_PON_OMCI_CHANNEL;
		*msg0 |= QDMA_TX_MSG0_OAM_MASK |
			 FIELD_PREP(QDMA_TX_MSG0_CHANNEL_MASK,
				    ECONET_PON_OMCI_CHANNEL) |
			 FIELD_PREP(QDMA_TX_MSG0_QUEUE_MASK,
				    ECONET_PON_OMCI_QUEUE);
		return 0;
	}

	if (info->channel >= ECONET_NUM_CHANNELS ||
	    queue >= ECONET_NUM_QUEUES)
		return -EINVAL;

	queue = econet_pon_data_queue(info->channel, queue);
	*channel = info->channel;
	*msg0 |= FIELD_PREP(QDMA_TX_MSG0_CHANNEL_MASK, info->channel) |
		 FIELD_PREP(QDMA_TX_MSG0_QUEUE_MASK, queue);

	return 0;
}

static int econet_pon_account_get(const struct econet_port *port,
				  const struct net_device *dev,
				  enum econet_ppe_account_id data_account,
				  u8 *account)
{
	const struct pon_dev *pdev;
	int err = -EOPNOTSUPP;

	rcu_read_lock();
	pdev = rcu_dereference(dev->pon_dev);
	if (pdev && dev == pdev->main_netdev &&
	    pdev == rcu_access_pointer(port->netdev->pon_dev)) {
		*account = data_account;
		err = 0;
	}
	rcu_read_unlock();

	return err;
}

static int econet_pon_flow_msg_get(const struct pon_tx_info *info, u32 *msg0,
				   u8 *channel)
{
	if (info->channel == ECONET_PON_OMCI_CHANNEL ||
	    info->queue == ECONET_PON_CONTROL_QUEUE)
		return -EOPNOTSUPP;

	return econet_pon_msg_get(info, info->queue, msg0, channel);
}

int econet_pon_flow_egress(struct econet_eth *eth, struct net_device *dev,
			   const struct pon_flow_key *key,
			   struct econet_ppe_egress *egress)
{
	struct econet_port *port = eth->qdma[ECONET_QDMA_PON].port;
	struct pon_netdev_info info;
	struct pon_tx_info tx = {};
	u8 channel;
	u32 msg0;
	int err;

	err = pon_netdev_info_get(dev, key, &info);
	if (err)
		return err;

	tx.gem_id = info.gem_id;
	tx.channel = info.channel;
	tx.queue = info.queue;

	err = -EOPNOTSUPP;
	if (port && info.conduit == port->netdev &&
	    netif_running(port->netdev))
		err = econet_pon_flow_msg_get(&tx, &msg0, &channel);
	pon_netdev_info_put(&info);
	if (err)
		return err;

	err = econet_pon_account_get(port, dev, ECONET_PPE_ACCOUNT_PON_TX,
				     &egress->account);
	if (err)
		return err;

	egress->pon_gem = tx.gem_id;
	egress->channel = channel;
	egress->queue = FIELD_GET(QDMA_TX_MSG0_QUEUE_MASK, msg0);
	egress->num_tags = info.num_tags;
	memcpy(egress->tags, info.tags, sizeof(egress->tags));

	return 0;
}

int econet_pon_flow_ingress(struct econet_eth *eth, struct net *net,
			    int ifindex, const struct pon_flow_key *key,
			    struct econet_ppe_egress *egress)
{
	struct econet_port *port = eth->qdma[ECONET_QDMA_PON].port;
	struct pon_netdev_rx_info info;
	struct net_device *dev;
	int err;

	if (!port)
		return -EOPNOTSUPP;

	if (!netif_running(port->netdev))
		return -ENETDOWN;

	dev = dev_get_by_index(net, ifindex);
	if (!dev)
		return -ENODEV;

	err = econet_pon_account_get(port, dev, ECONET_PPE_ACCOUNT_PON_RX,
				     &egress->account);
	if (!err)
		err = pon_netdev_rx_tag_get(dev, key, &info);
	dev_put(dev);
	if (err < 0)
		return err;

	if (err)
		egress->rx_tag = info.tag;
	egress->rx_iif = info.ifindex;
	egress->pon_gem = PON_GEM_ANY;

	return 0;
}

static void econet_pon_tx_maybe_stop(struct econet_port *port)
{
	if (econet_qdma_tx_free(port->qdma) >= ECONET_TX_STOP_THR)
		return;

	pon_conduit_tx_stop(port->netdev);
	smp_mb();
	if (econet_qdma_tx_free(port->qdma) >= ECONET_TX_WAKE_THR)
		pon_conduit_tx_wake(port->netdev);
}

void econet_pon_tx_wake(struct econet_port *port)
{
	if (!port->pon_conduit)
		return;

	pon_conduit_tx_wake(port->netdev);
}

/**
 * econet_pon_tx_timeout() - report a stalled transmit queue behind a PON MAC
 * @virq:	the interrupt of the PON MAC, from the domain of this driver
 * @netdev:	the PON data interface whose queue timed out
 * @queue:	the index of that queue
 */
void econet_pon_tx_timeout(unsigned int virq, struct net_device *netdev,
			   unsigned int queue)
{
	struct econet_qdma *qdma = irq_get_chip_data(virq);

	econet_qdma_tx_timeout(qdma, netdev, queue);
}
EXPORT_SYMBOL_GPL(econet_pon_tx_timeout);

/**
 * econet_pon_uc_set() - offload frames to further addresses of the ONU
 * @virq:	the interrupt of the PON MAC, from the domain of this driver
 * @addr:	the address of the PON data interface
 * @uc:		the unicast addresses of the network devices on top of it
 *
 * The forwarding engine sees only the frames that the conduit matches as its
 * own. Flows of an address that econet_port_uc_set() can not match stay in
 * software.
 *
 * Context: Called with rtnl held.
 */
void econet_pon_uc_set(unsigned int virq, const u8 *addr,
		       const struct netdev_hw_addr_list *uc)
{
	struct econet_qdma *qdma = irq_get_chip_data(virq);
	struct econet_port *port = qdma->port;

	if (!port || !port->pon_conduit)
		return;

	econet_port_uc_set(port, addr, uc);
}
EXPORT_SYMBOL_GPL(econet_pon_uc_set);

static int econet_pon_xmit(struct net_device *netdev, struct sk_buff *skb,
			   const struct pon_tx_info *info)
{
	struct econet_port *port = netdev_priv(netdev);
	u8 channel;
	u32 msg0;
	int err;

	err = econet_pon_msg_get(info, econet_pon_skb_queue(info, skb), &msg0,
				 &channel);
	if (err)
		goto drop;

	err = -ENETDOWN;
	if (!netif_running(netdev))
		goto drop;

	if (!info->oam && channel == ECONET_PON_OMCI_CHANNEL &&
	    info->queue > ECONET_PON_OMCI_DATA_QUEUE_MAX)
		netdev_warn_once(netdev,
				 "GEM port %u shares queue %u, the OMCI has queue %u alone\n",
				 info->gem_id, ECONET_PON_OMCI_DATA_QUEUE_MAX,
				 info->queue);

	err = skb_linearize(skb);
	if (err)
		goto drop;

	if (!info->oam && skb_put_padto(skb, ETH_ZLEN)) {
		DEV_STATS_INC(netdev, tx_dropped);
		return -ENOMEM;
	}

	if (!test_bit(channel, port->pon_channels))
		econet_pon_channel_set(port, channel, true);

	skb->dev = netdev;
	err = econet_qdma_xmit(port->qdma,
			       info->oam ? ECONET_TX_RING_OMCI :
					   ECONET_TX_RING_DATA,
			       skb, msg0);
	if (!info->oam)
		econet_pon_tx_maybe_stop(port);
	if (err == -EBUSY && info->oam)
		econet_qdma_tx_kick(port->qdma, netdev, ECONET_PON_OMCI_QUEUE);
	else if (err == -EBUSY)
		napi_schedule(&port->qdma->tx_napi);
	if (!err)
		return 0;

drop:
	dev_kfree_skb_any(skb);
	DEV_STATS_INC(netdev, tx_dropped);

	return err;
}

static int econet_pon_channel_op(struct net_device *netdev,
				 unsigned int channel, bool on)
{
	struct econet_port *port = netdev_priv(netdev);
	int err = 0;

	if (channel >= ECONET_NUM_CHANNELS)
		return -EINVAL;

	mutex_lock(&port->pon_channel_lock);
	if (port->pon_open && on)
		econet_pon_channel_set(port, channel, true);
	else if (port->pon_open)
		err = econet_pon_channel_close(port, channel);
	mutex_unlock(&port->pon_channel_lock);

	return err;
}

static int econet_pon_flow_setup(struct net_device *netdev,
				 enum tc_setup_type type, void *type_data)
{
	struct econet_port *port = netdev_priv(netdev);

	return econet_ppe_flow_setup(type, type_data, port->eth->ppe);
}

static void econet_pon_flow_flush(struct net_device *netdev, u16 gem)
{
	struct econet_port *port = netdev_priv(netdev);

	econet_ppe_flow_flush(port->eth->ppe, gem);
}

static void econet_pon_offload_tx_update(struct econet_tx_totals *offload,
					 const struct econet_tx_totals *gdm,
					 const struct econet_tx_totals *cpu)
{
	u64 bytes = gdm->bytes - gdm->packets * ECONET_PON_GDM_TX_FCS_LEN;

	if (gdm->packets < cpu->packets || bytes < cpu->bytes)
		return;

	offload->packets = max(offload->packets, gdm->packets - cpu->packets);
	offload->bytes = max(offload->bytes, bytes - cpu->bytes);
}

static void econet_pon_stats_get(struct net_device *netdev,
				 struct pon_conduit_stats *stats)
{
	struct econet_port *port = netdev_priv(netdev);
	struct econet_tx_totals gdm, cpu;

	econet_ppe_pon_stats_get(port->eth->ppe, stats);
	econet_port_tx_totals_get(port, &gdm);
	econet_qdma_tx_totals_get(port->qdma, &cpu);

	spin_lock_bh(&port->pon_lock);
	econet_pon_offload_tx_update(&port->pon_offload_tx, &gdm, &cpu);
	stats->tx_packets = port->pon_offload_tx.packets;
	stats->tx_bytes = port->pon_offload_tx.bytes;
	spin_unlock_bh(&port->pon_lock);
}

static enum econet_sched_mode econet_pon_sched_mode(unsigned int num_strict)
{
	if (!num_strict)
		return ECONET_SCHED_WRR;

	if (num_strict == ECONET_NUM_QUEUES)
		return ECONET_SCHED_SP;

	return ECONET_SCHED_SP + num_strict;
}

static int
econet_pon_sched_get(const struct tc_ets_qopt_offload_replace_params *params,
		     struct econet_sched *sched)
{
	unsigned int num_strict = 0, num_weighted, band, queue;

	if (params->bands != ECONET_NUM_QUEUES)
		return -EINVAL;

	while (num_strict < ECONET_NUM_QUEUES && !params->quanta[num_strict])
		num_strict++;

	num_weighted = ECONET_NUM_QUEUES - num_strict;
	if (num_weighted == 1)
		return -EINVAL;

	memset(sched->weight, 1, sizeof(sched->weight));
	for (queue = 0; queue < ECONET_NUM_QUEUES; queue++) {
		band = queue < num_weighted ? num_strict + queue :
					      ECONET_NUM_QUEUES - 1 - queue;
		if (params->priomap[queue] != band)
			return -EINVAL;

		if (queue < num_weighted)
			sched->weight[econet_pon_hw_queue(queue)] =
				max(params->weights[band], 1U);
	}

	sched->mode = econet_pon_sched_mode(num_strict);

	return 0;
}

static int econet_pon_setup_ets(struct econet_port *port, u8 channel,
				const struct tc_ets_qopt_offload *opt)
{
	struct econet_sched sched = { .mode = ECONET_SCHED_SP };
	int err;

	switch (opt->command) {
	case TC_ETS_REPLACE:
		if (channel == ECONET_PON_OMCI_CHANNEL)
			return -EOPNOTSUPP;

		err = econet_pon_sched_get(&opt->replace_params, &sched);
		if (err)
			return err;
		break;
	case TC_ETS_DESTROY:
		break;
	default:
		return -EOPNOTSUPP;
	}

	err = econet_qdma_sched_set(port->qdma, channel, &sched);
	if (err)
		netdev_warn(port->netdev,
			    "scheduler of channel %u was not set: %d\n",
			    channel, err);

	return err;
}

static int econet_pon_setup_tc(struct net_device *netdev, unsigned int channel,
			       enum tc_setup_type type, void *type_data)
{
	if (type != TC_SETUP_QDISC_ETS)
		return -EOPNOTSUPP;

	if (channel >= ECONET_NUM_CHANNELS)
		return -EINVAL;

	return econet_pon_setup_ets(netdev_priv(netdev), channel, type_data);
}

static const struct pon_conduit_ops econet_pon_conduit_ops = {
	.xmit		= econet_pon_xmit,
	.flow_setup	= econet_pon_flow_setup,
	.flow_flush	= econet_pon_flow_flush,
	.setup_tc	= econet_pon_setup_tc,
	.channel_set	= econet_pon_channel_op,
	.stats_get	= econet_pon_stats_get,
};

bool econet_pon_rx(struct econet_port *port, struct napi_struct *napi,
		   struct sk_buff *skb, u32 msg0, u32 msg1)
{
	const struct pon_rx_info info = {
		.gem_id		= FIELD_GET(QDMA_RX_MSG0_GEM_MASK, msg0),
		.oam		= !!(msg0 & QDMA_RX_MSG0_OAM_MASK),
		.mic_unchecked	= true,
		.check_failed	= !!(msg0 & QDMA_RX_MSG0_CRC_ERR_MASK),
	};
	struct net_device *netdev = port->netdev;
	enum pon_rx_result res;

	if (!netdev_uses_pon(netdev))
		return false;

	if (info.check_failed && !info.oam) {
		DEV_STATS_INC(netdev, rx_crc_errors);
		dev_kfree_skb(skb);
		return true;
	}

	if (!info.oam && skb->len < ETH_HLEN) {
		DEV_STATS_INC(netdev, rx_length_errors);
		dev_kfree_skb(skb);
		return true;
	}

	res = pon_conduit_rx(netdev, skb, &info);
	if (res == PON_RX_UNCLAIMED)
		return false;

	if (res != PON_RX_DELIVER)
		return true;

	econet_ppe_rx_check(port->eth->ppe, skb, msg1);
	napi_gro_receive(napi, skb);

	return true;
}

int econet_pon_register(struct econet_port *port)
{
	if (!port->pon_conduit)
		return 0;

	return pon_conduit_register(port->netdev, &econet_pon_conduit_ops);
}

void econet_pon_unregister(struct econet_port *port)
{
	if (!port->pon_conduit)
		return;

	pon_conduit_unregister(port->netdev);
}
