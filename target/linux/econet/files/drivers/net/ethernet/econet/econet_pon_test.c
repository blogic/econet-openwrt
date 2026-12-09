// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_pon_open			t_pon_open
#define econet_pon_stop			t_pon_stop
#define econet_pon_rx_set		t_pon_rx_set
#define econet_pon_tx_wake		t_pon_tx_wake
#define econet_pon_rx			t_pon_rx
#define econet_pon_register		t_pon_register
#define econet_pon_unregister		t_pon_unregister
#define econet_pon_tx_timeout		t_pon_tx_timeout
#define econet_pon_uc_set		t_pon_uc_set
#define econet_port_uc_set		t_pon_port_uc_set
#define econet_pon_flow_egress		t_pon_conduit_egress
#define econet_pon_flow_ingress		t_pon_conduit_ingress
#define econet_ppe_flow_setup		t_pon_ppe_flow_setup
#define econet_ppe_flow_flush		t_pon_ppe_flow_flush
#define econet_ppe_pon_update		t_pon_ppe_update
#define econet_ppe_pon_stats_get	t_pon_ppe_stats_get
#define econet_ppe_rx_check		t_pon_ppe_rx_check
#define econet_qdma_data_channels_set	t_pon_qdma_data_channels_set
#define econet_qdma_tx_timeout		t_pon_qdma_tx_timeout
#define econet_qdma_tx_free		t_pon_qdma_tx_free
#define econet_qdma_tx_kick		t_pon_qdma_tx_kick
#define econet_qdma_tx_totals_get	t_pon_qdma_tx_totals_get
#define econet_port_tx_totals_get	t_pon_port_tx_totals_get
#define econet_qdma_xmit		t_pon_qdma_xmit
#define econet_qdma_sched_set		t_pon_qdma_sched_set

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <net/sch_generic.h>

#include "../../../../net/pon/pon.h"

#define pon_netdev_info_get		t_pon_info_get
#define pon_netdev_info_put		t_pon_info_put
#define pon_netdev_rx_tag_get		t_pon_rx_tag_get
#define dev_get_by_index(net, ifindex)	t_dev_get_by_index(net, ifindex)

static int t_pon_info_get(struct net_device *dev,
			  const struct pon_flow_key *key,
			  struct pon_netdev_info *info);
static void t_pon_info_put(struct pon_netdev_info *info);
static int t_pon_rx_tag_get(struct net_device *dev,
			    const struct pon_flow_key *key,
			    struct pon_netdev_rx_info *info);
static struct net_device *t_dev_get_by_index(struct net *net, int ifindex);

static unsigned int t_warnings;

static __printf(2, 3) void t_warn_once(const struct net_device *netdev,
				       const char *fmt, ...)
{
	t_warnings++;
}

#undef netdev_warn_once
#define netdev_warn_once		t_warn_once

#include "econet_pon.c"

#define T_CHANNEL	1
#define T_QUANTUM	1514
#define T_RX_IFINDEX	42
#define T_RX_VID	60
#define T_ETS_MAJOR	0x10000
#define T_ALLOC_ID	0x400
#define T_NUM_TCONTS	2
#define T_GEM_ID	0x105
#define T_DATA_QUEUE	3

struct t_sched_case {
	unsigned int num_strict;
	enum econet_sched_mode mode;
};

static const u8 t_hw_queue[ECONET_NUM_QUEUES] = { 0, 1, 2, 3, 4, 5, 6, 7 };
static const u8 t_hw_queue_omci[ECONET_NUM_QUEUES] = {
	0, 1, 2, 3, 4, 5, 6, 6
};

struct t_pon {
	int channels[T_NUM_TCONTS];
	struct net_device *conduit;
	struct net_device *netdev;
	struct pon_dev *pdev;
	struct device *parent;
	struct econet_eth eth;
};

static enum econet_sched_mode t_modes[ECONET_NUM_CHANNELS];
static struct econet_sched t_sched;
static unsigned int t_sched_sets;
static u8 t_sched_channel;
static struct pon_netdev_info t_info;
static struct pon_netdev_rx_info t_rx_info;
static int t_rx_ret;
static const struct pon_flow_key *t_flow_key;
static struct net_device *t_rx_dev;
static u32 t_xmit_msg0;
static enum econet_tx_ring_id t_xmit_ring;

u16 econet_qdma_tx_free(struct econet_qdma *qdma)
{
	return ECONET_TX_NDESC;
}

void econet_qdma_data_channels_set(struct econet_qdma *qdma,
				   unsigned int count)
{
}

int econet_qdma_xmit(struct econet_qdma *qdma, enum econet_tx_ring_id id,
		     struct sk_buff *skb, u32 msg0)
{
	t_xmit_msg0 = msg0;
	t_xmit_ring = id;

	return -ENOMEM;
}

void econet_port_uc_set(struct econet_port *port, const u8 *addr,
			const struct netdev_hw_addr_list *uc)
{
}

static int t_pon_info_get(struct net_device *dev,
			  const struct pon_flow_key *key,
			  struct pon_netdev_info *info)
{
	*info = t_info;
	t_flow_key = key;

	return 0;
}

static int t_pon_rx_tag_get(struct net_device *dev,
			    const struct pon_flow_key *key,
			    struct pon_netdev_rx_info *info)
{
	*info = t_rx_info;
	t_flow_key = key;

	return t_rx_ret;
}

static struct net_device *t_dev_get_by_index(struct net *net, int ifindex)
{
	dev_hold(t_rx_dev);

	return t_rx_dev;
}

static void t_pon_info_put(struct pon_netdev_info *info)
{
}

int econet_qdma_sched_set(struct econet_qdma *qdma, u8 channel,
			  const struct econet_sched *sched)
{
	t_modes[channel] = sched->mode;
	t_sched = *sched;
	t_sched_channel = channel;
	t_sched_sets++;

	return 0;
}

int econet_ppe_flow_setup(enum tc_setup_type type, void *type_data,
			  void *cb_priv)
{
	return -EOPNOTSUPP;
}

void econet_ppe_flow_flush(struct econet_ppe *ppe, u16 gem)
{
}

void econet_ppe_pon_update(struct econet_ppe *ppe)
{
}

void econet_ppe_rx_check(struct econet_ppe *ppe, const struct sk_buff *skb,
			 u32 msg1)
{
}

void econet_qdma_tx_kick(struct econet_qdma *qdma, struct net_device *netdev,
			 unsigned int queue)
{
}

void econet_qdma_tx_timeout(struct econet_qdma *qdma,
			    struct net_device *netdev, unsigned int queue)
{
}

void econet_ppe_pon_stats_get(struct econet_ppe *ppe,
			      struct pon_conduit_stats *stats)
{
}

void econet_qdma_tx_totals_get(struct econet_qdma *qdma,
			       struct econet_tx_totals *totals)
{
	memset(totals, 0, sizeof(*totals));
}

void econet_port_tx_totals_get(struct econet_port *port,
			       struct econet_tx_totals *totals)
{
	memset(totals, 0, sizeof(*totals));
}

static void t_ets_fill(struct tc_ets_qopt_offload *opt,
		       unsigned int num_strict)
{
	struct tc_ets_qopt_offload_replace_params *params;
	unsigned int num_weighted = ECONET_NUM_QUEUES - num_strict;
	unsigned int i;

	memset(opt, 0, sizeof(*opt));
	opt->command = TC_ETS_REPLACE;
	params = &opt->replace_params;
	params->bands = ECONET_NUM_QUEUES;

	for (i = num_strict; i < ECONET_NUM_QUEUES; i++) {
		params->quanta[i] = T_QUANTUM;
		params->weights[i] = i - num_strict;
	}

	for (i = 0; i < num_weighted; i++)
		params->priomap[i] = num_strict + i;
	for (; i < ECONET_NUM_QUEUES; i++)
		params->priomap[i] = ECONET_NUM_QUEUES - 1 - i;
}

static int t_ets_setup(struct net_device *netdev, unsigned int channel,
		       struct tc_ets_qopt_offload *opt)
{
	return econet_pon_setup_tc(netdev, channel, TC_SETUP_QDISC_ETS, opt);
}

static struct net_device *t_netdev_alloc(struct kunit *test)
{
	struct net_device *netdev;

	t_sched_sets = 0;
	netdev = kunit_kzalloc(test, sizeof(*netdev) +
				     sizeof(struct econet_port), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, netdev);

	return netdev;
}

static const struct t_sched_case t_sched_cases[] = {
	{ 0, ECONET_SCHED_WRR },
	{ 1, ECONET_SCHED_SP1_WRR7 },
	{ 2, ECONET_SCHED_SP2_WRR6 },
	{ 3, ECONET_SCHED_SP3_WRR5 },
	{ 4, ECONET_SCHED_SP4_WRR4 },
	{ 5, ECONET_SCHED_SP5_WRR3 },
	{ 6, ECONET_SCHED_SP6_WRR2 },
	{ 8, ECONET_SCHED_SP },
};

static void t_sched_case_desc(const struct t_sched_case *param, char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "strict %u", param->num_strict);
}

KUNIT_ARRAY_PARAM(t_sched, t_sched_cases, t_sched_case_desc);

static void pon_sched_mode_test(struct kunit *test)
{
	const struct t_sched_case *param = test->param_value;
	struct net_device *netdev = t_netdev_alloc(test);
	unsigned int queue, num_weighted, weight;
	struct tc_ets_qopt_offload opt;

	t_ets_fill(&opt, param->num_strict);
	KUNIT_ASSERT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt), 0);
	KUNIT_EXPECT_EQ(test, t_sched_sets, 1);
	KUNIT_EXPECT_EQ(test, t_sched_channel, T_CHANNEL);
	KUNIT_EXPECT_EQ(test, t_sched.mode, param->mode);

	num_weighted = ECONET_NUM_QUEUES - param->num_strict;
	for (queue = 0; queue < ECONET_NUM_QUEUES; queue++) {
		weight = queue && queue < num_weighted ? queue : 1;
		KUNIT_EXPECT_EQ(test, t_sched.weight[t_hw_queue[queue]],
				weight);
	}
}

static void pon_sched_refuse_test(struct kunit *test)
{
	struct net_device *netdev = t_netdev_alloc(test);
	struct tc_ets_qopt_offload opt;

	t_ets_fill(&opt, 7);
	KUNIT_EXPECT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt), -EINVAL);

	t_ets_fill(&opt, 2);
	opt.replace_params.bands = 7;
	KUNIT_EXPECT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt), -EINVAL);

	t_ets_fill(&opt, 2);
	swap(opt.replace_params.priomap[6], opt.replace_params.priomap[7]);
	KUNIT_EXPECT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt), -EINVAL);

	t_ets_fill(&opt, 8);
	KUNIT_EXPECT_EQ(test, t_ets_setup(netdev, ECONET_NUM_CHANNELS, &opt),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			t_ets_setup(netdev, ECONET_PON_OMCI_CHANNEL, &opt),
			-EOPNOTSUPP);

	opt.command = TC_ETS_GRAFT;
	KUNIT_EXPECT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			econet_pon_setup_tc(netdev, T_CHANNEL,
					    TC_SETUP_QDISC_MQ, &opt),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_sched_sets, 0);
}

static void pon_sched_destroy_test(struct kunit *test)
{
	struct net_device *netdev = t_netdev_alloc(test);
	struct tc_ets_qopt_offload opt = {
		.command = TC_ETS_DESTROY,
	};

	KUNIT_ASSERT_EQ(test, t_ets_setup(netdev, T_CHANNEL, &opt), 0);
	KUNIT_EXPECT_EQ(test, t_sched_sets, 1);
	KUNIT_EXPECT_EQ(test, t_sched.mode, ECONET_SCHED_SP);
}

static void t_skb_queue_expect(struct kunit *test,
			       const struct pon_tx_info *info, u32 priority,
			       u8 queue)
{
	const struct sk_buff skb = { .priority = priority };
	u8 skb_queue = econet_pon_skb_queue(info, &skb);
	u32 msg0, msg_channel, msg_queue;
	u8 channel;

	KUNIT_ASSERT_EQ(test,
			econet_pon_msg_get(info, skb_queue, &msg0, &channel),
			0);
	msg_channel = FIELD_GET(QDMA_TX_MSG0_CHANNEL_MASK, msg0);
	msg_queue = FIELD_GET(QDMA_TX_MSG0_QUEUE_MASK, msg0);

	KUNIT_EXPECT_EQ(test, channel, info->channel);
	KUNIT_EXPECT_EQ(test, msg_channel, info->channel);
	KUNIT_EXPECT_EQ(test, msg_queue, queue);
}

static void t_queue_expect(struct kunit *test, const struct pon_tx_info *info,
			   u8 queue)
{
	t_skb_queue_expect(test, info, TC_PRIO_BESTEFFORT, queue);
}

static void pon_control_queue_test(struct kunit *test)
{
	struct pon_tx_info omci = { .oam = true };
	struct pon_tx_info info = {};
	u32 priority;
	u8 queue;

	t_skb_queue_expect(test, &omci, TC_PRIO_CONTROL, 7);

	for (queue = 0; queue < ECONET_NUM_QUEUES; queue++) {
		info.queue = queue;
		info.channel = T_CHANNEL;
		t_skb_queue_expect(test, &info, TC_PRIO_CONTROL,
				   ECONET_PON_STRICT_FIRST_QUEUE);
		for (priority = 0; priority <= TC_PRIO_MAX; priority++) {
			if (priority != TC_PRIO_CONTROL)
				t_skb_queue_expect(test, &info, priority,
						   t_hw_queue[queue]);
		}

		info.channel = ECONET_PON_OMCI_CHANNEL;
		t_skb_queue_expect(test, &info, TC_PRIO_CONTROL, 6);
	}
}

static void pon_forwarded_queue_test(struct kunit *test)
{
	const struct sk_buff skb = {
		.priority = TC_PRIO_CONTROL,
		.skb_iif = 1,
	};
	struct pon_tx_info info = { .channel = T_CHANNEL };
	u8 skb_queue;

	for (info.queue = 0; info.queue < ECONET_NUM_QUEUES; info.queue++) {
		skb_queue = econet_pon_skb_queue(&info, &skb);
		KUNIT_EXPECT_EQ(test, skb_queue, info.queue);
	}
}

static void pon_flow_queue_test(struct kunit *test)
{
	struct pon_tx_info info = {};
	u32 msg0;
	u8 channel, queue;
	int want;

	for (queue = 0; queue < ECONET_NUM_QUEUES; queue++) {
		info.queue = queue;
		info.channel = T_CHANNEL;
		want = queue == ECONET_PON_CONTROL_QUEUE ? -EOPNOTSUPP : 0;
		KUNIT_EXPECT_EQ(test,
				econet_pon_flow_msg_get(&info, &msg0, &channel),
				want);

		info.channel = ECONET_PON_OMCI_CHANNEL;
		KUNIT_EXPECT_EQ(test,
				econet_pon_flow_msg_get(&info, &msg0, &channel),
				-EOPNOTSUPP);
	}
}

static void pon_queue_test(struct kunit *test)
{
	struct pon_tx_info omci = { .oam = true };
	struct pon_tx_info info = {};
	u8 queue;

	t_queue_expect(test, &omci, 7);

	for (queue = 0; queue < ECONET_NUM_QUEUES; queue++) {
		info.queue = queue;
		info.channel = T_CHANNEL;
		t_queue_expect(test, &info, t_hw_queue[queue]);

		info.channel = ECONET_PON_OMCI_CHANNEL;
		t_queue_expect(test, &info, t_hw_queue_omci[queue]);
	}
}

static void t_xmit_expect(struct kunit *test, struct net_device *netdev,
			  const struct pon_tx_info *info, u32 priority,
			  u8 queue)
{
	struct sk_buff *skb = alloc_skb(ETH_ZLEN, GFP_KERNEL);
	u32 msg_gem, msg_queue;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, ETH_ZLEN);
	skb->priority = priority;
	t_xmit_msg0 = 0;

	KUNIT_EXPECT_EQ(test,
			econet_pon_conduit_ops.xmit(netdev, skb, info),
			-ENOMEM);
	msg_gem = FIELD_GET(QDMA_TX_MSG0_GEM_MASK, t_xmit_msg0);
	msg_queue = FIELD_GET(QDMA_TX_MSG0_QUEUE_MASK, t_xmit_msg0);
	KUNIT_EXPECT_EQ(test, msg_gem, T_GEM_ID);
	KUNIT_EXPECT_EQ(test, t_xmit_ring, info->oam ? 1 : 0);
	KUNIT_EXPECT_EQ(test, msg_queue, queue);
}

static void pon_xmit_queue_test(struct kunit *test)
{
	struct net_device *netdev = t_netdev_alloc(test);
	struct econet_port *port = netdev_priv(netdev);
	struct pon_tx_info omci = { .gem_id = T_GEM_ID, .oam = true };
	struct pon_tx_info info = {
		.gem_id = T_GEM_ID,
		.channel = T_CHANNEL,
		.queue = T_DATA_QUEUE,
	};

	t_warnings = 0;
	port->netdev = netdev;
	set_bit(ECONET_PON_OMCI_CHANNEL, port->pon_channels);
	set_bit(T_CHANNEL, port->pon_channels);
	set_bit(__LINK_STATE_START, &netdev->state);

	t_xmit_expect(test, netdev, &info, TC_PRIO_BESTEFFORT, T_DATA_QUEUE);
	t_xmit_expect(test, netdev, &info, TC_PRIO_CONTROL,
		      ECONET_PON_STRICT_FIRST_QUEUE);
	t_xmit_expect(test, netdev, &omci, TC_PRIO_BESTEFFORT, 7);

	info.channel = ECONET_PON_OMCI_CHANNEL;
	t_xmit_expect(test, netdev, &info, TC_PRIO_BESTEFFORT, T_DATA_QUEUE);
	t_xmit_expect(test, netdev, &info, TC_PRIO_CONTROL, 6);
	KUNIT_EXPECT_EQ(test, t_warnings, 0);

	info.queue = 7;
	t_xmit_expect(test, netdev, &info, TC_PRIO_BESTEFFORT, 6);
	KUNIT_EXPECT_EQ(test, t_warnings, 1);

	info.channel = T_CHANNEL;
	t_xmit_expect(test, netdev, &info, TC_PRIO_BESTEFFORT, 7);
	KUNIT_EXPECT_EQ(test, t_warnings, 1);
}

static int t_tcont_set(struct pon_dev *pdev, const struct pon_tcont_cfg *cfg,
		       struct netlink_ext_ack *extack)
{
	return 0;
}

static int t_tcont_channel(struct pon_dev *pdev,
			   const struct pon_tcont_cfg *cfg)
{
	struct t_pon *pon = pdev->drv_priv;

	return pon->channels[cfg->index];
}

static int t_gem_add(struct pon_dev *pdev, const struct pon_gem_cfg *cfg,
		     struct netlink_ext_ack *extack)
{
	return -EOPNOTSUPP;
}

static int t_gem_del(struct pon_dev *pdev, u16 gem_id,
		     struct netlink_ext_ack *extack)
{
	return 0;
}

static int t_gem_stats(struct pon_dev *pdev, u16 gem_id,
		       struct pon_gem_stats *stats)
{
	return -EOPNOTSUPP;
}

static int t_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb)
{
	return -EOPNOTSUPP;
}

static const struct pon_dev_ops t_pon_ops = {
	.tcont_set	= t_tcont_set,
	.tcont_clear	= t_tcont_set,
	.tcont_channel	= t_tcont_channel,
	.gem_add	= t_gem_add,
	.gem_del	= t_gem_del,
	.gem_stats	= t_gem_stats,
	.omci_xmit	= t_omci_xmit,
};

static const struct pon_dev_caps t_pon_caps = {
	.modes		= BIT(PON_MODE_GPON),
	.max_tconts	= T_NUM_TCONTS,
	.max_gems	= 1,
};

static const struct net_device_ops t_netdev_ops = {
	.ndo_set_mac_address	= eth_mac_addr,
};

static const struct software_node t_mac_node = {
	.name = "econet-pon-test-mac",
};

static const struct property_entry t_conduit_props[] = {
	PROPERTY_ENTRY_REF("pon-handle", &t_mac_node),
	{}
};

static const struct software_node t_conduit_node = {
	.name = "econet-pon-test-conduit",
	.properties = t_conduit_props,
};

static void t_mac_node_remove(void *dev)
{
	device_remove_software_node(dev);
}

static void t_netdev_remove(void *netdev)
{
	unregister_netdev(netdev);
	free_netdev(netdev);
}

static void t_pdev_remove(void *pdev)
{
	pon_dev_unregister(pdev);
	pon_dev_put(pdev);
}

static void t_conduit_remove(void *netdev)
{
	pon_conduit_unregister(netdev);
}

static struct net_device *t_netdev_new(struct kunit *test, int priv_size)
{
	struct net_device *netdev;
	int err;

	netdev = alloc_netdev(priv_size, "econett%d", NET_NAME_ENUM,
			      ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	netdev->netdev_ops = &t_netdev_ops;
	netdev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	netdev->netns_immutable = true;
	eth_hw_addr_random(netdev);

	err = register_netdev(netdev);
	if (err)
		free_netdev(netdev);
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_netdev_remove,
						  netdev), 0);

	return netdev;
}

static void t_conduit_start(struct kunit *test, struct t_pon *pon)
{
	struct econet_port *port;

	pon->conduit = t_netdev_new(test, sizeof(*port));
	port = netdev_priv(pon->conduit);
	port->netdev = pon->conduit;
	port->eth = &pon->eth;
	KUNIT_ASSERT_EQ(test,
			device_add_software_node(&pon->conduit->dev,
						 &t_conduit_node), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_mac_node_remove,
						  &pon->conduit->dev), 0);
	KUNIT_ASSERT_EQ(test,
			pon_conduit_register(pon->conduit,
					     &econet_pon_conduit_ops), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_conduit_remove,
						  pon->conduit), 0);
}

static void t_tcont_add(struct kunit *test, struct t_pon *pon, u16 index)
{
	struct pon_tcont *tcont = kzalloc_obj(*tcont, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tcont);
	tcont->cfg.index = index;
	tcont->cfg.alloc_id = T_ALLOC_ID + index;
	pon->channels[index] = -ENOLINK;

	mutex_lock(&pon->pdev->lock);
	list_add_tail(&tcont->list, &pon->pdev->tconts);
	mutex_unlock(&pon->pdev->lock);
}

static struct t_pon *t_pon_start(struct kunit *test)
{
	struct t_pon *pon;
	u16 index;

	memset(t_modes, 0, sizeof(t_modes));
	t_sched_sets = 0;

	pon = kunit_kzalloc(test, sizeof(*pon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pon);

	pon->parent = kunit_device_register(test, "econet-pon-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pon->parent);
	KUNIT_ASSERT_EQ(test,
			device_add_software_node(pon->parent, &t_mac_node), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_mac_node_remove,
						  pon->parent), 0);

	pon->netdev = t_netdev_new(test, 0);
	pon->pdev = pon_dev_create(pon->netdev, pon->parent, &t_pon_ops,
				   &t_pon_caps, PON_MODE_GPON, pon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pon->pdev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_pdev_remove,
						  pon->pdev), 0);

	for (index = 0; index < T_NUM_TCONTS; index++)
		t_tcont_add(test, pon, index);
	t_conduit_start(test, pon);

	return pon;
}

static void t_state_report(struct t_pon *pon, enum pon_ploam_state state)
{
	mutex_lock(&pon->pdev->lock);
	pon_dev_state_report(pon->pdev, state);
	mutex_unlock(&pon->pdev->lock);
}

static void t_session_start(struct t_pon *pon)
{
	t_state_report(pon, PON_PLOAM_STATE_O3);
	t_state_report(pon, PON_PLOAM_STATE_O4);
	t_state_report(pon, PON_PLOAM_STATE_O5);
}

static void t_session_end(struct t_pon *pon)
{
	u16 index;

	mutex_lock(&pon->pdev->lock);
	for (index = 0; index < T_NUM_TCONTS; index++)
		pon->channels[index] = -ENOLINK;
	pon_dev_state_report(pon->pdev, PON_PLOAM_STATE_O2);
	mutex_unlock(&pon->pdev->lock);
	flush_work(&pon->pdev->tc_work);
}

static void t_alloc_bind(struct t_pon *pon, u16 index, int channel)
{
	const struct pon_event ev = {
		.type = PON_EVENT_TYPE_TCONT_ALLOC,
		.alloc_id = T_ALLOC_ID + index,
	};

	mutex_lock(&pon->pdev->lock);
	pon->channels[index] = channel;
	pon_dev_event(pon->pdev, &ev);
	mutex_unlock(&pon->pdev->lock);
	flush_work(&pon->pdev->tc_work);
}

static struct Qdisc t_mq_root = {
	.flags	= TCQ_F_MQROOT,
	.handle	= T_ETS_MAJOR,
};

static int t_tc_setup(struct t_pon *pon, u16 index,
		      struct tc_ets_qopt_offload *opt)
{
	struct net_device *netdev = pon->netdev;
	struct Qdisc *old;
	int err;

	opt->parent = TC_H_MAKE(T_ETS_MAJOR, index + 1);

	rtnl_lock();
	old = rtnl_dereference(netdev->qdisc);
	rcu_assign_pointer(netdev->qdisc, &t_mq_root);
	err = pon_dev_setup_tc(pon->pdev, TC_SETUP_QDISC_ETS, opt);
	rcu_assign_pointer(netdev->qdisc, old);
	rtnl_unlock();

	return err;
}

static void t_offloaded_expect(struct kunit *test, struct t_pon *pon,
			       u16 index, int want)
{
	struct tc_ets_qopt_offload opt = { .command = TC_ETS_STATS };

	KUNIT_EXPECT_EQ(test, t_tc_setup(pon, index, &opt), want);
}

static void pon_sched_session_test(struct kunit *test)
{
	struct t_pon *pon = t_pon_start(test);
	struct tc_ets_qopt_offload opt;

	t_state_report(pon, PON_PLOAM_STATE_O2);
	t_session_start(pon);
	t_alloc_bind(pon, 0, 1);
	t_alloc_bind(pon, 1, 2);
	t_ets_fill(&opt, 2);
	KUNIT_ASSERT_EQ(test, t_tc_setup(pon, 0, &opt), 0);
	t_ets_fill(&opt, 4);
	KUNIT_ASSERT_EQ(test, t_tc_setup(pon, 1, &opt), 0);
	KUNIT_EXPECT_EQ(test, t_modes[1], ECONET_SCHED_SP2_WRR6);
	KUNIT_EXPECT_EQ(test, t_modes[2], ECONET_SCHED_SP4_WRR4);
	KUNIT_ASSERT_EQ(test, t_sched_sets, 2);
	t_offloaded_expect(test, pon, 0, 0);

	t_session_end(pon);
	t_offloaded_expect(test, pon, 0, -EOPNOTSUPP);
	t_offloaded_expect(test, pon, 1, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_modes[1], ECONET_SCHED_SP);
	KUNIT_EXPECT_EQ(test, t_modes[2], ECONET_SCHED_SP);
	KUNIT_EXPECT_EQ(test, t_sched_sets, 4);

	t_session_start(pon);
	t_offloaded_expect(test, pon, 0, -EOPNOTSUPP);
	t_alloc_bind(pon, 1, 1);
	KUNIT_EXPECT_EQ(test, t_modes[1], ECONET_SCHED_SP4_WRR4);
	t_offloaded_expect(test, pon, 0, -EOPNOTSUPP);
	t_offloaded_expect(test, pon, 1, 0);
	t_alloc_bind(pon, 0, 3);
	KUNIT_EXPECT_EQ(test, t_modes[1], ECONET_SCHED_SP4_WRR4);
	KUNIT_EXPECT_EQ(test, t_modes[2], ECONET_SCHED_SP);
	KUNIT_EXPECT_EQ(test, t_modes[3], ECONET_SCHED_SP2_WRR6);
	t_offloaded_expect(test, pon, 0, 0);
	KUNIT_EXPECT_EQ(test, t_sched_sets, 6);
}

static void t_egress_expect(struct kunit *test, struct t_pon *pon, u8 channel,
			    u8 queue, int want)
{
	const struct pon_flow_key key = {};
	struct econet_ppe_egress egress = {};

	t_info.channel = channel;
	t_info.queue = queue;
	KUNIT_EXPECT_EQ(test,
			econet_pon_flow_egress(&pon->eth, pon->netdev, &key,
					       &egress),
			want);
	KUNIT_EXPECT_PTR_EQ(test, t_flow_key, &key);
	if (want)
		return;

	KUNIT_EXPECT_EQ(test, egress.pon_gem, T_GEM_ID);
	KUNIT_EXPECT_EQ(test, egress.channel, channel);
	KUNIT_EXPECT_EQ(test, egress.queue, t_hw_queue[queue]);
}

static void pon_flow_egress_test(struct kunit *test)
{
	struct t_pon *pon = t_pon_start(test);
	u8 queue;

	pon->eth.qdma[ECONET_QDMA_PON].port = netdev_priv(pon->conduit);
	memset(&t_info, 0, sizeof(t_info));
	t_info.gem_id = T_GEM_ID;
	t_info.conduit = pon->conduit;
	set_bit(__LINK_STATE_START, &pon->conduit->state);

	for (queue = 0; queue < ECONET_PON_CONTROL_QUEUE; queue++)
		t_egress_expect(test, pon, T_CHANNEL, queue, 0);
	t_egress_expect(test, pon, T_CHANNEL, ECONET_PON_CONTROL_QUEUE,
			-EOPNOTSUPP);
	t_egress_expect(test, pon, ECONET_PON_OMCI_CHANNEL, 0, -EOPNOTSUPP);

	clear_bit(__LINK_STATE_START, &pon->conduit->state);
}

static void pon_flow_ingress_test(struct kunit *test)
{
	const struct pon_flow_key key = {};
	struct t_pon *pon = t_pon_start(test);
	struct econet_ppe_egress egress = {};

	pon->eth.qdma[ECONET_QDMA_PON].port = netdev_priv(pon->conduit);
	set_bit(__LINK_STATE_START, &pon->conduit->state);
	t_rx_dev = pon->netdev;
	t_rx_info.ifindex = T_RX_IFINDEX;
	t_rx_info.tag.tpid = ETH_P_8021Q;
	t_rx_info.tag.vid = T_RX_VID;

	t_rx_ret = 0;
	KUNIT_ASSERT_EQ(test, econet_pon_flow_ingress(&pon->eth, &init_net, 1,
						      &key, &egress), 0);
	KUNIT_EXPECT_PTR_EQ(test, t_flow_key, &key);
	KUNIT_EXPECT_EQ(test, egress.rx_iif, T_RX_IFINDEX);
	KUNIT_EXPECT_EQ(test, egress.rx_tag.tpid, 0);
	KUNIT_EXPECT_EQ(test, egress.pon_gem, PON_GEM_ANY);

	t_rx_ret = 1;
	KUNIT_ASSERT_EQ(test, econet_pon_flow_ingress(&pon->eth, &init_net, 1,
						      &key, &egress), 0);
	KUNIT_EXPECT_EQ(test, egress.rx_tag.tpid, ETH_P_8021Q);
	KUNIT_EXPECT_EQ(test, egress.rx_tag.vid, T_RX_VID);

	t_rx_ret = -EOPNOTSUPP;
	KUNIT_EXPECT_EQ(test, econet_pon_flow_ingress(&pon->eth, &init_net, 1,
						      &key, &egress),
			-EOPNOTSUPP);
}

static struct kunit_case pon_test_cases[] = {
	KUNIT_CASE_PARAM(pon_sched_mode_test, t_sched_gen_params),
	KUNIT_CASE(pon_sched_refuse_test),
	KUNIT_CASE(pon_sched_destroy_test),
	KUNIT_CASE(pon_sched_session_test),
	KUNIT_CASE(pon_queue_test),
	KUNIT_CASE(pon_control_queue_test),
	KUNIT_CASE(pon_forwarded_queue_test),
	KUNIT_CASE(pon_flow_queue_test),
	KUNIT_CASE(pon_xmit_queue_test),
	KUNIT_CASE(pon_flow_egress_test),
	KUNIT_CASE(pon_flow_ingress_test),
	{}
};

static struct kunit_suite pon_test_suite = {
	.name = "econet_pon",
	.test_cases = pon_test_cases,
};

kunit_test_suite(pon_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 PON conduit");
MODULE_LICENSE("GPL");
