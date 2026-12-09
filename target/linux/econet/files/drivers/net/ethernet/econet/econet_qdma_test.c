// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_pon_flow_egress		t_qdma_pon_flow_egress
#define econet_pon_flow_ingress		t_qdma_pon_flow_ingress
#define econet_pon_open			t_qdma_pon_open
#define econet_pon_register		t_qdma_pon_register
#define econet_pon_rx			t_qdma_pon_rx
#define econet_pon_rx_set		t_qdma_pon_rx_set
#define econet_pon_stop			t_qdma_pon_stop
#define econet_pon_tx_timeout		t_qdma_pon_tx_timeout
#define econet_pon_tx_wake		t_qdma_pon_tx_wake
#define econet_pon_uc_set		t_qdma_pon_uc_set
#define econet_pon_unregister		t_qdma_pon_unregister
#define econet_port_rx			t_qdma_port_rx
#define econet_port_tx_totals_get	t_qdma_port_tx_totals_get
#define econet_port_uc_set		t_qdma_port_uc_set
#define econet_ppe_flow_flush		t_qdma_ppe_flow_flush
#define econet_ppe_flow_setup		t_qdma_ppe_flow_setup
#define econet_ppe_pon_stats_get	t_qdma_ppe_pon_stats_get
#define econet_ppe_pon_update		t_qdma_ppe_pon_update
#define econet_ppe_rx_check		t_qdma_ppe_rx_check
#define econet_qdma_channel_rate_set	t_qdma_channel_rate_set
#define econet_qdma_cleanup		t_qdma_cleanup
#define econet_qdma_data_channels_set	t_qdma_data_channels_set
#define econet_qdma_init		t_qdma_init
#define econet_qdma_pon_irq_dev		t_qdma_pon_irq_dev
#define econet_qdma_sched_set		t_qdma_sched_set
#define econet_qdma_start		t_qdma_start
#define econet_qdma_stop		t_qdma_stop
#define econet_qdma_tx_free		t_qdma_tx_free
#define econet_qdma_tx_kick		t_qdma_tx_kick
#define econet_qdma_tx_timeout		t_qdma_tx_timeout
#define econet_qdma_tx_totals_get	t_qdma_tx_totals_get
#define econet_qdma_xmit		t_qdma_xmit

#include <kunit/test.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <net/page_pool/helpers.h>
#include <net/pon.h>

static u32 t_readl(const void __iomem *addr);
static void t_writel(u32 val, void __iomem *addr);

#define T_DMA_ADDR			0x1000

static dma_addr_t t_dma_map_single(struct device *dev, void *data, size_t len,
				   enum dma_data_direction dir)
{
	return T_DMA_ADDR;
}

static void t_dma_unmap_single(struct device *dev, dma_addr_t addr, size_t len,
			       enum dma_data_direction dir)
{
}

#undef readl
#undef writel
#undef dma_map_single
#undef dma_unmap_single
#define readl(addr)			t_readl(addr)
#define writel(val, addr)		t_writel(val, addr)
#define dma_map_single			t_dma_map_single
#define dma_unmap_single		t_dma_unmap_single
#define dma_mapping_error(dev, addr)	0

#include "econet_qdma.c"
#include "econet_pon.c"

#define T_REGS_LEN			0x1000
#define T_FRAME_LEN			64
#define T_RING				ECONET_TX_RING_DATA
#define T_MSG0				FIELD_PREP(QDMA_TX_MSG0_CHANNEL_MASK, 1)

struct t_ctx {
	u32 regs[2 * T_REGS_LEN / sizeof(u32)];
	struct econet_ppe ppe;
	struct econet_eth eth;
	struct econet_port *port;
	struct econet_qdma *qdma;
	unsigned int freed;
	unsigned int queued;
	unsigned int dma_stops;
	u16 rate_pir[ECONET_NUM_CHANNELS];
	u16 rate_pbs[ECONET_NUM_CHANNELS];
	unsigned int rate_writes;
	bool rate_busy;
	bool dma_busy;
};

static struct t_ctx *t_ctx;

static u32 t_reg(u32 reg)
{
	return t_ctx->regs[reg / sizeof(u32)];
}

static void t_reg_set(u32 reg, u32 val)
{
	t_ctx->regs[reg / sizeof(u32)] = val;
}

static u32 t_readl(const void __iomem *addr)
{
	u32 reg = (__force const u8 *)addr - (const u8 *)t_ctx->regs;
	u32 val = t_reg(reg);

	if (reg == REG_QDMA_GLOBAL_CFG && t_ctx->dma_busy)
		val |= QDMA_CFG_TX_DMA_BUSY_MASK;

	return val;
}

static void t_done_pop(u32 count)
{
	u32 state = t_reg(REG_QDMA_DONE_STATE);
	u32 head = FIELD_GET(QDMA_DONE_HEAD_MASK, state);
	u32 len = FIELD_GET(QDMA_DONE_LEN_MASK, state);

	t_reg_set(REG_QDMA_DONE_STATE,
		  FIELD_PREP(QDMA_DONE_HEAD_MASK,
			     (head + count) % ECONET_DONE_NDESC) |
		  FIELD_PREP(QDMA_DONE_LEN_MASK, len - count));
}

static u32 t_rate_param(u32 val)
{
	u32 channel = FIELD_GET(QDMA_TX_RATE_PARAM_CHANNEL_MASK, val);
	u16 value = FIELD_GET(QDMA_TX_RATE_PARAM_VALUE_MASK, val);

	t_ctx->rate_writes++;

	if (FIELD_GET(QDMA_TX_RATE_PARAM_TYPE_MASK, val) == ECONET_RATE_PARAM_PIR)
		t_ctx->rate_pir[channel] = value;
	else
		t_ctx->rate_pbs[channel] = value;

	if (t_ctx->rate_busy)
		return val;

	return val | QDMA_TX_RATE_PARAM_DONE_MASK;
}

static void t_writel(u32 val, void __iomem *addr)
{
	u32 reg = (__force u8 *)addr - (u8 *)t_ctx->regs;

	if (reg == REG_QDMA_GLOBAL_CFG && !(val & QDMA_CFG_TX_DMA_EN_MASK))
		t_ctx->dma_stops++;

	if (reg == REG_QDMA_TX_RATE_PARAM)
		val = t_rate_param(val);

	if (reg == REG_QDMA_DONE_POP)
		t_done_pop(val);
	else
		t_reg_set(reg, val);
}

void econet_port_uc_set(struct econet_port *port, const u8 *addr,
			const struct netdev_hw_addr_list *uc)
{
}

void econet_port_rx(struct econet_port *port, struct napi_struct *napi,
		    struct sk_buff *skb, u32 msg0, u32 msg1)
{
}

void econet_ppe_flow_flush(struct econet_ppe *ppe, u16 gem)
{
}

int econet_ppe_flow_setup(enum tc_setup_type type, void *type_data,
			  void *cb_priv)
{
	return -EOPNOTSUPP;
}

static struct econet_tx_totals t_offered;
static struct econet_tx_totals t_gdm;

void econet_ppe_pon_stats_get(struct econet_ppe *ppe,
			      struct pon_conduit_stats *stats)
{
	stats->tx_packets = t_offered.packets;
	stats->tx_bytes = t_offered.bytes;
}

void econet_port_tx_totals_get(struct econet_port *port,
			       struct econet_tx_totals *totals)
{
	*totals = t_gdm;
}

void econet_ppe_pon_update(struct econet_ppe *ppe)
{
}

void econet_ppe_rx_check(struct econet_ppe *ppe, const struct sk_buff *skb,
			 u32 msg1)
{
}

static void t_skb_destruct(struct sk_buff *skb)
{
	t_ctx->freed++;
}

static enum econet_tx_ring_id t_ring_of(u32 msg0)
{
	return msg0 & QDMA_TX_MSG0_OAM_MASK ? ECONET_TX_RING_OMCI :
					      ECONET_TX_RING_DATA;
}

static int t_xmit_from(struct kunit *test, u32 msg0, u32 priority, int iif)
{
	struct sk_buff *skb = alloc_skb(T_FRAME_LEN, GFP_KERNEL);
	int err;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, T_FRAME_LEN);
	skb->priority = priority;
	skb->skb_iif = iif;
	skb->destructor = t_skb_destruct;

	err = econet_qdma_xmit(t_ctx->qdma, t_ring_of(msg0), skb, msg0);
	if (!err) {
		t_ctx->queued++;
		return 0;
	}

	skb->destructor = NULL;
	kfree_skb(skb);

	return err;
}

static int t_xmit_prio(struct kunit *test, u32 msg0, u32 priority)
{
	return t_xmit_from(test, msg0, priority, 0);
}

static int t_xmit_msg(struct kunit *test, u32 msg0)
{
	return t_xmit_prio(test, msg0, TC_PRIO_BESTEFFORT);
}

static int t_xmit(struct kunit *test)
{
	return t_xmit_msg(test, T_MSG0);
}

static void t_xmit_many(struct kunit *test, unsigned int count)
{
	while (count--)
		KUNIT_ASSERT_EQ(test, t_xmit(test), 0);
}

static u16 t_ring_fetch(enum econet_tx_ring_id id)
{
	u16 idx = t_reg(REG_QDMA_TX_HW_IDX(id));

	t_reg_set(REG_QDMA_TX_HW_IDX(id), t_ctx->qdma->tx[id].entry[idx].next);

	return idx;
}

static u16 t_fetch(void)
{
	return t_ring_fetch(T_RING);
}

static void t_ring_done_post(enum econet_tx_ring_id id, u16 idx)
{
	u32 state = t_reg(REG_QDMA_DONE_STATE);
	u32 head = FIELD_GET(QDMA_DONE_HEAD_MASK, state);
	u32 len = FIELD_GET(QDMA_DONE_LEN_MASK, state);

	t_ctx->qdma->done[(head + len) % ECONET_DONE_NDESC] =
		cpu_to_be32(FIELD_PREP(QDMA_DONE_RING_MASK, id) |
			    FIELD_PREP(QDMA_DONE_DESC_MASK, idx));
	t_reg_set(REG_QDMA_DONE_STATE,
		  state + FIELD_PREP(QDMA_DONE_LEN_MASK, 1));
}

static void t_done_post(u16 idx)
{
	t_ring_done_post(T_RING, idx);
}

static void t_poll(void)
{
	econet_qdma_tx_done(t_ctx->qdma, ECONET_DONE_NDESC);
}

static void t_restart(void)
{
	WRITE_ONCE(t_ctx->qdma->tx_stalled, true);
	econet_qdma_tx_restart_work(&t_ctx->qdma->tx_restart_work);
}

static void t_chain_check(struct kunit *test)
{
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	DECLARE_BITMAP(seen, ECONET_TX_NDESC) = {};
	u16 idx = ring->free_head;
	int i;

	for (i = 0; i < ring->free; i++) {
		KUNIT_ASSERT_LT(test, idx, ECONET_TX_NDESC);
		KUNIT_ASSERT_FALSE(test, test_and_set_bit(idx, seen));
		KUNIT_EXPECT_NULL(test, ring->entry[idx].skb);
		if (i == ring->free - 1)
			KUNIT_EXPECT_EQ(test, idx, ring->free_tail);
		idx = ring->entry[idx].next;
	}

	KUNIT_EXPECT_EQ(test, idx, ECONET_TX_ENTRY_NONE);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_CPU_IDX(T_RING)),
			ring->free_head);
}

static void t_ring_shuffle(struct kunit *test)
{
	u16 idx[4];
	int i;

	t_xmit_many(test, ARRAY_SIZE(idx));
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		idx[i] = t_fetch();

	t_done_post(idx[2]);
	t_done_post(idx[0]);
	t_done_post(idx[3]);
	t_done_post(idx[1]);
	t_poll();
	KUNIT_ASSERT_EQ(test, t_ctx->freed, ARRAY_SIZE(idx));

	for (i = 0; i < ECONET_TX_NDESC - ARRAY_SIZE(idx); i++) {
		t_xmit_many(test, 1);
		t_done_post(t_fetch());
	}
	t_poll();
	t_chain_check(test);
	KUNIT_ASSERT_EQ(test, t_ctx->freed, ECONET_TX_NDESC);
	t_ctx->freed = 0;
	t_ctx->queued = 0;
}

static void t_account_expect(struct kunit *test, struct net_device *dev,
			     int err, enum econet_ppe_account_id tx,
			     enum econet_ppe_account_id rx)
{
	u8 account = 0;

	KUNIT_EXPECT_EQ(test,
			econet_pon_account_get(t_ctx->port, dev,
					       ECONET_PPE_ACCOUNT_PON_TX,
					       &account), err);
	KUNIT_EXPECT_EQ(test, account, tx);
	account = 0;
	KUNIT_EXPECT_EQ(test,
			econet_pon_account_get(t_ctx->port, dev,
					       ECONET_PPE_ACCOUNT_PON_RX,
					       &account), err);
	KUNIT_EXPECT_EQ(test, account, rx);
}

static void pon_account_test(struct kunit *test)
{
	struct net_device *conduit = t_ctx->port->netdev;
	struct net_device *data, *gem, *other;
	struct pon_dev *pdev;

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	gem = kunit_kzalloc(test, sizeof(*gem), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gem);
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);

	pdev->main_netdev = data;
	rcu_assign_pointer(data->pon_dev, pdev);
	rcu_assign_pointer(gem->pon_dev, pdev);
	rcu_assign_pointer(conduit->pon_dev, pdev);

	t_account_expect(test, data, 0, ECONET_PPE_ACCOUNT_PON_TX,
			 ECONET_PPE_ACCOUNT_PON_RX);
	t_account_expect(test, gem, -EOPNOTSUPP, 0, 0);
	t_account_expect(test, conduit, -EOPNOTSUPP, 0, 0);
	t_account_expect(test, other, -EOPNOTSUPP, 0, 0);

	RCU_INIT_POINTER(conduit->pon_dev, NULL);
}

static void qdma_restart_unfetched_test(struct kunit *test)
{
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	u16 head;

	t_ring_shuffle(test);
	head = t_reg(REG_QDMA_TX_HW_IDX(T_RING));
	t_xmit_many(test, 100);

	t_restart();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 100);
	KUNIT_EXPECT_EQ(test, ring->free, ECONET_TX_NDESC);
	KUNIT_EXPECT_EQ(test, ring->free_head, head);
	KUNIT_EXPECT_TRUE(test, t_reg(REG_QDMA_GLOBAL_CFG) &
			  QDMA_CFG_TX_DMA_EN_MASK);
	KUNIT_EXPECT_FALSE(test, t_ctx->qdma->tx_stalled);
	t_chain_check(test);
}

static void qdma_restart_done_test(struct kunit *test)
{
	int i;

	t_ring_shuffle(test);
	t_xmit_many(test, 100);
	for (i = 0; i < 40; i++)
		t_done_post(t_fetch());

	t_restart();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 100);
	KUNIT_EXPECT_EQ(test, DEV_STATS_READ(t_ctx->port->netdev, tx_dropped),
			60);
	KUNIT_EXPECT_EQ(test, t_ctx->qdma->tx[T_RING].free, ECONET_TX_NDESC);
	t_chain_check(test);
}

static void qdma_restart_fetched_test(struct kunit *test)
{
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	u16 idx[10];
	u16 free;
	int i;

	t_ring_shuffle(test);
	t_xmit_many(test, 100);
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		idx[i] = t_fetch();
	free = ring->free;

	t_restart();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);
	KUNIT_EXPECT_EQ(test, ring->free, free);
	KUNIT_EXPECT_TRUE(test, t_reg(REG_QDMA_GLOBAL_CFG) &
			  QDMA_CFG_TX_DMA_EN_MASK);

	t_xmit_many(test, 10);
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		t_done_post(idx[i]);
	t_poll();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, ARRAY_SIZE(idx));
	KUNIT_EXPECT_EQ(test, ring->free, free);
	t_chain_check(test);
}

static void qdma_restart_late_entry_test(struct kunit *test)
{
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	u32 slot;
	__be32 entry;

	t_xmit_many(test, 100);
	slot = FIELD_GET(QDMA_DONE_HEAD_MASK, t_reg(REG_QDMA_DONE_STATE));
	t_done_post(t_fetch());
	entry = t_ctx->qdma->done[slot];
	t_ctx->qdma->done[slot] = cpu_to_be32(ECONET_DONE_EMPTY);

	napi_disable(&t_ctx->qdma->tx_napi);
	t_poll();
	KUNIT_EXPECT_EQ(test, econet_qdma_tx_fetched(t_ctx->qdma, T_RING), 1);
	t_ctx->qdma->done[slot] = entry;
	t_poll();
	napi_enable(&t_ctx->qdma->tx_napi);
	KUNIT_EXPECT_EQ(test, econet_qdma_tx_fetched(t_ctx->qdma, T_RING), 0);
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 1);
	KUNIT_EXPECT_EQ(test, ring->free, ECONET_TX_NDESC - 99);
}

static void qdma_restart_busy_test(struct kunit *test)
{
	t_xmit_many(test, 100);
	t_ctx->dma_busy = true;

	t_restart();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);
	KUNIT_EXPECT_TRUE(test, t_reg(REG_QDMA_GLOBAL_CFG) &
			  QDMA_CFG_TX_DMA_EN_MASK);
	t_ctx->dma_busy = false;
}

static void qdma_stop_fetched_test(struct kunit *test)
{
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	u16 idx[10];
	int i;

	t_ring_shuffle(test);
	t_xmit_many(test, 100);
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		idx[i] = t_fetch();

	econet_qdma_stop(t_ctx->qdma);
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 100);
	KUNIT_EXPECT_EQ(test, ring->free, ECONET_TX_NDESC - ARRAY_SIZE(idx));
	KUNIT_EXPECT_EQ(test, t_ctx->qdma->tx_close_held, ARRAY_SIZE(idx));
	t_chain_check(test);
	econet_qdma_start(t_ctx->qdma);

	t_xmit_many(test, ECONET_TX_NDESC - ARRAY_SIZE(idx) - 1);
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		t_done_post(idx[i]);
	t_poll();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 100);
	KUNIT_EXPECT_EQ(test, ring->free, ARRAY_SIZE(idx) + 1);
	t_chain_check(test);
}

static void qdma_stop_held_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;
	unsigned int total = 0;
	u16 idx[5][3];
	int i, j;

	for (i = 0; i < ARRAY_SIZE(idx); i++) {
		t_xmit_many(test, 20);
		for (j = 0; j < ARRAY_SIZE(idx[i]); j++)
			idx[i][j] = t_fetch();

		econet_qdma_stop(qdma);
		econet_qdma_start(qdma);
		KUNIT_EXPECT_EQ(test, qdma->tx_close_held,
				(i + 1) * ARRAY_SIZE(idx[i]));
		KUNIT_EXPECT_EQ(test, econet_qdma_tx_used(qdma),
				(i + 1) * ARRAY_SIZE(idx[i]));
		total += (i + 1) * ARRAY_SIZE(idx[i]);
		KUNIT_EXPECT_EQ(test, qdma->tx_close_held_total, total);
	}

	for (i = 0; i < ARRAY_SIZE(idx); i++)
		for (j = 0; j < ARRAY_SIZE(idx[i]); j++)
			t_done_post(idx[i][j]);
	t_poll();
	KUNIT_EXPECT_EQ(test, econet_qdma_tx_used(qdma), 0);
	t_chain_check(test);

	econet_qdma_stop(qdma);
	econet_qdma_start(qdma);
	KUNIT_EXPECT_EQ(test, qdma->tx_close_held, 0);
	KUNIT_EXPECT_EQ(test, qdma->tx_close_held_total, total);
}

static void t_timeout(void)
{
	local_bh_disable();
	econet_qdma_tx_timeout(t_ctx->qdma, t_ctx->port->netdev, 0);
	local_bh_enable();
	flush_work(&t_ctx->qdma->tx_restart_work);
}

static void qdma_timeout_order_test(struct kunit *test)
{
	t_xmit_many(test, 126);

	t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->qdma->tx_stalled);

	t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 126);
	KUNIT_EXPECT_FALSE(test, t_ctx->qdma->tx_stalled);
}

static void qdma_timeout_bound_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;
	u16 idx[40];
	int i;

	t_xmit_many(test, 126);
	for (i = 0; i < ARRAY_SIZE(idx); i++)
		idx[i] = t_fetch();

	for (i = 0; i < 6; i++)
		t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->dma_stops, 3);
	KUNIT_EXPECT_EQ(test, qdma->tx_restart_limits, 1);
	KUNIT_EXPECT_TRUE(test, qdma->tx_stalled);
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);

	for (i = 0; i < ARRAY_SIZE(idx); i++)
		t_done_post(idx[i]);
	t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, ARRAY_SIZE(idx));
	KUNIT_EXPECT_FALSE(test, qdma->tx_stalled);
	KUNIT_EXPECT_EQ(test, qdma->tx_restart_fails, 0);

	t_xmit_many(test, 30);
	t_timeout();
	t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->dma_stops, 4);
	KUNIT_EXPECT_FALSE(test, qdma->tx_stalled);
	KUNIT_EXPECT_EQ(test, qdma->tx_restart_limits, 1);
}

static void qdma_timeout_busy_bound_test(struct kunit *test)
{
	int i;

	t_xmit_many(test, 126);
	t_ctx->dma_busy = true;
	for (i = 0; i < 6; i++)
		t_timeout();
	t_ctx->dma_busy = false;

	KUNIT_EXPECT_EQ(test, t_ctx->dma_stops, 3);
	KUNIT_EXPECT_EQ(test, t_ctx->qdma->tx_restart_limits, 1);
}

static void qdma_log_budget_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;
	int i;

	t_xmit_many(test, 126);
	t_fetch();
	t_timeout();
	KUNIT_EXPECT_EQ(test, atomic_read(&qdma->tx_state_ratelimit.rs_n_left),
			ECONET_TX_LOG_BURST - 1);

	for (i = 0; i < ECONET_TX_LOG_BURST + 1; i++)
		t_restart();
	KUNIT_EXPECT_LE(test,
			atomic_read(&qdma->tx_restart_ratelimit.rs_n_left), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&qdma->tx_state_ratelimit.rs_n_left),
			ECONET_TX_LOG_BURST - 1);
}

static void qdma_timeout_conduit_test(struct kunit *test)
{
	t_ctx->port->pon_conduit = true;
	t_xmit_many(test, 126);

	t_timeout();
	t_timeout();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);
	KUNIT_EXPECT_TRUE(test, t_ctx->qdma->tx_stalled);
}

static int t_pon_xmit(struct kunit *test, const struct pon_tx_info *info)
{
	struct sk_buff *skb = alloc_skb(T_FRAME_LEN, GFP_KERNEL);
	int err;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, T_FRAME_LEN);

	local_bh_disable();
	err = econet_pon_xmit(t_ctx->port->netdev, skb, info);
	local_bh_enable();

	return err;
}

static void qdma_omci_kick_test(struct kunit *test)
{
	const enum econet_tx_ring_id id = ECONET_TX_RING_OMCI;
	const struct pon_tx_info info = { .oam = true };
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[id];
	unsigned int sent = 0;

	t_ctx->port->pon_conduit = true;
	while (sent < ECONET_TX_NDESC && !t_pon_xmit(test, &info)) {
		t_ring_done_post(id, t_ring_fetch(id));
		sent++;
	}

	KUNIT_EXPECT_EQ(test, sent, ECONET_TX_NDESC - 1);
	KUNIT_EXPECT_EQ(test, ring->free, ECONET_TX_NDESC);
	KUNIT_EXPECT_FALSE(test, t_ctx->qdma->tx_stalled);
	KUNIT_EXPECT_EQ(test, t_pon_xmit(test, &info), 0);
}

static void qdma_data_kick_test(struct kunit *test)
{
	const struct pon_tx_info info = { .gem_id = 1, .channel = 1 };
	struct econet_tx_ring *ring = &t_ctx->qdma->tx[T_RING];
	unsigned int sent = 0;

	t_ctx->port->pon_conduit = true;
	while (sent < ECONET_TX_NDESC && !t_pon_xmit(test, &info)) {
		t_done_post(t_fetch());
		sent++;
	}

	KUNIT_EXPECT_EQ(test, sent, ECONET_TX_NDESC - 1);
	KUNIT_EXPECT_EQ(test, ring->free, ECONET_TX_NDESC);
	KUNIT_EXPECT_EQ(test, t_pon_xmit(test, &info), 0);
}

static void qdma_data_quiet_test(struct kunit *test)
{
	const struct pon_tx_info info = { .gem_id = 1, .channel = 1 };

	t_ctx->port->pon_conduit = true;
	while (!t_pon_xmit(test, &info))
		t_fetch();

	KUNIT_EXPECT_FALSE(test, t_ctx->qdma->tx_stalled);
	KUNIT_EXPECT_FALSE(test, t_ctx->qdma->tx_state_ratelimit.flags &
			   RATELIMIT_INITIALIZED);
}

static void qdma_omci_ring_test(struct kunit *test)
{
	struct econet_tx_ring *omci = &t_ctx->qdma->tx[ECONET_TX_RING_OMCI];
	struct econet_tx_ring *data = &t_ctx->qdma->tx[ECONET_TX_RING_DATA];
	const struct pon_tx_info info = { .oam = true };
	u16 idx;

	t_ctx->port->pon_conduit = true;
	t_xmit_many(test, 127);
	KUNIT_ASSERT_EQ(test, t_xmit(test), -EBUSY);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_CPU_IDX(1)), 0);

	KUNIT_ASSERT_EQ(test, t_pon_xmit(test, &info), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_CPU_IDX(1)), 1);
	KUNIT_EXPECT_EQ(test, omci->free, ECONET_TX_NDESC - 1);
	KUNIT_EXPECT_EQ(test, data->free, 1);

	idx = t_ring_fetch(ECONET_TX_RING_OMCI);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_HW_IDX(0)), 0);
	t_ring_done_post(ECONET_TX_RING_OMCI, idx);
	t_poll();
	KUNIT_EXPECT_EQ(test, omci->free, ECONET_TX_NDESC);
	KUNIT_EXPECT_EQ(test, data->free, 1);
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 0);
}

static void t_napi_init(struct econet_qdma *qdma)
{
	int i;

	netif_napi_add_tx(qdma->eth->napi_dev, &qdma->tx_napi,
			  econet_qdma_tx_poll);
	for (i = 0; i < ECONET_NUM_RINGS; i++) {
		qdma->rx[i].qdma = qdma;
		t_reg_set(REG_QDMA_RX_HW_IDX(i), ECONET_RX_HW_IDX_INIT);
		netif_napi_add(qdma->eth->napi_dev, &qdma->rx[i].napi,
			       econet_qdma_rx_poll);
	}
}

static void t_tx_ring_init(struct kunit *test, struct econet_qdma *qdma,
			   int id)
{
	struct econet_tx_ring *ring = &qdma->tx[id];

	spin_lock_init(&ring->lock);
	ring->entry = kunit_kcalloc(test, ECONET_TX_NDESC,
				    sizeof(*ring->entry), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->entry);
	ring->desc = kunit_kcalloc(test, ECONET_TX_NDESC, sizeof(*ring->desc),
				   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring->desc);
	econet_qdma_tx_ring_reset(qdma, id, 0);
}

static int qdma_test_init(struct kunit *test)
{
	struct econet_qdma *qdma;
	struct net_device *netdev;
	int i;

	t_ctx = kunit_kzalloc(test, sizeof(*t_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx);

	netdev = alloc_etherdev_mqs(sizeof(*t_ctx->port), ECONET_NUM_QUEUES, 1);
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	set_bit(__LINK_STATE_START, &netdev->state);
	t_ctx->port = netdev_priv(netdev);
	t_ctx->port->netdev = netdev;
	t_ctx->port->eth = &t_ctx->eth;
	t_ctx->port->regs = (void __iomem *)t_ctx->regs + T_REGS_LEN;
	spin_lock_init(&t_ctx->port->pon_lock);

	qdma = &t_ctx->eth.qdma[0];
	t_ctx->qdma = qdma;
	t_ctx->eth.ppe = &t_ctx->ppe;
	t_ctx->eth.napi_dev = alloc_netdev_dummy(0);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx->eth.napi_dev);
	qdma->eth = &t_ctx->eth;
	qdma->port = t_ctx->port;
	t_ctx->port->qdma = qdma;
	qdma->regs = (void __iomem *)t_ctx->regs;
	raw_spin_lock_init(&qdma->irq_lock);
	INIT_WORK(&qdma->tx_restart_work, econet_qdma_tx_restart_work);
	ratelimit_state_init(&qdma->tx_restart_ratelimit,
			     ECONET_TX_LOG_INTERVAL, ECONET_TX_LOG_BURST);
	ratelimit_state_init(&qdma->tx_state_ratelimit, ECONET_TX_LOG_INTERVAL,
			     ECONET_TX_LOG_BURST);

	qdma->done = kunit_kcalloc(test, ECONET_DONE_NDESC,
				   sizeof(*qdma->done), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, qdma->done);
	memset(qdma->done, 0xff, ECONET_DONE_NDESC * sizeof(*qdma->done));

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		t_tx_ring_init(test, qdma, i);
	t_napi_init(qdma);
	econet_qdma_start(qdma);

	return 0;
}

static void qdma_test_exit(struct kunit *test)
{
	econet_qdma_stop(t_ctx->qdma);
	econet_qdma_cleanup(t_ctx->qdma);
	free_netdev(t_ctx->eth.napi_dev);
	free_netdev(t_ctx->port->netdev);
}

static void t_rate_expect(struct kunit *test, u32 kbps, u16 pir, u16 pbs,
			  bool slow)
{
	struct econet_rate rate;

	KUNIT_ASSERT_EQ(test, econet_rate_encode(kbps, &rate), 0);
	KUNIT_EXPECT_EQ(test, rate.pir, pir);
	KUNIT_EXPECT_EQ(test, rate.pbs, pbs);
	KUNIT_EXPECT_EQ(test, rate.slow, slow);
}

static void qdma_rate_encode_test(struct kunit *test)
{
	struct econet_rate rate;

	t_rate_expect(test, 95000, 475, 296, false);
	t_rate_expect(test, 950000, 4750, 2968, false);
	t_rate_expect(test, 90000, 450, 281, false);
	t_rate_expect(test, 10000, 50, 31, false);
	t_rate_expect(test, 9500, 9500, 5937, true);
	KUNIT_EXPECT_EQ(test, econet_rate_encode(0, &rate), -ERANGE);
	KUNIT_EXPECT_EQ(test, econet_rate_encode(14000000, &rate), -ERANGE);
}

static void qdma_channel_rate_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;

	t_reg_set(REG_QDMA_TX_RATE_CHN_EN, BIT(1));
	t_reg_set(REG_QDMA_TX_RATE_CHN_FAST, U32_MAX);

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 950000), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), BIT(1) | BIT(4));
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CFG), 0x80000028);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_SLOW_TICK), 8000);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_PARAM), 0xf0040b98);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pir[4], 4750);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pbs[4], 2968);

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 3, 9500), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_FAST),
			U32_MAX & ~BIT(3));
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pir[3], 9500);

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 3, 95000), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_FAST), U32_MAX);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pir[3], 475);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN),
			BIT(1) | BIT(3) | BIT(4));

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 0), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), BIT(1) | BIT(3));
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pir[4], 4750);
}

static void qdma_channel_rate_same_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 950000), 0);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_writes, 2);
	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 950000), 0);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_writes, 2);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), BIT(4));

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 95000), 0);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_writes, 4);
	KUNIT_EXPECT_EQ(test, t_ctx->rate_pir[4], 475);

	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 0), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), 0);
	t_reg_set(REG_QDMA_TX_RATE_CHN_EN, BIT(4));
	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 0), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), BIT(4));

	t_ctx->rate_busy = true;
	KUNIT_EXPECT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 95000),
			-ETIMEDOUT);
	t_ctx->rate_busy = false;
	KUNIT_ASSERT_EQ(test, econet_qdma_channel_rate_set(qdma, 4, 95000), 0);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), BIT(4));
}

static void qdma_channel_rate_busy_test(struct kunit *test)
{
	struct econet_qdma *qdma = t_ctx->qdma;

	t_reg_set(REG_QDMA_TX_RATE_CHN_EN, BIT(2));
	t_ctx->rate_busy = true;

	KUNIT_EXPECT_EQ(test, econet_qdma_channel_rate_set(qdma, 2, 95000),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t_reg(REG_QDMA_TX_RATE_CHN_EN), 0);
	KUNIT_EXPECT_EQ(test, econet_qdma_channel_rate_set(qdma, 2, 0), 0);
	KUNIT_EXPECT_EQ(test, econet_qdma_channel_rate_set(qdma, 2, 14000000),
			-ERANGE);
}

static void t_omci_share_fill(struct kunit *test, unsigned int count)
{
	while (count--)
		KUNIT_ASSERT_EQ(test, t_xmit_msg(test, 0), 0);
	KUNIT_EXPECT_EQ(test, t_xmit_msg(test, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, t_xmit_from(test, 0, TC_PRIO_CONTROL, 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, t_xmit_prio(test, 0, TC_PRIO_CONTROL), 0);
	KUNIT_EXPECT_EQ(test, t_xmit_msg(test, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, t_xmit_prio(test, 0, TC_PRIO_CONTROL), 0);
	KUNIT_EXPECT_EQ(test, t_xmit_prio(test, 0, TC_PRIO_CONTROL), -EBUSY);
	KUNIT_EXPECT_EQ(test, t_xmit_msg(test, QDMA_TX_MSG0_OAM_MASK), 0);
	KUNIT_EXPECT_EQ(test, t_xmit(test), 0);
}

static void t_gdm_set(u64 packets)
{
	t_gdm.packets = packets;
	t_gdm.bytes = packets * (T_FRAME_LEN + ECONET_PON_GDM_TX_FCS_LEN);
}

static void t_pon_tx_expect(struct kunit *test, u64 packets)
{
	struct pon_conduit_stats stats = {};

	econet_pon_stats_get(t_ctx->port->netdev, &stats);
	KUNIT_EXPECT_EQ(test, stats.tx_packets, packets);
	KUNIT_EXPECT_EQ(test, stats.tx_bytes, packets * T_FRAME_LEN);
}

static void qdma_pon_offload_tx_test(struct kunit *test)
{
	unsigned int i;

	t_offered.packets = 100;
	t_offered.bytes = t_offered.packets * T_FRAME_LEN;
	t_gdm_set(0);
	t_pon_tx_expect(test, 0);

	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_EQ(test, t_xmit(test), 0);

	t_gdm_set(2);
	t_pon_tx_expect(test, 0);

	t_gdm_set(4 + 30);
	t_pon_tx_expect(test, 30);

	KUNIT_ASSERT_EQ(test, t_xmit(test), 0);
	t_gdm_set(4 + 30);
	t_pon_tx_expect(test, 30);

	t_gdm_set(5 + 60);
	t_pon_tx_expect(test, 60);
}

static void qdma_omci_share_test(struct kunit *test)
{
	unsigned int i;

	for (i = 0; i < 20; i++)
		KUNIT_ASSERT_EQ(test, t_xmit_msg(test, 0), 0);
	for (i = 0; i < 20; i++)
		t_done_post(t_fetch());
	t_poll();
	t_ctx->freed = 0;

	t_ctx->port->pon_conduit = true;
	t_omci_share_fill(test, 15);

	for (i = 0; i < 18; i++)
		t_done_post(t_fetch());
	t_ring_done_post(ECONET_TX_RING_OMCI,
			 t_ring_fetch(ECONET_TX_RING_OMCI));
	t_poll();
	KUNIT_EXPECT_EQ(test, t_ctx->freed, 19);
	KUNIT_EXPECT_EQ(test, t_ctx->qdma->tx[T_RING].omci_shared, 0);
	t_omci_share_fill(test, 15);

	econet_qdma_stop(t_ctx->qdma);
	KUNIT_EXPECT_EQ(test, t_ctx->qdma->tx[T_RING].omci_shared, 0);
	econet_qdma_start(t_ctx->qdma);
	t_omci_share_fill(test, 15);
}

static void t_limits_expect(struct kunit *test, unsigned int data_channels,
			    u32 chn, u32 queue)
{
	struct econet_port *port = t_ctx->port;
	unsigned int i;

	for (i = 0; i < ECONET_NUM_CHANNELS; i++)
		econet_pon_channel_set(port, i, i <= data_channels);

	KUNIT_EXPECT_EQ(test, t_reg(0x0a8), chn);
	KUNIT_EXPECT_EQ(test, t_reg(0x0ac), queue);
}

static void qdma_omci_reserve_test(struct kunit *test)
{
	unsigned int count;

	t_limits_expect(test, 0, 0x06e000a0, 0x03330018);
	t_limits_expect(test, 1, 0x06e000a0, 0x03330018);
	t_limits_expect(test, 2, 0x037000a0, 0x03330018);
	t_limits_expect(test, 3, 0x024a00a0, 0x02320018);
	t_limits_expect(test, 11, 0x00a000a0, 0x00880018);
	t_limits_expect(test, 31, 0x00a000a0, 0x00880018);

	econet_pon_channel_set(t_ctx->port, ECONET_PON_OMCI_CHANNEL, false);
	t_ctx->port->pon_channels[0] = 0;
	econet_pon_channel_set(t_ctx->port, 1, true);
	KUNIT_EXPECT_EQ(test, t_reg(0x0a8), 0x06e000a0);

	for (count = 1; count <= 11; count++) {
		econet_qdma_data_channels_set(t_ctx->qdma, count);
		KUNIT_EXPECT_LE(test, count * (t_reg(0x0a8) >> 16) + 160, 1920);
	}
}

static struct kunit_case qdma_test_cases[] = {
	KUNIT_CASE(qdma_rate_encode_test),
	KUNIT_CASE(qdma_channel_rate_test),
	KUNIT_CASE(qdma_channel_rate_same_test),
	KUNIT_CASE(qdma_channel_rate_busy_test),
	KUNIT_CASE(qdma_restart_unfetched_test),
	KUNIT_CASE(qdma_restart_done_test),
	KUNIT_CASE(pon_account_test),
	KUNIT_CASE(qdma_restart_fetched_test),
	KUNIT_CASE(qdma_restart_late_entry_test),
	KUNIT_CASE(qdma_restart_busy_test),
	KUNIT_CASE(qdma_stop_fetched_test),
	KUNIT_CASE(qdma_stop_held_test),
	KUNIT_CASE(qdma_timeout_order_test),
	KUNIT_CASE(qdma_timeout_bound_test),
	KUNIT_CASE(qdma_timeout_busy_bound_test),
	KUNIT_CASE(qdma_log_budget_test),
	KUNIT_CASE(qdma_timeout_conduit_test),
	KUNIT_CASE(qdma_omci_kick_test),
	KUNIT_CASE(qdma_data_kick_test),
	KUNIT_CASE(qdma_data_quiet_test),
	KUNIT_CASE(qdma_omci_ring_test),
	KUNIT_CASE(qdma_omci_share_test),
	KUNIT_CASE(qdma_pon_offload_tx_test),
	KUNIT_CASE(qdma_omci_reserve_test),
	{}
};

static struct kunit_suite qdma_test_suite = {
	.name = "econet_qdma",
	.init = qdma_test_init,
	.exit = qdma_test_exit,
	.test_cases = qdma_test_cases,
};

#define T_PORT_IIF_LOCAL	0
#define T_PORT_IIF_WLAN		5

static void t_port_txq_expect(struct kunit *test, const struct sk_buff *skb,
			      bool dsa, u32 channel, u32 queue)
{
	u16 txq = econet_port_queue_get(skb, dsa);
	u32 msg0 = econet_port_msg0_get(txq);

	KUNIT_EXPECT_LT(test, txq, ECONET_LAN_NUM_TXQ);
	KUNIT_EXPECT_EQ(test, FIELD_GET(QDMA_TX_MSG0_CHANNEL_MASK, msg0),
			channel);
	KUNIT_EXPECT_EQ(test, FIELD_GET(QDMA_TX_MSG0_QUEUE_MASK, msg0), queue);
}

static void t_port_queue_expect(struct kunit *test, u32 priority, int iif,
				u32 queue)
{
	const struct sk_buff skb = { .priority = priority, .skb_iif = iif };

	t_port_txq_expect(test, &skb, false, 0, queue);
}

static void t_port_channel_expect(struct kunit *test, u32 priority, int iif,
				  u16 mapping, bool dsa, u32 channel,
				  u32 queue)
{
	const struct sk_buff skb = {
		.priority = priority,
		.skb_iif = iif,
		.queue_mapping = mapping,
	};

	t_port_txq_expect(test, &skb, dsa, channel, queue);
}

static void port_queue_channel_test(struct kunit *test)
{
	t_port_channel_expect(test, TC_PRIO_BESTEFFORT, T_PORT_IIF_LOCAL, 4,
			      true, 4, ECONET_BULK_QUEUE);
	t_port_channel_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_LOCAL, 3,
			      true, 3, ECONET_CONTROL_QUEUE);
	t_port_channel_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_WLAN, 1,
			      true, 1, ECONET_BULK_QUEUE);
	t_port_channel_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_LOCAL, 5,
			      true, 5, ECONET_CONTROL_QUEUE);
	t_port_channel_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_LOCAL, 6,
			      true, 0, ECONET_CONTROL_QUEUE);
	t_port_channel_expect(test, TC_PRIO_BESTEFFORT, T_PORT_IIF_LOCAL, 5,
			      false, 0, ECONET_BULK_QUEUE);
	t_port_channel_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_LOCAL, 2,
			      false, 0, ECONET_CONTROL_QUEUE);
}

static void port_queue_class_test(struct kunit *test)
{
	t_port_queue_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_LOCAL,
			    ECONET_CONTROL_QUEUE);
	t_port_queue_expect(test, TC_PRIO_CONTROL, T_PORT_IIF_WLAN,
			    ECONET_BULK_QUEUE);
	t_port_queue_expect(test, TC_PRIO_BESTEFFORT, T_PORT_IIF_LOCAL,
			    ECONET_BULK_QUEUE);
	t_port_queue_expect(test, TC_PRIO_INTERACTIVE, T_PORT_IIF_LOCAL,
			    ECONET_BULK_QUEUE);
	t_port_queue_expect(test, TC_PRIO_MAX, T_PORT_IIF_LOCAL,
			    ECONET_BULK_QUEUE);
	t_port_queue_expect(test, U32_MAX, T_PORT_IIF_LOCAL, ECONET_BULK_QUEUE);
	KUNIT_EXPECT_NE(test, ECONET_CONTROL_QUEUE, ECONET_BULK_QUEUE);
	KUNIT_EXPECT_LT(test, ECONET_CONTROL_QUEUE, ECONET_NUM_QUEUES);
	KUNIT_EXPECT_LT(test, ECONET_BULK_QUEUE, ECONET_NUM_QUEUES);
}

static void port_rate_test(struct kunit *test)
{
	struct econet_rate rate;

	KUNIT_EXPECT_EQ(test, econet_port_rate_get(SPEED_10), 9500);
	KUNIT_EXPECT_EQ(test, econet_port_rate_get(SPEED_100), 95000);
	KUNIT_EXPECT_EQ(test, econet_port_rate_get(SPEED_1000), 950000);
	KUNIT_EXPECT_EQ(test, econet_port_rate_get(SPEED_2500), 2375000);
	KUNIT_EXPECT_EQ(test, econet_port_rate_get(0), 0);
	KUNIT_EXPECT_EQ(test, econet_port_rate_get(SPEED_UNKNOWN), 0);

	KUNIT_ASSERT_EQ(test,
			econet_rate_encode(econet_port_rate_get(SPEED_10),
					   &rate), 0);
	KUNIT_EXPECT_TRUE(test, rate.slow);
	KUNIT_ASSERT_EQ(test,
			econet_rate_encode(econet_port_rate_get(SPEED_100),
					   &rate), 0);
	KUNIT_EXPECT_EQ(test, rate.pir, 475);
	KUNIT_EXPECT_FALSE(test, rate.slow);
}

static struct kunit_case port_queue_test_cases[] = {
	KUNIT_CASE(port_queue_class_test),
	KUNIT_CASE(port_queue_channel_test),
	KUNIT_CASE(port_rate_test),
	{}
};

static struct kunit_suite port_queue_test_suite = {
	.name = "econet_port_queue",
	.test_cases = port_queue_test_cases,
};

kunit_test_suites(&qdma_test_suite, &port_queue_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 transmit rings");
MODULE_LICENSE("GPL");
