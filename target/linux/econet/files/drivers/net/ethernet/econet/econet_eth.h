/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Hardware facts from https://github.com/cjdelisle/econet_eth
 */

#ifndef ECONET_ETH_H
#define ECONET_ETH_H

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/ethtool.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/irqdomain.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/pkt_sched.h>
#include <linux/ratelimit.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/u64_stats_sync.h>
#include <linux/workqueue.h>

#include "econet_regs.h"

#define ECONET_NUM_QDMA			2
#define ECONET_NUM_PORTS		2
#define ECONET_NUM_RINGS		2
#define ECONET_NUM_CHANNELS		32
#define ECONET_NUM_QUEUES		8
#define ECONET_CONTROL_QUEUE		7
#define ECONET_BULK_QUEUE		0
#define ECONET_LAN_NUM_CHANNELS		6
#define ECONET_LAN_NUM_TXQ		\
	(ECONET_LAN_NUM_CHANNELS * ECONET_TX_NUM_CLASSES)
#define ECONET_LAN_RATE_PERCENT		95
#define ECONET_NUM_FE_RESETS		3
#define ECONET_NUM_RESETS		4
#define ECONET_RESET_QDMA		1
#define ECONET_QDMA_PON			1

#define ECONET_RX_NDESC			128
#define ECONET_TX_NDESC			128
#define ECONET_DONE_NDESC		256
#define ECONET_HWF_NDESC		256
#define ECONET_RX_NUM_REASONS		32
#define ECONET_TX_STOP_THR		8
#define ECONET_TX_WAKE_THR		32

#define ECONET_PON_OMCI_CHANNEL		0

#define ECONET_RX_BUF_SIZE		PAGE_SIZE
#define ECONET_RX_HEADROOM		NET_SKB_PAD
#define ECONET_RX_MAX_LEN		\
	(SKB_WITH_OVERHEAD(ECONET_RX_BUF_SIZE) - ECONET_RX_HEADROOM)
#define ECONET_FRAME_OVERHEAD		\
	(ETH_HLEN + 2 * VLAN_HLEN + ETH_FCS_LEN)
#define ECONET_MAX_MTU			\
	(ECONET_RX_MAX_LEN - ECONET_FRAME_OVERHEAD)

#define ECONET_GDM_FPORT_MASK		\
	(GDM_MYMAC_FPORT_MASK | GDM_BCAST_FPORT_MASK | \
	 GDM_MCAST_FPORT_MASK | GDM_DEFAULT_FPORT_MASK)

enum econet_fport {
	ECONET_FPORT_QDMA0_CPU = 0,
	ECONET_FPORT_GDM1 = 1,
	ECONET_FPORT_GDM2 = 2,
	ECONET_FPORT_PPE = 4,
	ECONET_FPORT_QDMA1_CPU = 5,
	ECONET_FPORT_QDMA_HWF = 6,
};

enum econet_tx_ring_id {
	ECONET_TX_RING_DATA,
	ECONET_TX_RING_OMCI,
};

enum econet_pon_hwirq {
	ECONET_PON_HWIRQ_GPON,
	ECONET_PON_HWIRQ_EPON,
	ECONET_PON_HWIRQ_XPON,
	ECONET_PON_NUM_HWIRQ,
};

enum econet_tx_class {
	ECONET_TX_CLASS_BULK,
	ECONET_TX_CLASS_CONTROL,
	ECONET_TX_NUM_CLASSES,
};

enum econet_sched_mode {
	ECONET_SCHED_WRR,
	ECONET_SCHED_SP,
	ECONET_SCHED_SP1_WRR7,
	ECONET_SCHED_SP2_WRR6,
	ECONET_SCHED_SP3_WRR5,
	ECONET_SCHED_SP4_WRR4,
	ECONET_SCHED_SP5_WRR3,
	ECONET_SCHED_SP6_WRR2,
};

struct dentry;
struct econet_eth;
struct econet_port;
struct econet_ppe;
struct econet_ppe_egress;
struct econet_qdma;
struct pon_flow_key;
struct regmap;

struct econet_sched {
	enum econet_sched_mode mode;
	u8 weight[ECONET_NUM_QUEUES];
};

struct econet_qdma_desc {
	__be32 rsv;
	__be32 ctrl;
	__be32 addr;
	__be32 next;
	__be32 msg[4];
};

struct econet_hwf_desc {
	__be32 word[4];
};

struct econet_rx_reasons {
	struct u64_stats_sync syncp;
	u64_stats_t count[ECONET_RX_NUM_REASONS];
};

struct econet_rx_ring {
	struct econet_qdma_desc *desc;
	struct page_pool *page_pool;
	struct napi_struct napi;
	struct econet_qdma *qdma;
	struct page **page;
	u16 cpu_idx;
	struct econet_rx_reasons reasons;
};

struct econet_tx_totals {
	u64 packets;
	u64 bytes;
};

struct econet_tx_entry {
	struct sk_buff *skb;
	dma_addr_t dma_addr;
	u16 len;
	u16 next;
	bool owned;
	bool omci_shared;
};

struct econet_tx_ring {
	struct econet_qdma_desc *desc;
	struct econet_tx_entry *entry;
	struct econet_tx_totals sent;
	spinlock_t lock;
	u16 free_head;
	u16 free_tail;
	u16 free;
	u16 omci_shared;
};

struct econet_qdma {
	struct econet_rx_ring rx[ECONET_NUM_RINGS];
	struct econet_tx_ring tx[ECONET_NUM_RINGS];
	struct ratelimit_state tx_restart_ratelimit;
	struct ratelimit_state tx_state_ratelimit;
	struct work_struct tx_restart_work;
	struct irq_domain *irq_domain;
	struct napi_struct tx_napi;
	struct econet_port *port;
	struct econet_eth *eth;
	raw_spinlock_t irq_lock;
	void __iomem *regs;
	__be32 *done;
	u32 tx_rate[ECONET_NUM_CHANNELS];
	u32 irq_mask;
	u32 tx_restart_limits;
	u32 tx_close_held;
	u32 tx_close_held_total;
	u8 tx_restart_fails;
	bool tx_stalled;
};

struct econet_port_stats {
	struct u64_stats_sync syncp;
	spinlock_t lock;
	u64 rx_packets;
	u64 tx_packets;
	u64 rx_bytes;
	u64 tx_bytes;
	u64 rx_errors;
	u64 rx_dropped;
	u64 tx_dropped;
	u64 rx_over_errors;
	u64 rx_crc_errors;
	u64 multicast;
};

struct econet_port {
	DECLARE_BITMAP(pon_channels, ECONET_NUM_CHANNELS);
	struct econet_port_stats stats;
	struct econet_tx_totals pon_offload_tx;
	struct notifier_block netdev_nb;
	struct net_device *netdev;
	struct econet_qdma *qdma;
	struct mutex pon_channel_lock;
	struct econet_eth *eth;
	spinlock_t pon_lock;
	void __iomem *regs;
	bool pon_conduit;
	bool pon_rx_stop;
	bool pon_retiring;
	bool pon_open;
	u32 vlan_check;
	u8 id;
};

struct econet_eth {
	struct reset_control_bulk_data rsts[ECONET_NUM_RESETS];
	struct econet_qdma qdma[ECONET_NUM_QDMA];
	struct econet_port *ports[ECONET_NUM_PORTS];
	struct net_device *napi_dev;
	struct econet_ppe *ppe;
	struct dentry *debugfs;
	struct regmap *scu;
	struct device *dev;
	void __iomem *regs;
	void __iomem *gsw;
	int num_rsts;
};

static inline u32 econet_rr(void __iomem *base, u32 reg)
{
	return readl(base + reg);
}

static inline void econet_wr(void __iomem *base, u32 reg, u32 val)
{
	writel(val, base + reg);
}

static inline void econet_rmw(void __iomem *base, u32 reg, u32 mask, u32 val)
{
	econet_wr(base, reg, (econet_rr(base, reg) & ~mask) | val);
}

static inline u32 econet_gdm_fport(u32 fport)
{
	return FIELD_PREP(GDM_MYMAC_FPORT_MASK, fport) |
	       FIELD_PREP(GDM_BCAST_FPORT_MASK, fport) |
	       FIELD_PREP(GDM_MCAST_FPORT_MASK, fport) |
	       FIELD_PREP(GDM_DEFAULT_FPORT_MASK, fport);
}

static inline bool econet_port_is_gdm2(const struct econet_port *port)
{
	return port->id == ECONET_FPORT_GDM2;
}

static inline bool econet_skb_is_control(const struct sk_buff *skb)
{
	return skb->priority == TC_PRIO_CONTROL && !skb->skb_iif;
}

static inline u16 econet_port_queue_get(const struct sk_buff *skb, bool dsa)
{
	u16 channel = dsa ? skb_get_queue_mapping(skb) : 0;
	u16 class = ECONET_TX_CLASS_BULK;

	if (channel >= ECONET_LAN_NUM_CHANNELS)
		channel = 0;

	if (econet_skb_is_control(skb))
		class = ECONET_TX_CLASS_CONTROL;

	return channel * ECONET_TX_NUM_CLASSES + class;
}

static inline u32 econet_port_rate_get(u32 speed)
{
	if (!speed || speed == (u32)SPEED_UNKNOWN)
		return 0;

	return mult_frac(speed * 1000, ECONET_LAN_RATE_PERCENT, 100);
}

static inline u32 econet_port_msg0_get(u16 txq)
{
	u32 queue = ECONET_BULK_QUEUE;

	if (txq % ECONET_TX_NUM_CLASSES == ECONET_TX_CLASS_CONTROL)
		queue = ECONET_CONTROL_QUEUE;

	return FIELD_PREP(QDMA_TX_MSG0_CHANNEL_MASK,
			  txq / ECONET_TX_NUM_CLASSES) |
	       FIELD_PREP(QDMA_TX_MSG0_QUEUE_MASK, queue);
}

int econet_qdma_init(struct econet_eth *eth, struct econet_qdma *qdma,
		     int irq);
struct device *econet_qdma_pon_irq_dev(unsigned int virq);
void econet_qdma_cleanup(struct econet_qdma *qdma);
void econet_qdma_start(struct econet_qdma *qdma);
void econet_qdma_stop(struct econet_qdma *qdma);
u16 econet_qdma_tx_free(struct econet_qdma *qdma);
void econet_qdma_tx_totals_get(struct econet_qdma *qdma,
			       struct econet_tx_totals *totals);
void econet_qdma_data_channels_set(struct econet_qdma *qdma,
				   unsigned int count);
int econet_qdma_xmit(struct econet_qdma *qdma, enum econet_tx_ring_id id,
		     struct sk_buff *skb, u32 msg0);
void econet_qdma_tx_kick(struct econet_qdma *qdma, struct net_device *netdev,
			 unsigned int queue);
void econet_qdma_tx_timeout(struct econet_qdma *qdma,
			    struct net_device *netdev, unsigned int queue);
int econet_qdma_channel_rate_set(struct econet_qdma *qdma, u8 channel,
				 u32 kbps);
int econet_qdma_sched_set(struct econet_qdma *qdma, u8 channel,
			  const struct econet_sched *sched);

int econet_port_alloc(struct econet_eth *eth, struct device_node *np);
int econet_port_register(struct econet_port *port);
void econet_port_tx_totals_get(struct econet_port *port,
			       struct econet_tx_totals *totals);
void econet_port_unregister(struct econet_port *port);
void econet_port_uc_set(struct econet_port *port, const u8 *addr,
			const struct netdev_hw_addr_list *uc);
void econet_port_rx(struct econet_port *port, struct napi_struct *napi,
		    struct sk_buff *skb, u32 msg0, u32 msg1);

#if IS_ENABLED(CONFIG_PON)
int econet_pon_register(struct econet_port *port);
void econet_pon_unregister(struct econet_port *port);
void econet_pon_open(struct econet_port *port);
void econet_pon_stop(struct econet_port *port);
void econet_pon_tx_wake(struct econet_port *port);
void econet_pon_tx_timeout(unsigned int virq, struct net_device *netdev,
			   unsigned int queue);
void econet_pon_rx_set(unsigned int virq, bool on);
void econet_pon_uc_set(unsigned int virq, const u8 *addr,
		       const struct netdev_hw_addr_list *uc);
bool econet_pon_rx(struct econet_port *port, struct napi_struct *napi,
		   struct sk_buff *skb, u32 msg0, u32 msg1);
int econet_pon_flow_egress(struct econet_eth *eth, struct net_device *dev,
			   const struct pon_flow_key *key,
			   struct econet_ppe_egress *egress);
int econet_pon_flow_ingress(struct econet_eth *eth, struct net *net,
			    int ifindex, const struct pon_flow_key *key,
			    struct econet_ppe_egress *egress);
#else
static inline int econet_pon_register(struct econet_port *port)
{
	return 0;
}

static inline void econet_pon_unregister(struct econet_port *port)
{
}

static inline void econet_pon_open(struct econet_port *port)
{
}

static inline void econet_pon_stop(struct econet_port *port)
{
}

static inline void econet_pon_tx_wake(struct econet_port *port)
{
}

static inline bool econet_pon_rx(struct econet_port *port,
				 struct napi_struct *napi,
				 struct sk_buff *skb, u32 msg0, u32 msg1)
{
	return false;
}

static inline int econet_pon_flow_egress(struct econet_eth *eth,
					 struct net_device *dev,
					 const struct pon_flow_key *key,
					 struct econet_ppe_egress *egress)
{
	return -EOPNOTSUPP;
}

static inline int econet_pon_flow_ingress(struct econet_eth *eth,
					  struct net *net, int ifindex,
					  const struct pon_flow_key *key,
					  struct econet_ppe_egress *egress)
{
	return -EOPNOTSUPP;
}
#endif

#endif
