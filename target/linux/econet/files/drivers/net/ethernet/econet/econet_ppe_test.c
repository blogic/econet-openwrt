// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_ppe_init			t_ppe_init
#define econet_ppe_deinit		t_ppe_deinit
#define econet_ppe_arm			t_ppe_arm
#define econet_ppe_disarm		t_ppe_disarm
#define econet_ppe_mtu_update		t_ppe_mtu_update
#define econet_ppe_setup_tc		t_ppe_setup_tc
#define econet_ppe_flow_setup		t_ppe_flow_setup
#define econet_ppe_flow_flush		t_ppe_flow_flush
#define econet_ppe_rx_check		t_ppe_rx_check
#define econet_ppe_pon_hold		t_ppe_pon_hold
#define econet_ppe_pon_update		t_ppe_pon_update
#define econet_ppe_pon_stats_get	t_ppe_pon_stats_get
#define econet_ppe_debugfs_init		t_ppe_debugfs_init
#define econet_pon_flow_egress		t_pon_flow_egress
#define econet_pon_flow_ingress		t_pon_flow_ingress
#define econet_pon_register		t_ppe_pon_register
#define econet_pon_unregister		t_ppe_pon_unregister
#define econet_pon_open			t_ppe_pon_open
#define econet_pon_stop			t_ppe_pon_stop
#define econet_pon_rx			t_ppe_pon_rx
#define econet_port_alloc		t_ppe_port_alloc
#define econet_port_register		t_ppe_port_register
#define econet_port_unregister		t_ppe_port_unregister
#define econet_port_rx			t_ppe_port_rx
#define econet_port_tx_totals_get	t_ppe_port_tx_totals_get
#define econet_port_uc_set		t_ppe_port_uc_set
#define econet_qdma_start		t_ppe_qdma_start
#define econet_qdma_stop		t_ppe_qdma_stop
#define econet_qdma_tx_free		t_ppe_qdma_tx_free
#define econet_qdma_xmit		t_ppe_qdma_xmit
#define econet_qdma_tx_timeout		t_ppe_qdma_tx_timeout
#define econet_qdma_channel_rate_set	t_ppe_qdma_channel_rate_set

#include <kunit/test.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/io.h>
#include <linux/module.h>
#include <net/dsa.h>

static u32 t_readl(const void __iomem *addr);
static void t_writel(u32 val, void __iomem *addr);
static bool t_dsa_user_dev_check(const struct net_device *dev);
static struct dsa_port *t_dsa_port_from_netdev(struct net_device *netdev);
static int t_link_ksettings_get(struct net_device *dev,
				struct ethtool_link_ksettings *ks);

#undef readl
#undef writel
#define readl(addr)			t_readl(addr)
#define writel(val, addr)		t_writel(val, addr)
#define dsa_user_dev_check(dev)		t_dsa_user_dev_check(dev)
#define dsa_port_from_netdev(dev)	t_dsa_port_from_netdev(dev)
#define __ethtool_get_link_ksettings(dev, ks)	t_link_ksettings_get(dev, ks)

#include "econet_ppe.c"
#include "econet_port.c"

#define T_ACCOUNT_BASE		ECONET_PPE_ACCOUNT_BASE(0)
#define T_REGS_LEN		ECONET_PPE_ACCOUNT_BASE(64)
#define T_REG_TX_PKT		(ECONET_PPE_ACCOUNT_BASE(1) + 0x8)
#define T_REG_TX_BYTE		(ECONET_PPE_ACCOUNT_BASE(1) + 0x0)
#define T_REG_RX_PKT		(ECONET_PPE_ACCOUNT_BASE(2) + 0x8)
#define T_REG_RX_BYTE		(ECONET_PPE_ACCOUNT_BASE(2) + 0x0)
#define T_REG_RX_BYTE_HIGH	(ECONET_PPE_ACCOUNT_BASE(2) + 0x4)
#define T_REG_DROP		0x15a4
#define T_FRAME_LEN		1442
#define T_REG_CACHE_CTL		(ECONET_PPE_BASE + REG_PPE_CACHE_CTL)
#define T_REG_GLO_CFG		(ECONET_PPE_BASE + REG_PPE_GLO_CFG)
#define T_REG_CAH_GATE		(ECONET_PPE_BASE + REG_PPE_CAH_GATE)
#define T_REG_GDM1_FWD		ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE)
#define T_GDM1_FWD_CPU		0x03f15555
#define T_FOE_FILL		0xa5
#define T_REG_MTU(_n)		(ECONET_PPE_BASE + REG_PPE_MTU(_n))
#define T_MTU_SMALL		1000
#define T_MTU_CONDUIT		1504
#define T_MTU_LARGE		2000
#define T_REG_TB_CFG		(ECONET_PPE_BASE + REG_PPE_TB_CFG)
#define T_REG_BIND_RATE		(ECONET_PPE_BASE + REG_PPE_BIND_RATE)
#define T_REG_BIND_LIMIT0	(ECONET_PPE_BASE + REG_PPE_BIND_LIMIT0)
#define T_REG_BIND_LIMIT1	(ECONET_PPE_BASE + REG_PPE_BIND_LIMIT1)
#define T_REG_UNBIND_AGE	(ECONET_PPE_BASE + REG_PPE_UNBIND_AGE)
#define T_REG_BIND_AGE0		(ECONET_PPE_BASE + REG_PPE_BIND_AGE0)
#define T_REG_BIND_AGE1		(ECONET_PPE_BASE + REG_PPE_BIND_AGE1)
#define T_TB_CFG_BOOT		0x0301f04c
#define T_TB_CFG_ARMED		0x03000fbc
#define T_BIND_RATE_BOOT	0x00050000

static const u32 t_mtu_boot[ECONET_PPE_MTU_REGS] = {
	0x05ee05ea, 0x05f605f2, 0x000005fa
};

static const u32 t_mtu_conduit[ECONET_PPE_MTU_REGS] = {
	0x05f205ee, 0x05fa05f6, 0x000005fe
};

static const u32 t_mtu_large[ECONET_PPE_MTU_REGS] = {
	0x07e207de, 0x07ea07e6, 0x000007ee
};

static struct {
	u32 regs[T_REGS_LEN / sizeof(u32)];
	struct econet_ppe_foe foe[ECONET_PPE_ENTRIES_MIN];
	struct econet_port lan;
	struct econet_eth eth;
	struct econet_ppe ppe;
	bool cache_stuck;
	struct net_device *netdev;
	struct net_device *user;
	struct dsa_port cpu_port;
	struct dsa_port user_port;
	u32 speed;
	bool qdma_running;
	bool armed_at_qdma_start;
	unsigned int rate_calls;
	u8 rate_channel;
	u32 rate_kbps;
} *t_ctx;

static u32 *t_reg(u32 reg)
{
	return &t_ctx->regs[reg / sizeof(u32)];
}

static u32 t_readl(const void __iomem *addr)
{
	u32 reg = (__force const u8 *)addr - (const u8 *)t_ctx->regs;
	u32 val = *t_reg(reg);

	if (reg >= T_ACCOUNT_BASE)
		*t_reg(reg) = 0;

	return val;
}

static void t_writel(u32 val, void __iomem *addr)
{
	u32 reg = (__force u8 *)addr - (u8 *)t_ctx->regs;

	if (reg == T_REG_CACHE_CTL && !t_ctx->cache_stuck)
		val &= ~PPE_CACHE_CTL_REQ_MASK;

	*t_reg(reg) = val;
}

int econet_pon_flow_egress(struct econet_eth *eth, struct net_device *dev,
			   const struct pon_flow_key *key,
			   struct econet_ppe_egress *egress)
{
	return -EOPNOTSUPP;
}

int econet_pon_flow_ingress(struct econet_eth *eth, struct net *net,
			    int ifindex, const struct pon_flow_key *key,
			    struct econet_ppe_egress *egress)
{
	return -EOPNOTSUPP;
}

int econet_pon_register(struct econet_port *port)
{
	return 0;
}

void econet_pon_unregister(struct econet_port *port)
{
}

void econet_pon_open(struct econet_port *port)
{
}

void econet_pon_stop(struct econet_port *port)
{
}

bool econet_pon_rx(struct econet_port *port, struct napi_struct *napi,
		   struct sk_buff *skb, u32 msg0, u32 msg1)
{
	return false;
}

void econet_qdma_start(struct econet_qdma *qdma)
{
	t_ctx->armed_at_qdma_start = t_ctx->ppe.armed;
	t_ctx->qdma_running = true;
}

void econet_qdma_stop(struct econet_qdma *qdma)
{
	t_ctx->qdma_running = false;
}

u16 econet_qdma_tx_free(struct econet_qdma *qdma)
{
	return 0;
}

int econet_qdma_xmit(struct econet_qdma *qdma, enum econet_tx_ring_id id,
		     struct sk_buff *skb, u32 msg0)
{
	return -EOPNOTSUPP;
}

void econet_qdma_tx_timeout(struct econet_qdma *qdma,
			    struct net_device *netdev, unsigned int queue)
{
}

int econet_qdma_channel_rate_set(struct econet_qdma *qdma, u8 channel,
				 u32 kbps)
{
	t_ctx->rate_calls++;
	t_ctx->rate_channel = channel;
	t_ctx->rate_kbps = kbps;

	return 0;
}

static bool t_dsa_user_dev_check(const struct net_device *dev)
{
	return dev && dev == t_ctx->user;
}

static struct dsa_port *t_dsa_port_from_netdev(struct net_device *netdev)
{
	if (!netdev || netdev != t_ctx->user)
		return ERR_PTR(-ENODEV);

	return &t_ctx->user_port;
}

static int t_link_ksettings_get(struct net_device *dev,
				struct ethtool_link_ksettings *ks)
{
	memset(ks, 0, sizeof(*ks));
	ks->base.speed = t_ctx->speed;

	return 0;
}

static void t_frames_send(u32 packets, u32 dropped)
{
	*t_reg(T_REG_TX_PKT) += packets;
	*t_reg(T_REG_TX_BYTE) += packets * T_FRAME_LEN;
	*t_reg(T_REG_DROP) += dropped;
}

static void t_tx_expect(struct kunit *test, u64 sent, u64 dropped, u64 bytes)
{
	struct pon_conduit_stats stats = {};

	econet_ppe_pon_stats_get(&t_ctx->ppe, &stats);
	KUNIT_EXPECT_EQ(test, stats.tx_packets, sent);
	KUNIT_EXPECT_EQ(test, stats.tx_dropped, dropped);
	KUNIT_EXPECT_EQ(test, stats.tx_bytes, bytes);
	KUNIT_EXPECT_EQ(test, stats.rx_packets, 0);
	KUNIT_EXPECT_EQ(test, stats.rx_bytes, 0);
}

static void t_accounts_start(u32 dropped)
{
	t_frames_send(7, dropped);
	econet_ppe_accounts_init(&t_ctx->ppe);
}

static void ppe_tx_drops_test(struct kunit *test)
{
	t_accounts_start(5111);
	t_tx_expect(test, 0, 0, 0);

	t_frames_send(100, 40);
	t_tx_expect(test, 60, 40, 100 * T_FRAME_LEN);
	t_tx_expect(test, 60, 40, 100 * T_FRAME_LEN);

	t_frames_send(10, 0);
	t_tx_expect(test, 70, 40, 110 * T_FRAME_LEN);

	t_frames_send(5, 5);
	t_tx_expect(test, 70, 45, 115 * T_FRAME_LEN);
}

static void ppe_tx_drops_wrap_test(struct kunit *test)
{
	t_accounts_start(U32_MAX - 9);

	t_frames_send(100, 30);
	KUNIT_ASSERT_EQ(test, *t_reg(T_REG_DROP), 20);
	t_tx_expect(test, 70, 30, 100 * T_FRAME_LEN);
}

static void ppe_tx_drops_late_test(struct kunit *test)
{
	t_accounts_start(0);

	t_frames_send(10, 0);
	t_tx_expect(test, 10, 0, 10 * T_FRAME_LEN);

	t_frames_send(0, 3);
	t_tx_expect(test, 10, 0, 10 * T_FRAME_LEN);

	t_frames_send(5, 0);
	t_tx_expect(test, 12, 3, 15 * T_FRAME_LEN);
}

static void ppe_tx_drops_excess_test(struct kunit *test)
{
	t_accounts_start(0);

	t_frames_send(0, 20);
	t_tx_expect(test, 0, 0, 0);

	t_frames_send(15, 0);
	t_tx_expect(test, 0, 15, 15 * T_FRAME_LEN);

	t_frames_send(15, 0);
	t_tx_expect(test, 10, 20, 30 * T_FRAME_LEN);
}

static void ppe_rx_test(struct kunit *test)
{
	struct pon_conduit_stats stats = {};

	*t_reg(T_REG_RX_PKT) = 9;
	t_accounts_start(0);

	*t_reg(T_REG_RX_PKT) = 100;
	*t_reg(T_REG_RX_BYTE) = 100 * T_FRAME_LEN;
	t_frames_send(0, 10);
	econet_ppe_pon_stats_get(&t_ctx->ppe, &stats);
	KUNIT_EXPECT_EQ(test, stats.rx_packets, 100);
	KUNIT_EXPECT_EQ(test, stats.rx_bytes, 100 * T_FRAME_LEN);
	KUNIT_EXPECT_EQ(test, stats.tx_packets, 0);
	KUNIT_EXPECT_EQ(test, stats.tx_dropped, 0);

	*t_reg(T_REG_RX_PKT) = 1;
	*t_reg(T_REG_RX_BYTE_HIGH) = 1;
	econet_ppe_pon_stats_get(&t_ctx->ppe, &stats);
	KUNIT_EXPECT_EQ(test, stats.rx_packets, 101);
	KUNIT_EXPECT_EQ(test, stats.rx_bytes,
			BIT_ULL(32) + 100 * T_FRAME_LEN);
}

static void ppe_account_work_test(struct kunit *test)
{
	t_accounts_start(0);

	t_frames_send(100, 40);
	econet_ppe_account_work(&t_ctx->ppe.account_work.work);
	KUNIT_EXPECT_TRUE(test,
			  cancel_delayed_work_sync(&t_ctx->ppe.account_work));
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_TX_PKT), 0);

	t_frames_send(10, 0);
	t_tx_expect(test, 70, 40, 110 * T_FRAME_LEN);
}

static void t_arm_setup(struct kunit *test, bool lan_running)
{
	struct econet_ppe *ppe = &t_ctx->ppe;
	struct net_device *lan_dev;

	lan_dev = kunit_kzalloc(test, sizeof(*lan_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lan_dev);
	if (lan_running)
		set_bit(__LINK_STATE_START, &lan_dev->state);

	t_ctx->lan.netdev = lan_dev;
	t_ctx->eth.qdma[ECONET_PPE_LAN_QDMA].port = &t_ctx->lan;

	mutex_init(&ppe->arm_lock);
	spin_lock_init(&ppe->lock);
	INIT_WORK(&ppe->fault_work, econet_ppe_fault_work);
	econet_ppe_accounts_init(ppe);
	ppe->regs = t_ctx->eth.regs + ECONET_PPE_BASE;
	ppe->foe = t_ctx->foe;
	ppe->foe_entries = ARRAY_SIZE(t_ctx->foe);
	memset(t_ctx->foe, T_FOE_FILL, sizeof(t_ctx->foe));
	*t_reg(T_REG_GDM1_FWD) = T_GDM1_FWD_CPU;
}

static void t_engine_off_expect(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, t_ctx->ppe.armed);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_GDM1_FWD), T_GDM1_FWD_CPU);
	KUNIT_EXPECT_FALSE(test, *t_reg(T_REG_GLO_CFG) & PPE_GLO_CFG_EN_MASK);
	KUNIT_EXPECT_FALSE(test,
			   cancel_delayed_work_sync(&t_ctx->ppe.account_work));
}

static void ppe_arm_test(struct kunit *test)
{
	u32 fwd = (T_GDM1_FWD_CPU & ~ECONET_GDM_FPORT_MASK) |
		  econet_gdm_fport(ECONET_FPORT_PPE);

	t_arm_setup(test, true);

	econet_ppe_arm(&t_ctx->ppe);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_GDM1_FWD), fwd);
	KUNIT_EXPECT_TRUE(test, *t_reg(T_REG_GLO_CFG) & PPE_GLO_CFG_EN_MASK);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_CAH_GATE),
			ECONET_PPE_CAH_GATE_CHIP8);
	KUNIT_EXPECT_TRUE(test, mem_is_zero(t_ctx->foe, sizeof(t_ctx->foe)));

	econet_ppe_arm(&t_ctx->ppe);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_GDM1_FWD), fwd);

	econet_ppe_disarm(&t_ctx->ppe);
	t_engine_off_expect(test);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_CAH_GATE), 0);

	econet_ppe_arm(&t_ctx->ppe);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_GDM1_FWD), fwd);
	econet_ppe_disarm(&t_ctx->ppe);
}

static void ppe_arm_cache_stuck_test(struct kunit *test)
{
	t_arm_setup(test, true);
	t_ctx->cache_stuck = true;

	econet_ppe_arm(&t_ctx->ppe);
	t_engine_off_expect(test);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_CAH_GATE), 0);
}

static void ppe_arm_lan_down_test(struct kunit *test)
{
	t_arm_setup(test, false);

	econet_ppe_arm(&t_ctx->ppe);
	t_engine_off_expect(test);
	KUNIT_EXPECT_NULL(test, memchr_inv(t_ctx->foe, T_FOE_FILL,
					   sizeof(t_ctx->foe)));
}

static void ppe_arm_fault_test(struct kunit *test)
{
	t_arm_setup(test, true);
	t_ctx->ppe.fault = true;

	econet_ppe_arm(&t_ctx->ppe);
	t_engine_off_expect(test);

	econet_ppe_fault_work(&t_ctx->ppe.fault_work);
	KUNIT_EXPECT_FALSE(test, t_ctx->ppe.fault);
	econet_ppe_arm(&t_ctx->ppe);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);
	econet_ppe_disarm(&t_ctx->ppe);
}

static void ppe_age_cfg_test(struct kunit *test)
{
	t_arm_setup(test, true);
	*t_reg(T_REG_TB_CFG) = T_TB_CFG_BOOT;
	*t_reg(T_REG_BIND_RATE) = T_BIND_RATE_BOOT;

	econet_ppe_arm(&t_ctx->ppe);
	KUNIT_ASSERT_TRUE(test, t_ctx->ppe.armed);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_TB_CFG), T_TB_CFG_ARMED);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_UNBIND_AGE), 0x03e80003);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_AGE0), 0x0001000c);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_AGE1), 0x00010007);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_LIMIT0), 0x3fff3fff);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_LIMIT1), 0x00013fff);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_RATE), 0x0000001e);

	econet_ppe_disarm(&t_ctx->ppe);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_TB_CFG), T_TB_CFG_BOOT);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_UNBIND_AGE), 0);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_AGE0), 0);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_AGE1), 0);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_LIMIT0), 0);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_BIND_RATE), T_BIND_RATE_BOOT);
}

static void t_mtu_expect(struct kunit *test, const u32 *val)
{
	int i;

	for (i = 0; i < ECONET_PPE_MTU_REGS; i++)
		KUNIT_EXPECT_EQ(test, *t_reg(T_REG_MTU(i)), val[i]);
}

static void ppe_mtu_test(struct kunit *test)
{
	struct econet_ppe *ppe = &t_ctx->ppe;
	int i;

	t_arm_setup(test, true);
	t_ctx->eth.ports[0] = &t_ctx->lan;
	for (i = 0; i < ECONET_PPE_MTU_REGS; i++)
		*t_reg(T_REG_MTU(i)) = t_mtu_boot[i];

	t_ctx->lan.netdev->mtu = T_MTU_CONDUIT;
	econet_ppe_arm(ppe);
	KUNIT_ASSERT_TRUE(test, ppe->armed);
	t_mtu_expect(test, t_mtu_conduit);

	t_ctx->lan.netdev->mtu = T_MTU_LARGE;
	econet_ppe_mtu_update(ppe);
	t_mtu_expect(test, t_mtu_large);

	econet_ppe_disarm(ppe);
	t_mtu_expect(test, t_mtu_boot);
	econet_ppe_mtu_update(ppe);
	t_mtu_expect(test, t_mtu_boot);

	t_ctx->lan.netdev->mtu = T_MTU_SMALL;
	for (i = 0; i < ECONET_PPE_MTU_REGS; i++)
		*t_reg(T_REG_MTU(i)) = 0;
	econet_ppe_arm(ppe);
	t_mtu_expect(test, t_mtu_boot);
	econet_ppe_disarm(ppe);
}

static struct econet_port *t_port_setup(struct kunit *test)
{
	struct net_device *netdev;
	struct econet_port *port;
	int i;

	t_arm_setup(test, false);
	for (i = 0; i < ECONET_PPE_MTU_REGS; i++)
		*t_reg(T_REG_MTU(i)) = t_mtu_boot[i];

	netdev = alloc_etherdev_mqs(sizeof(*port), ECONET_LAN_NUM_TXQ, 1);
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	t_ctx->netdev = netdev;
	netdev->features |= NETIF_F_HW_TC;

	port = netdev_priv(netdev);
	port->netdev = netdev;
	port->eth = &t_ctx->eth;
	port->qdma = &t_ctx->eth.qdma[ECONET_PPE_LAN_QDMA];
	port->id = ECONET_FPORT_GDM1;
	port->regs = t_ctx->eth.regs + ECONET_GDM1_BASE;
	port->netdev_nb.notifier_call = econet_port_netdev_event;
	port->qdma->port = port;
	t_ctx->eth.ports[0] = port;
	t_ctx->eth.ppe = &t_ctx->ppe;

	return port;
}

static int t_port_open(struct econet_port *port)
{
	set_bit(__LINK_STATE_START, &port->netdev->state);

	return econet_port_open(port->netdev);
}

static void t_port_stop(struct econet_port *port)
{
	econet_port_stop(port->netdev);
	clear_bit(__LINK_STATE_START, &port->netdev->state);
}

static int t_port_event(struct econet_port *port, unsigned long event,
			struct net_device *dev)
{
	struct netdev_notifier_info info = { .dev = dev };

	return econet_port_netdev_event(&port->netdev_nb, event, &info);
}

static void port_open_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);
	u32 fwd = (T_GDM1_FWD_CPU & ~ECONET_GDM_FPORT_MASK) |
		  econet_gdm_fport(ECONET_FPORT_PPE);

	KUNIT_EXPECT_EQ(test, t_port_open(port), 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->qdma_running);
	KUNIT_EXPECT_FALSE(test, t_ctx->armed_at_qdma_start);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);
	KUNIT_EXPECT_EQ(test, *t_reg(T_REG_GDM1_FWD), fwd);

	t_port_stop(port);
	KUNIT_EXPECT_FALSE(test, t_ctx->qdma_running);
	t_engine_off_expect(test);
}

static void port_open_stuck_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);

	t_ctx->cache_stuck = true;
	KUNIT_EXPECT_EQ(test, t_port_open(port), 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->qdma_running);
	t_engine_off_expect(test);
	t_port_stop(port);
}

static void port_open_fault_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);

	KUNIT_ASSERT_EQ(test, t_port_open(port), 0);
	t_ctx->ppe.fault = true;
	econet_ppe_fault_work(&t_ctx->ppe.fault_work);
	t_engine_off_expect(test);

	t_port_stop(port);
	KUNIT_EXPECT_EQ(test, t_port_open(port), 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);

	t_ctx->ppe.fault = true;
	t_port_stop(port);
	KUNIT_EXPECT_FALSE(test, t_ctx->ppe.fault);
	KUNIT_EXPECT_EQ(test, t_port_open(port), 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->ppe.armed);
	t_port_stop(port);
}

static void port_mtu_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);
	u32 len;

	KUNIT_ASSERT_EQ(test, t_port_open(port), 0);
	t_mtu_expect(test, t_mtu_boot);

	KUNIT_EXPECT_EQ(test, econet_port_mtu_change(port->netdev,
						     T_MTU_LARGE), 0);
	t_mtu_expect(test, t_mtu_large);
	len = *t_reg(ECONET_GDM1_BASE + REG_GDM_LEN_CFG);
	KUNIT_EXPECT_EQ(test, FIELD_GET(GDM_LONG_LEN_MASK, len),
			T_MTU_LARGE + ECONET_FRAME_OVERHEAD);

	t_port_stop(port);
	t_mtu_expect(test, t_mtu_boot);
}

static void port_features_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);
	struct econet_ppe *ppe = &t_ctx->ppe;
	struct econet_ppe_flow *flow;
	u32 gen = ppe->flush_gen;

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flow);
	flow->cookie = 1;
	flow->index = ECONET_PPE_FOE_INDEX_NONE;
	hash_add(ppe->flows, &flow->cookie_node, flow->cookie);
	hash_add(ppe->tuples, &flow->tuple_node,
		 econet_ppe_tuple_hash(&flow->foe));

	KUNIT_EXPECT_EQ(test, t_port_event(port, NETDEV_FEAT_CHANGE,
					   port->netdev), NOTIFY_DONE);
	KUNIT_EXPECT_FALSE(test, hash_empty(ppe->flows));

	port->netdev->features &= ~NETIF_F_HW_TC;
	KUNIT_EXPECT_EQ(test, t_port_event(port, NETDEV_FEAT_CHANGE,
					   port->netdev), NOTIFY_OK);
	KUNIT_EXPECT_TRUE(test, hash_empty(ppe->flows));
	KUNIT_EXPECT_EQ(test, ppe->flush_gen, gen + 1);
}

static void t_user_setup(struct econet_port *port, int index)
{
	t_ctx->user = alloc_etherdev(0);
	t_ctx->cpu_port.conduit = port->netdev;
	t_ctx->user_port.cpu_dp = &t_ctx->cpu_port;
	t_ctx->user_port.index = index;
}

static void t_user_link_set(bool up, u32 speed)
{
	struct net_device *user = t_ctx->user;

	t_ctx->speed = speed;
	if (up) {
		set_bit(__LINK_STATE_START, &user->state);
		clear_bit(__LINK_STATE_NOCARRIER, &user->state);
	} else {
		set_bit(__LINK_STATE_NOCARRIER, &user->state);
	}
}

static void port_rate_test(struct kunit *test)
{
	struct econet_port *port = t_port_setup(test);
	struct net_device *other;

	t_user_setup(port, 2);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx->user);

	t_user_link_set(true, SPEED_1000);
	KUNIT_EXPECT_EQ(test, t_port_event(port, NETDEV_CHANGE, t_ctx->user),
			NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_channel, 2);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_kbps, 950000);

	t_user_link_set(true, SPEED_100);
	t_port_event(port, NETDEV_CHANGE, t_ctx->user);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_kbps, 95000);

	t_user_link_set(false, SPEED_100);
	t_port_event(port, NETDEV_CHANGE, t_ctx->user);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_kbps, 0);

	t_user_link_set(true, SPEED_1000);
	clear_bit(__LINK_STATE_START, &t_ctx->user->state);
	t_port_event(port, NETDEV_DOWN, t_ctx->user);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_kbps, 0);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_calls, 4);

	other = t_ctx->netdev;
	KUNIT_EXPECT_EQ(test, t_port_event(port, NETDEV_CHANGE, other),
			NOTIFY_DONE);
	t_ctx->user_port.index = ECONET_LAN_NUM_CHANNELS;
	KUNIT_EXPECT_EQ(test, t_port_event(port, NETDEV_CHANGE, t_ctx->user),
			NOTIFY_DONE);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_calls, 4);
}

static int econet_ppe_test_init(struct kunit *test)
{
	t_ctx = kunit_kzalloc(test, sizeof(*t_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx);
	t_ctx->eth.regs = (__force void __iomem *)t_ctx->regs;
	t_ctx->ppe.eth = &t_ctx->eth;

	return 0;
}

static void econet_port_test_exit(struct kunit *test)
{
	if (!t_ctx)
		return;

	cancel_delayed_work_sync(&t_ctx->ppe.account_work);
	if (t_ctx->user)
		free_netdev(t_ctx->user);
	if (t_ctx->netdev)
		free_netdev(t_ctx->netdev);
}

static bool t_own_addr(const u8 *addr)
{
	u32 lsb = *t_reg(ECONET_GDM2_BASE + REG_GDM_MAC_LSB);
	u32 msb = *t_reg(ECONET_GDM2_BASE + REG_GDM_MAC_MSB);
	u8 cmp = FIELD_GET(GDM_MAC_BYTE5_CMP_MASK, msb);

	return get_unaligned_be16(addr) == (msb & U16_MAX) &&
	       get_unaligned_be24(addr + 2) == lsb >> 8 &&
	       !((addr[5] ^ lsb) & cmp);
}

static void port_uc_test(struct kunit *test)
{
	struct sockaddr_storage pon = {
		.__data = { 0x02, 0x10, 0xab, 0xa3, 0xbe, 0xb8 },
	};
	const u8 near[ETH_ALEN] = { 0x02, 0x10, 0xab, 0xa3, 0xbe, 0xbc };
	const u8 other[ETH_ALEN] = { 0x02, 0x10, 0xab, 0xa3, 0xbe, 0xb9 };
	const u8 far[ETH_ALEN] = { 0x02, 0x60, 0xab, 0xa3, 0xbe, 0xb9 };
	struct econet_port *port = t_port_setup(test);
	struct net_device *netdev = port->netdev;

	port->id = ECONET_FPORT_GDM2;
	port->regs = t_ctx->eth.regs + ECONET_GDM2_BASE;
	spin_lock_init(&netdev->addr_list_lock);
	*t_reg(ECONET_GDM2_BASE + REG_GDM_MAC_MSB) = GDM_MAC_BYTE5_CMP_MASK;

	KUNIT_ASSERT_EQ(test, econet_port_mac_addr_set(netdev, &pon), 0);
	econet_port_uc_set(port, netdev->dev_addr, &netdev->uc);
	KUNIT_EXPECT_TRUE(test, t_own_addr(pon.__data));
	KUNIT_EXPECT_FALSE(test, t_own_addr(near));

	KUNIT_ASSERT_EQ(test, dev_uc_add(netdev, far), 0);
	KUNIT_ASSERT_EQ(test, dev_uc_add(netdev, near), 0);
	econet_port_uc_set(port, netdev->dev_addr, &netdev->uc);
	KUNIT_EXPECT_TRUE(test, t_own_addr(pon.__data));
	KUNIT_EXPECT_TRUE(test, t_own_addr(near));
	KUNIT_EXPECT_FALSE(test, t_own_addr(other));
	KUNIT_EXPECT_FALSE(test, t_own_addr(far));

	KUNIT_ASSERT_EQ(test, econet_port_mac_addr_set(netdev, &pon), 0);
	KUNIT_EXPECT_TRUE(test, t_own_addr(near));
	KUNIT_EXPECT_FALSE(test, t_own_addr(other));

	KUNIT_ASSERT_EQ(test, dev_uc_del(netdev, near), 0);
	econet_port_uc_set(port, netdev->dev_addr, &netdev->uc);
	KUNIT_EXPECT_FALSE(test, t_own_addr(near));
	dev_uc_flush(netdev);
}

static struct kunit_case econet_ppe_test_cases[] = {
	KUNIT_CASE(ppe_tx_drops_test),
	KUNIT_CASE(ppe_tx_drops_wrap_test),
	KUNIT_CASE(ppe_tx_drops_late_test),
	KUNIT_CASE(ppe_tx_drops_excess_test),
	KUNIT_CASE(ppe_rx_test),
	KUNIT_CASE(ppe_account_work_test),
	KUNIT_CASE(ppe_arm_test),
	KUNIT_CASE(ppe_arm_cache_stuck_test),
	KUNIT_CASE(ppe_arm_lan_down_test),
	KUNIT_CASE(ppe_arm_fault_test),
	KUNIT_CASE(ppe_mtu_test),
	KUNIT_CASE(ppe_age_cfg_test),
	{}
};

static struct kunit_suite econet_ppe_test_suite = {
	.name = "econet_ppe",
	.init = econet_ppe_test_init,
	.test_cases = econet_ppe_test_cases,
};

static struct kunit_case econet_port_test_cases[] = {
	KUNIT_CASE(port_open_test),
	KUNIT_CASE(port_open_stuck_test),
	KUNIT_CASE(port_open_fault_test),
	KUNIT_CASE(port_mtu_test),
	KUNIT_CASE(port_features_test),
	KUNIT_CASE(port_rate_test),
	KUNIT_CASE(port_uc_test),
	{}
};

static struct kunit_suite econet_port_test_suite = {
	.name = "econet_port",
	.init = econet_ppe_test_init,
	.exit = econet_port_test_exit,
	.test_cases = econet_port_test_cases,
};

kunit_test_suites(&econet_ppe_test_suite, &econet_port_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 PPE and port open path");
MODULE_LICENSE("GPL");
