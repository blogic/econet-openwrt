// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_eth.c in Linux for the done queue loop; hardware facts from
 * https://github.com/cjdelisle/econet_eth; congestion values from patches
 * 930-210, 930-225 and 930-341 of https://github.com/Sirherobrine23/openwrt
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/property.h>
#include <net/page_pool/helpers.h>

#include "econet_eth.h"
#include "econet_ppe.h"

#define ECONET_QDMA_BURST_128_BYTES	3
#define ECONET_QDMA_IDLE_TIMEOUT_US	(100 * USEC_PER_MSEC)
#define ECONET_QDMA_WEIGHT_TIMEOUT_US	(10 * USEC_PER_MSEC)

#define ECONET_RX_LOW_THR		16
#define ECONET_RX_HW_IDX_INIT		1

#define ECONET_TX_MIN_FREE		2
#define ECONET_TX_ENTRY_NONE		0xffff
#define ECONET_TX_LOG_INTERVAL		(300 * HZ)
#define ECONET_TX_LOG_BURST		5
#define ECONET_TX_RESTART_MAX		3

#define ECONET_DONE_INT_THR		1
#define ECONET_DONE_WAIT_TIME		1
#define ECONET_DONE_POP_MAX		0x80
#define ECONET_DONE_EMPTY		0xffffffff

#define ECONET_HWF_BUF_SIZE		2048
#define ECONET_HWF_BUF_SIZE_2048	0
#define ECONET_HWF_LOW_THR		32
#define ECONET_HWF_OVERHEAD		0x14
#define ECONET_HWF_INIT_TIMEOUT_US	(30 * USEC_PER_MSEC)
#define ECONET_HWF_POOL_SIZE		(ECONET_HWF_NDESC * ECONET_HWF_BUF_SIZE)

#define ECONET_TX_METER_DIV		2
#define ECONET_TX_METER_SLICE		4000

#define ECONET_CNGST_TICK_US		250
#define ECONET_CNGST_DEI_SCALE_HALF	0
#define ECONET_CNGST_BLOCK_SHIFT	8
#define ECONET_CNGST_SPARE_SHIFT	4
#define ECONET_CNGST_TOTAL_MAX		\
	((ECONET_HWF_POOL_SIZE - (ECONET_HWF_POOL_SIZE >> \
				  ECONET_CNGST_SPARE_SHIFT)) >> \
	 ECONET_CNGST_BLOCK_SHIFT)
#define ECONET_CNGST_TOTAL_MIN		819
#define ECONET_CNGST_CHN_MAX		ECONET_CNGST_TOTAL_MAX
#define ECONET_CNGST_CHN_MIN		160
#define ECONET_CNGST_QUEUE_MAX		819
#define ECONET_CNGST_QUEUE_MIN		24
#define ECONET_CNGST_DATA_MAX		\
	(ECONET_CNGST_TOTAL_MAX - ECONET_CNGST_CHN_MIN)

#define ECONET_RATE_TICK_KBPS		8000
#define ECONET_RATE_FAST_TICK		40
#define ECONET_RATE_SLOW_TICK		8000
#define ECONET_RATE_SLOW_MAX_KBPS	10000
#define ECONET_RATE_TIMEOUT_US		(3 * USEC_PER_MSEC)

enum econet_rate_param {
	ECONET_RATE_PARAM_PIR = 2,
	ECONET_RATE_PARAM_PBS,
};

struct econet_rate {
	u16 pir;
	u16 pbs;
	bool slow;
};

#define ECONET_TX_OMCI_SHARED_MAX	\
	((ECONET_CNGST_CHN_MIN - ECONET_CNGST_QUEUE_MIN) / \
	 (ECONET_HWF_BUF_SIZE >> ECONET_CNGST_BLOCK_SHIFT))
#define ECONET_TX_OMCI_SHARED_CONTROL	2

#define ECONET_QDMA_INT_DONE_MASK	\
	(QDMA_INT_TX_DONE_MASK | QDMA_INT_RX0_DONE_MASK | \
	 QDMA_INT_RX1_DONE_MASK)

static void econet_qdma_irq_update(struct econet_qdma *qdma, u32 clear,
				   u32 set)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&qdma->irq_lock, flags);
	qdma->irq_mask = (qdma->irq_mask & ~clear) | set;
	econet_wr(qdma->regs, REG_QDMA_INT_ENABLE, qdma->irq_mask);
	raw_spin_unlock_irqrestore(&qdma->irq_lock, flags);
}

static void econet_qdma_irq_enable(struct econet_qdma *qdma, u32 mask)
{
	econet_qdma_irq_update(qdma, 0, mask);
}

static void econet_qdma_irq_disable(struct econet_qdma *qdma, u32 mask)
{
	econet_qdma_irq_update(qdma, mask, 0);
}

static void econet_qdma_rx_desc_arm(struct econet_rx_ring *ring, u16 idx)
{
	struct econet_qdma_desc *desc = &ring->desc[idx];
	dma_addr_t addr;
	int i;

	addr = page_pool_get_dma_addr(ring->page[idx]) + ECONET_RX_HEADROOM;
	for (i = 0; i < ARRAY_SIZE(desc->msg); i++)
		WRITE_ONCE(desc->msg[i], 0);
	WRITE_ONCE(desc->addr, cpu_to_be32(lower_32_bits(addr)));
	WRITE_ONCE(desc->ctrl, cpu_to_be32(FIELD_PREP(QDMA_DESC_LEN_MASK,
						      ECONET_RX_MAX_LEN)));
}

static struct sk_buff *econet_qdma_rx_skb_get(struct econet_rx_ring *ring,
					      u16 idx, u32 len)
{
	struct page *page = ring->page[idx];
	struct sk_buff *skb;
	struct page *spare;

	spare = page_pool_dev_alloc_pages(ring->page_pool);
	if (!spare)
		return NULL;

	page_pool_dma_sync_for_cpu(ring->page_pool, page, 0, len);
	skb = napi_build_skb(page_address(page), ECONET_RX_BUF_SIZE);
	if (!skb) {
		page_pool_put_full_page(ring->page_pool, spare, true);
		return NULL;
	}

	ring->page[idx] = spare;
	skb_reserve(skb, ECONET_RX_HEADROOM);
	__skb_put(skb, len);
	skb_mark_for_recycle(skb);

	return skb;
}

static void econet_qdma_rx_reason_count(struct econet_rx_ring *ring, u32 msg1)
{
	struct econet_rx_reasons *reasons = &ring->reasons;

	u64_stats_update_begin(&reasons->syncp);
	u64_stats_inc(&reasons->count[FIELD_GET(QDMA_RX_MSG1_CRSN_MASK, msg1)]);
	u64_stats_update_end(&reasons->syncp);
}

static void econet_qdma_rx_frame(struct econet_rx_ring *ring, u16 idx)
{
	struct econet_qdma_desc *desc = &ring->desc[idx];
	struct econet_port *port = ring->qdma->port;
	u32 ctrl = be32_to_cpu(READ_ONCE(desc->ctrl));
	u32 msg0 = be32_to_cpu(READ_ONCE(desc->msg[0]));
	u32 msg1 = be32_to_cpu(READ_ONCE(desc->msg[1]));
	u32 len = FIELD_GET(QDMA_DESC_LEN_MASK, ctrl);
	struct sk_buff *skb;

	econet_qdma_rx_reason_count(ring, msg1);

	if (!port)
		return;

	if (!len || len > ECONET_RX_MAX_LEN || (ctrl & QDMA_DESC_MORE_MASK)) {
		DEV_STATS_INC(port->netdev, rx_length_errors);
		return;
	}

	skb = econet_qdma_rx_skb_get(ring, idx, len);
	if (!skb) {
		DEV_STATS_INC(port->netdev, rx_dropped);
		return;
	}

	econet_port_rx(port, &ring->napi, skb, msg0, msg1);
}

static int econet_qdma_rx_poll(struct napi_struct *napi, int budget)
{
	struct econet_rx_ring *ring = container_of(napi, struct econet_rx_ring,
						   napi);
	struct econet_qdma *qdma = ring->qdma;
	int id = ring - qdma->rx;
	u16 idx, hw_idx;
	int done = 0;

	hw_idx = econet_rr(qdma->regs, REG_QDMA_RX_HW_IDX(id)) %
		 ECONET_RX_NDESC;
	idx = (ring->cpu_idx + 1) % ECONET_RX_NDESC;

	while (done < budget && idx != hw_idx) {
		econet_qdma_rx_frame(ring, idx);
		econet_qdma_rx_desc_arm(ring, idx);
		ring->cpu_idx = idx;
		idx = (idx + 1) % ECONET_RX_NDESC;
		done++;
	}

	if (done)
		econet_wr(qdma->regs, REG_QDMA_RX_CPU_IDX(id), ring->cpu_idx);

	if (done < budget && napi_complete_done(napi, done))
		econet_qdma_irq_enable(qdma, QDMA_INT_RX_DONE_MASK(id));

	return done;
}

static void econet_qdma_tx_entry_free(struct econet_qdma *qdma,
				      struct econet_tx_ring *ring, u16 idx)
{
	struct econet_tx_entry *entry = &ring->entry[idx];

	if (!entry->skb)
		return;

	dma_unmap_single(qdma->eth->dev, entry->dma_addr, entry->len,
			 DMA_TO_DEVICE);
	dev_consume_skb_any(entry->skb);
	entry->skb = NULL;
}

static void econet_qdma_tx_entry_disown(struct econet_tx_ring *ring, u16 idx)
{
	struct econet_tx_entry *entry = &ring->entry[idx];

	entry->owned = false;
	ring->omci_shared -= entry->omci_shared;
	entry->omci_shared = false;
}

static void econet_qdma_tx_complete(struct econet_qdma *qdma, u32 val)
{
	u32 ring_id = FIELD_GET(QDMA_DONE_RING_MASK, val);
	u32 idx = FIELD_GET(QDMA_DONE_DESC_MASK, val);
	struct econet_tx_ring *ring;

	if (ring_id >= ECONET_NUM_RINGS || idx >= ECONET_TX_NDESC)
		return;

	ring = &qdma->tx[ring_id];
	spin_lock_bh(&ring->lock);
	if (ring->entry[idx].owned) {
		econet_qdma_tx_entry_free(qdma, ring, idx);
		econet_qdma_tx_entry_disown(ring, idx);
		ring->entry[idx].next = ECONET_TX_ENTRY_NONE;
		ring->entry[ring->free_tail].next = idx;
		ring->free_tail = idx;
		WRITE_ONCE(ring->free, ring->free + 1);
	}
	spin_unlock_bh(&ring->lock);
}

static void econet_qdma_done_pop(struct econet_qdma *qdma, u32 count)
{
	while (count) {
		u32 num = min_t(u32, count, ECONET_DONE_POP_MAX);

		econet_rr(qdma->regs, REG_QDMA_DONE_POP);
		econet_wr(qdma->regs, REG_QDMA_DONE_POP, num);
		count -= num;
	}
}

static int econet_qdma_tx_done(struct econet_qdma *qdma, int budget)
{
	u32 state = econet_rr(qdma->regs, REG_QDMA_DONE_STATE);
	u32 head = FIELD_GET(QDMA_DONE_HEAD_MASK, state) % ECONET_DONE_NDESC;
	int len = FIELD_GET(QDMA_DONE_LEN_MASK, state);
	int done = 0;

	while (done < budget && done < len) {
		u32 val = be32_to_cpu(READ_ONCE(qdma->done[head]));

		if (val == ECONET_DONE_EMPTY)
			break;

		WRITE_ONCE(qdma->done[head], cpu_to_be32(ECONET_DONE_EMPTY));
		head = (head + 1) % ECONET_DONE_NDESC;
		econet_qdma_tx_complete(qdma, val);
		done++;
	}

	econet_qdma_done_pop(qdma, done);

	return done;
}

static void econet_qdma_tx_wake(struct econet_qdma *qdma)
{
	struct econet_port *port = qdma->port;

	if (!port || !netif_running(port->netdev))
		return;

	if (econet_qdma_tx_free(qdma) < ECONET_TX_WAKE_THR)
		return;

	WRITE_ONCE(qdma->tx_stalled, false);
	WRITE_ONCE(qdma->tx_restart_fails, 0);
	netif_tx_wake_all_queues(port->netdev);
	econet_pon_tx_wake(port);
}

static int econet_qdma_tx_poll(struct napi_struct *napi, int budget)
{
	struct econet_qdma *qdma = container_of(napi, struct econet_qdma,
						tx_napi);
	int done = econet_qdma_tx_done(qdma, budget);
	u32 state;

	econet_qdma_tx_wake(qdma);

	if (done < budget && napi_complete_done(napi, done)) {
		econet_qdma_irq_enable(qdma, QDMA_INT_TX_DONE_MASK);
		state = econet_rr(qdma->regs, REG_QDMA_DONE_STATE);
		if (FIELD_GET(QDMA_DONE_LEN_MASK, state))
			napi_schedule(napi);
	}

	return done;
}

u16 econet_qdma_tx_free(struct econet_qdma *qdma)
{
	return READ_ONCE(qdma->tx[ECONET_TX_RING_DATA].free);
}

void econet_qdma_tx_totals_get(struct econet_qdma *qdma,
			       struct econet_tx_totals *totals)
{
	struct econet_tx_ring *ring;
	int i;

	memset(totals, 0, sizeof(*totals));
	for (i = 0; i < ECONET_NUM_RINGS; i++) {
		ring = &qdma->tx[i];
		spin_lock_bh(&ring->lock);
		totals->packets += ring->sent.packets;
		totals->bytes += ring->sent.bytes;
		spin_unlock_bh(&ring->lock);
	}
}

static bool econet_qdma_tx_shares_omci(const struct econet_qdma *qdma, u32 msg0)
{
	return qdma->port->pon_conduit && !(msg0 & QDMA_TX_MSG0_OAM_MASK) &&
	       FIELD_GET(QDMA_TX_MSG0_CHANNEL_MASK, msg0) ==
	       ECONET_PON_OMCI_CHANNEL;
}

static u16 econet_qdma_tx_omci_shared_max(const struct sk_buff *skb)
{
	if (econet_skb_is_control(skb))
		return ECONET_TX_OMCI_SHARED_MAX;

	return ECONET_TX_OMCI_SHARED_MAX - ECONET_TX_OMCI_SHARED_CONTROL;
}

int econet_qdma_xmit(struct econet_qdma *qdma, enum econet_tx_ring_id id,
		     struct sk_buff *skb, u32 msg0)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	u32 msg1 = FIELD_PREP(QDMA_TX_MSG1_FPORT_MASK, qdma->port->id);
	bool omci_shared = econet_qdma_tx_shares_omci(qdma, msg0);
	struct device *dev = qdma->eth->dev;
	struct econet_qdma_desc *desc;
	struct econet_tx_entry *entry;
	dma_addr_t addr;
	int err = -EBUSY;
	u16 idx;

	spin_lock_bh(&ring->lock);
	if (ring->free < ECONET_TX_MIN_FREE)
		goto unlock;
	if (omci_shared &&
	    ring->omci_shared >= econet_qdma_tx_omci_shared_max(skb))
		goto unlock;

	addr = dma_map_single(dev, skb->data, skb->len, DMA_TO_DEVICE);
	err = dma_mapping_error(dev, addr);
	if (err)
		goto unlock;

	idx = ring->free_head;
	entry = &ring->entry[idx];
	entry->skb = skb;
	entry->dma_addr = addr;
	entry->len = skb->len;
	entry->owned = true;
	entry->omci_shared = omci_shared;
	ring->omci_shared += omci_shared;
	ring->sent.packets++;
	ring->sent.bytes += entry->len;
	ring->free_head = entry->next;
	WRITE_ONCE(ring->free, ring->free - 1);

	desc = &ring->desc[idx];
	WRITE_ONCE(desc->msg[0], cpu_to_be32(msg0));
	WRITE_ONCE(desc->msg[1], cpu_to_be32(msg1));
	WRITE_ONCE(desc->msg[2], 0);
	WRITE_ONCE(desc->msg[3], 0);
	WRITE_ONCE(desc->addr, cpu_to_be32(lower_32_bits(addr)));
	WRITE_ONCE(desc->next, cpu_to_be32(entry->next));
	WRITE_ONCE(desc->ctrl, cpu_to_be32(FIELD_PREP(QDMA_DESC_LEN_MASK,
						      skb->len)));

	skb_tx_timestamp(skb);
	econet_wr(qdma->regs, REG_QDMA_TX_CPU_IDX(id), entry->next);
unlock:
	spin_unlock_bh(&ring->lock);

	return err;
}

static irqreturn_t econet_qdma_irq(int irq, void *data)
{
	struct econet_qdma *qdma = data;
	unsigned long pon;
	u32 status, done;
	int i;

	status = econet_rr(qdma->regs, REG_QDMA_INT_STATUS) &
		 READ_ONCE(qdma->irq_mask);
	if (!status)
		return IRQ_NONE;

	done = status & ECONET_QDMA_INT_DONE_MASK;
	econet_wr(qdma->regs, REG_QDMA_INT_STATUS, done);
	econet_qdma_irq_disable(qdma, done);

	if (done & QDMA_INT_TX_DONE_MASK)
		napi_schedule(&qdma->tx_napi);

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		if (done & QDMA_INT_RX_DONE_MASK(i))
			napi_schedule(&qdma->rx[i].napi);

	pon = FIELD_GET(QDMA_INT_PON_MASK, status);
	for_each_set_bit(i, &pon, ECONET_PON_NUM_HWIRQ)
		generic_handle_domain_irq(qdma->irq_domain, i);

	return IRQ_HANDLED;
}

static u32 econet_qdma_pon_irq_bit(struct irq_data *data)
{
	return FIELD_PREP(QDMA_INT_PON_MASK, BIT(irqd_to_hwirq(data)));
}

static void econet_qdma_pon_irq_mask(struct irq_data *data)
{
	struct econet_qdma *qdma = irq_data_get_irq_chip_data(data);

	econet_qdma_irq_disable(qdma, econet_qdma_pon_irq_bit(data));
}

static void econet_qdma_pon_irq_unmask(struct irq_data *data)
{
	struct econet_qdma *qdma = irq_data_get_irq_chip_data(data);

	econet_qdma_irq_enable(qdma, econet_qdma_pon_irq_bit(data));
}

static void econet_qdma_pon_irq_ack(struct irq_data *data)
{
	struct econet_qdma *qdma = irq_data_get_irq_chip_data(data);

	econet_wr(qdma->regs, REG_QDMA_INT_STATUS,
		  econet_qdma_pon_irq_bit(data));
}

static const struct irq_chip econet_qdma_pon_irq_chip = {
	.name		= "econet-qdma",
	.irq_mask	= econet_qdma_pon_irq_mask,
	.irq_unmask	= econet_qdma_pon_irq_unmask,
	.irq_ack	= econet_qdma_pon_irq_ack,
};

static int econet_qdma_pon_irq_map(struct irq_domain *domain,
				   unsigned int virq, irq_hw_number_t hwirq)
{
	irq_set_chip_data(virq, domain->host_data);
	irq_set_chip_and_handler(virq, &econet_qdma_pon_irq_chip,
				 handle_level_irq);

	return 0;
}

static const struct irq_domain_ops econet_qdma_pon_irq_ops = {
	.map	= econet_qdma_pon_irq_map,
	.xlate	= irq_domain_xlate_onecell,
};

/**
 * econet_qdma_pon_irq_dev() - find the Ethernet device behind a PON interrupt
 * @virq:	the interrupt of a PON MAC
 *
 * A PON MAC driver calls this at probe, before it hands @virq to
 * econet_pon_rx_set(). No reference is taken on the device.
 *
 * Return: the Ethernet device whose PON interrupt domain @virq belongs to, or
 * -EINVAL as an error pointer when it comes from another interrupt controller.
 */
struct device *econet_qdma_pon_irq_dev(unsigned int virq)
{
	struct econet_qdma *qdma;

	if (irq_get_chip(virq) != &econet_qdma_pon_irq_chip)
		return ERR_PTR(-EINVAL);

	qdma = irq_get_chip_data(virq);

	return qdma->eth->dev;
}
EXPORT_SYMBOL_GPL(econet_qdma_pon_irq_dev);

static int econet_qdma_irq_domain_init(struct econet_qdma *qdma)
{
	struct device *dev = qdma->eth->dev;
	const struct irq_domain_info info = {
		.fwnode		= dev_fwnode(dev),
		.size		= ECONET_PON_NUM_HWIRQ,
		.hwirq_max	= ECONET_PON_NUM_HWIRQ,
		.ops		= &econet_qdma_pon_irq_ops,
		.host_data	= qdma,
	};

	if (!device_property_present(dev, "interrupt-controller"))
		return 0;

	qdma->irq_domain = devm_irq_domain_instantiate(dev, &info);

	return PTR_ERR_OR_ZERO(qdma->irq_domain);
}

static int econet_qdma_rx_ring_fill(struct econet_rx_ring *ring)
{
	int i;

	for (i = 0; i < ECONET_RX_NDESC; i++) {
		ring->page[i] = page_pool_dev_alloc_pages(ring->page_pool);
		if (!ring->page[i])
			return -ENOMEM;

		econet_qdma_rx_desc_arm(ring, i);
	}

	return 0;
}

static int econet_qdma_rx_ring_init(struct econet_qdma *qdma, int id)
{
	struct econet_rx_ring *ring = &qdma->rx[id];
	struct device *dev = qdma->eth->dev;
	const struct page_pool_params params = {
		.pool_size	= ECONET_RX_NDESC,
		.flags		= PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir	= DMA_FROM_DEVICE,
		.offset		= ECONET_RX_HEADROOM,
		.max_len	= ECONET_RX_MAX_LEN,
		.nid		= NUMA_NO_NODE,
		.dev		= dev,
		.napi		= &ring->napi,
	};
	u32 shift = QDMA_RX_RING_SHIFT(id);
	dma_addr_t dma_addr;
	int err;

	ring->qdma = qdma;
	u64_stats_init(&ring->reasons.syncp);
	ring->page = devm_kcalloc(dev, ECONET_RX_NDESC, sizeof(*ring->page),
				  GFP_KERNEL);
	if (!ring->page)
		return -ENOMEM;

	ring->desc = dmam_alloc_coherent(dev,
					 ECONET_RX_NDESC * sizeof(*ring->desc),
					 &dma_addr, GFP_KERNEL);
	if (!ring->desc)
		return -ENOMEM;

	ring->page_pool = page_pool_create(&params);
	if (IS_ERR(ring->page_pool)) {
		err = PTR_ERR(ring->page_pool);
		ring->page_pool = NULL;
		return err;
	}

	netif_napi_add(qdma->eth->napi_dev, &ring->napi, econet_qdma_rx_poll);

	err = econet_qdma_rx_ring_fill(ring);
	if (err)
		return err;

	econet_wr(qdma->regs, REG_QDMA_RX_RING_BASE(id),
		  lower_32_bits(dma_addr));
	econet_rmw(qdma->regs, REG_QDMA_RX_RING_SIZE,
		   QDMA_RX_RING_MASK << shift, ECONET_RX_NDESC << shift);
	econet_rmw(qdma->regs, REG_QDMA_RX_RING_THR,
		   QDMA_RX_RING_MASK << shift, ECONET_RX_LOW_THR << shift);
	econet_wr(qdma->regs, REG_QDMA_RX_CPU_IDX(id), ring->cpu_idx);
	econet_wr(qdma->regs, REG_QDMA_RX_HW_IDX(id), ECONET_RX_HW_IDX_INIT);

	return 0;
}

static void econet_qdma_rx_ring_cleanup(struct econet_rx_ring *ring)
{
	int i;

	if (!ring->page_pool)
		return;

	netif_napi_del(&ring->napi);

	for (i = 0; i < ECONET_RX_NDESC; i++) {
		if (!ring->page[i])
			continue;

		page_pool_put_full_page(ring->page_pool, ring->page[i],
					false);
	}

	page_pool_destroy(ring->page_pool);
	ring->page_pool = NULL;
}

static void econet_qdma_tx_ring_reset(struct econet_qdma *qdma, int id,
				      u16 head)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	u16 idx = head;
	int i;

	for (i = 0; i < ECONET_TX_NDESC - 1; i++) {
		ring->entry[idx].next = (idx + 1) % ECONET_TX_NDESC;
		idx = ring->entry[idx].next;
	}

	ring->entry[idx].next = ECONET_TX_ENTRY_NONE;
	ring->free_head = head;
	ring->free_tail = idx;
	WRITE_ONCE(ring->free, ECONET_TX_NDESC);
	econet_wr(qdma->regs, REG_QDMA_TX_CPU_IDX(id), head);
}

static int econet_qdma_tx_ring_init(struct econet_qdma *qdma, int id)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	struct device *dev = qdma->eth->dev;
	dma_addr_t dma_addr;

	spin_lock_init(&ring->lock);
	ring->entry = devm_kcalloc(dev, ECONET_TX_NDESC, sizeof(*ring->entry),
				   GFP_KERNEL);
	if (!ring->entry)
		return -ENOMEM;

	ring->desc = dmam_alloc_coherent(dev,
					 ECONET_TX_NDESC * sizeof(*ring->desc),
					 &dma_addr, GFP_KERNEL);
	if (!ring->desc)
		return -ENOMEM;

	econet_wr(qdma->regs, REG_QDMA_TX_RING_BASE(id),
		  lower_32_bits(dma_addr));
	econet_wr(qdma->regs, REG_QDMA_TX_HW_IDX(id), 0);
	econet_qdma_tx_ring_reset(qdma, id, 0);

	return 0;
}

static u16 econet_qdma_tx_hw_idx(struct econet_qdma *qdma, int id)
{
	return econet_rr(qdma->regs, REG_QDMA_TX_HW_IDX(id)) %
	       ECONET_TX_NDESC;
}

static int econet_qdma_tx_unfetched(struct econet_tx_ring *ring, u16 idx)
{
	int count = 0;

	lockdep_assert_held(&ring->lock);

	while (idx != ring->free_head && ring->entry[idx].owned) {
		idx = ring->entry[idx].next;
		count++;
	}

	return count;
}

static int econet_qdma_tx_fetched(struct econet_qdma *qdma, int id)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	int count;

	spin_lock_bh(&ring->lock);
	count = ECONET_TX_NDESC - ring->free -
		econet_qdma_tx_unfetched(ring, econet_qdma_tx_hw_idx(qdma, id));
	spin_unlock_bh(&ring->lock);

	return count;
}

static int econet_qdma_tx_unfetched_free(struct econet_qdma *qdma, int id)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	int count, i;
	u16 head, idx;

	spin_lock_bh(&ring->lock);
	head = econet_qdma_tx_hw_idx(qdma, id);
	count = econet_qdma_tx_unfetched(ring, head);
	if (!count)
		goto unlock;

	for (i = 0, idx = head; i < count; i++) {
		econet_qdma_tx_entry_free(qdma, ring, idx);
		econet_qdma_tx_entry_disown(ring, idx);
		idx = ring->entry[idx].next;
	}

	ring->free_head = head;
	WRITE_ONCE(ring->free, ring->free + count);
	econet_wr(qdma->regs, REG_QDMA_TX_CPU_IDX(id), head);
unlock:
	spin_unlock_bh(&ring->lock);

	return count;
}

static void econet_qdma_tx_ring_flush(struct econet_qdma *qdma, int id)
{
	struct econet_tx_ring *ring = &qdma->tx[id];
	int i;

	econet_qdma_tx_unfetched_free(qdma, id);

	spin_lock_bh(&ring->lock);
	for (i = 0; i < ECONET_TX_NDESC; i++)
		econet_qdma_tx_entry_free(qdma, ring, i);
	spin_unlock_bh(&ring->lock);
}

static int econet_qdma_dma_disable(struct econet_qdma *qdma, u32 enable,
				   u32 busy)
{
	u32 val;

	econet_rmw(qdma->regs, REG_QDMA_GLOBAL_CFG, enable, 0);

	return readl_poll_timeout(qdma->regs + REG_QDMA_GLOBAL_CFG, val,
				  !(val & busy), USEC_PER_MSEC,
				  ECONET_QDMA_IDLE_TIMEOUT_US);
}

static int econet_qdma_tx_rings_restart(struct econet_qdma *qdma)
{
	struct net_device *netdev = qdma->port->netdev;
	int fetched = 0, dropped = 0;
	int i;

	napi_disable(&qdma->tx_napi);
	econet_qdma_tx_done(qdma, ECONET_DONE_NDESC);

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		fetched += econet_qdma_tx_fetched(qdma, i);

	for (i = 0; !fetched && i < ECONET_NUM_RINGS; i++)
		dropped += econet_qdma_tx_unfetched_free(qdma, i);

	napi_enable(&qdma->tx_napi);
	DEV_STATS_ADD(netdev, tx_dropped, dropped);

	if (!__ratelimit(&qdma->tx_restart_ratelimit))
		return fetched ? -EBUSY : 0;

	if (fetched)
		netdev_warn(netdev, "transmit rings kept, %d frames not done\n",
			    fetched);
	else
		netdev_warn(netdev, "transmit rings restarted, %d frames dropped\n",
			    dropped);

	return fetched ? -EBUSY : 0;
}

static void econet_qdma_tx_restart_fail(struct econet_qdma *qdma)
{
	u8 fails = READ_ONCE(qdma->tx_restart_fails) + 1;

	WRITE_ONCE(qdma->tx_restart_fails, fails);
	if (fails == ECONET_TX_RESTART_MAX)
		WRITE_ONCE(qdma->tx_restart_limits,
			   qdma->tx_restart_limits + 1);
}

static void econet_qdma_tx_restart_work(struct work_struct *work)
{
	struct econet_qdma *qdma = container_of(work, struct econet_qdma,
						tx_restart_work);
	int err;

	if (!READ_ONCE(qdma->tx_stalled))
		return;

	err = econet_qdma_dma_disable(qdma, QDMA_CFG_TX_DMA_EN_MASK,
				      QDMA_CFG_TX_DMA_BUSY_MASK);
	if (!err)
		err = econet_qdma_tx_rings_restart(qdma);
	else if (__ratelimit(&qdma->tx_restart_ratelimit))
		netdev_warn(qdma->port->netdev, "transmit DMA is still busy\n");

	if (err)
		econet_qdma_tx_restart_fail(qdma);

	econet_rmw(qdma->regs, REG_QDMA_GLOBAL_CFG, 0,
		   QDMA_CFG_TX_DMA_EN_MASK);

	local_bh_disable();
	napi_schedule(&qdma->tx_napi);
	local_bh_enable();
}

static int econet_qdma_done_init(struct econet_qdma *qdma)
{
	size_t size = ECONET_DONE_NDESC * sizeof(*qdma->done);
	struct device *dev = qdma->eth->dev;
	dma_addr_t dma_addr;

	qdma->done = dmam_alloc_coherent(dev, size, &dma_addr, GFP_KERNEL);
	if (!qdma->done)
		return -ENOMEM;

	memset(qdma->done, 0xff, size);
	netif_napi_add_tx(qdma->eth->napi_dev, &qdma->tx_napi,
			  econet_qdma_tx_poll);

	econet_wr(qdma->regs, REG_QDMA_DONE_BASE, lower_32_bits(dma_addr));
	econet_rmw(qdma->regs, REG_QDMA_DONE_CFG,
		   QDMA_DONE_THR_MASK | QDMA_DONE_SIZE_MASK,
		   FIELD_PREP(QDMA_DONE_THR_MASK, ECONET_DONE_INT_THR) |
		   FIELD_PREP(QDMA_DONE_SIZE_MASK, ECONET_DONE_NDESC));
	econet_wr(qdma->regs, REG_QDMA_DONE_WAIT, ECONET_DONE_WAIT_TIME);

	return 0;
}

static int econet_qdma_hwf_init(struct econet_qdma *qdma)
{
	struct device *dev = qdma->eth->dev;
	struct econet_hwf_desc *desc;
	dma_addr_t dma_addr;
	void *buf;
	u32 val;

	buf = dmam_alloc_coherent(dev, ECONET_HWF_NDESC * ECONET_HWF_BUF_SIZE,
				  &dma_addr, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	econet_wr(qdma->regs, REG_QDMA_HWF_BUF_BASE, lower_32_bits(dma_addr));

	desc = dmam_alloc_coherent(dev, ECONET_HWF_NDESC * sizeof(*desc),
				   &dma_addr, GFP_KERNEL);
	if (!desc)
		return -ENOMEM;

	econet_wr(qdma->regs, REG_QDMA_HWF_DESC_BASE, lower_32_bits(dma_addr));
	econet_rmw(qdma->regs, REG_QDMA_HWF_CFG,
		   QDMA_HWF_BUF_SIZE_MASK | QDMA_HWF_LOW_THR_MASK,
		   FIELD_PREP(QDMA_HWF_BUF_SIZE_MASK,
			      ECONET_HWF_BUF_SIZE_2048) |
		   FIELD_PREP(QDMA_HWF_LOW_THR_MASK, ECONET_HWF_LOW_THR));
	econet_rmw(qdma->regs, REG_QDMA_HWF_INIT,
		   QDMA_HWF_OVERHEAD_MASK | QDMA_HWF_DESC_NUM_MASK,
		   QDMA_HWF_INIT_START_MASK |
		   FIELD_PREP(QDMA_HWF_OVERHEAD_MASK, ECONET_HWF_OVERHEAD) |
		   FIELD_PREP(QDMA_HWF_DESC_NUM_MASK, ECONET_HWF_NDESC));

	return readl_poll_timeout(qdma->regs + REG_QDMA_HWF_INIT, val,
				  !(val & QDMA_HWF_INIT_START_MASK),
				  USEC_PER_MSEC, ECONET_HWF_INIT_TIMEOUT_US);
}

static void econet_qdma_cngst_max_set(struct econet_qdma *qdma, u32 chn,
				      u32 queue)
{
	econet_wr(qdma->regs, REG_QDMA_TX_CNGST_CHN_THR,
		  FIELD_PREP(QDMA_CNGST_THR_MAX_MASK, chn) |
		  FIELD_PREP(QDMA_CNGST_THR_MIN_MASK, ECONET_CNGST_CHN_MIN));
	econet_wr(qdma->regs, REG_QDMA_TX_CNGST_QUEUE_THR,
		  FIELD_PREP(QDMA_CNGST_THR_MAX_MASK, queue) |
		  FIELD_PREP(QDMA_CNGST_THR_MIN_MASK, ECONET_CNGST_QUEUE_MIN));
}

void econet_qdma_data_channels_set(struct econet_qdma *qdma,
				   unsigned int count)
{
	u32 chn = max_t(u32, ECONET_CNGST_DATA_MAX / max(count, 1U),
			ECONET_CNGST_CHN_MIN);

	econet_qdma_cngst_max_set(qdma, chn,
				  min_t(u32, ECONET_CNGST_QUEUE_MAX,
					chn - ECONET_CNGST_QUEUE_MIN));
}

static void econet_qdma_cngst_init(struct econet_qdma *qdma)
{
	econet_wr(qdma->regs, REG_QDMA_TX_METER_CFG,
		  QDMA_TX_METER_EN_MASK |
		  FIELD_PREP(QDMA_TX_METER_DIV_MASK, ECONET_TX_METER_DIV) |
		  FIELD_PREP(QDMA_TX_METER_SLICE_MASK, ECONET_TX_METER_SLICE));
	econet_wr(qdma->regs, REG_QDMA_TX_CNGST_TOTAL_THR,
		  FIELD_PREP(QDMA_CNGST_THR_MAX_MASK, ECONET_CNGST_TOTAL_MAX) |
		  FIELD_PREP(QDMA_CNGST_THR_MIN_MASK, ECONET_CNGST_TOTAL_MIN));
	econet_qdma_cngst_max_set(qdma, ECONET_CNGST_CHN_MAX,
				  ECONET_CNGST_QUEUE_MAX);
	econet_wr(qdma->regs, REG_QDMA_TX_CNGST_CFG,
		  QDMA_CNGST_TAIL_DROP_EN_MASK | QDMA_CNGST_DEI_DROP_EN_MASK |
		  QDMA_CNGST_DYN_EN_MASK | QDMA_CNGST_UPD_CFG_MASK |
		  QDMA_CNGST_UPD_PKT_MASK | QDMA_CNGST_UPD_TICK_MASK |
		  FIELD_PREP(QDMA_CNGST_DEI_SCALE_MASK,
			     ECONET_CNGST_DEI_SCALE_HALF) |
		  FIELD_PREP(QDMA_CNGST_TICK_MASK, ECONET_CNGST_TICK_US));
}

static int econet_rate_encode(u32 kbps, struct econet_rate *rate)
{
	u32 tick = ECONET_RATE_FAST_TICK;
	u32 unit, pir;

	rate->slow = kbps < ECONET_RATE_SLOW_MAX_KBPS;
	if (rate->slow)
		tick = ECONET_RATE_SLOW_TICK;

	unit = ECONET_RATE_TICK_KBPS / tick;
	pir = kbps / unit;
	if (!pir || pir > FIELD_MAX(QDMA_TX_RATE_PARAM_VALUE_MASK))
		return -ERANGE;

	rate->pir = pir;
	rate->pbs = (kbps / 2 + kbps / 8) / unit;

	return 0;
}

static int econet_qdma_rate_param_write(struct econet_qdma *qdma, u8 channel,
					enum econet_rate_param param, u16 value)
{
	u32 val;

	econet_wr(qdma->regs, REG_QDMA_TX_RATE_PARAM,
		  QDMA_TX_RATE_PARAM_WRITE_MASK |
		  FIELD_PREP(QDMA_TX_RATE_PARAM_TYPE_MASK, param) |
		  FIELD_PREP(QDMA_TX_RATE_PARAM_CHANNEL_MASK, channel) |
		  FIELD_PREP(QDMA_TX_RATE_PARAM_VALUE_MASK, value));

	return readl_poll_timeout(qdma->regs + REG_QDMA_TX_RATE_PARAM, val,
				  val & QDMA_TX_RATE_PARAM_DONE_MASK,
				  USEC_PER_MSEC, ECONET_RATE_TIMEOUT_US);
}

int econet_qdma_channel_rate_set(struct econet_qdma *qdma, u8 channel,
				 u32 kbps)
{
	struct econet_rate rate;
	u32 bit = BIT(channel);
	int err;

	if (qdma->tx_rate[channel] == kbps)
		return 0;

	qdma->tx_rate[channel] = 0;
	econet_rmw(qdma->regs, REG_QDMA_TX_RATE_CHN_EN, bit, 0);
	if (!kbps)
		return 0;

	err = econet_rate_encode(kbps, &rate);
	if (err)
		return err;

	econet_wr(qdma->regs, REG_QDMA_TX_RATE_CFG, QDMA_TX_RATE_EN_MASK |
		  FIELD_PREP(QDMA_TX_RATE_TICK_MASK, ECONET_RATE_FAST_TICK));
	econet_wr(qdma->regs, REG_QDMA_TX_RATE_SLOW_TICK,
		  FIELD_PREP(QDMA_TX_RATE_SLOW_TICK_MASK,
			     ECONET_RATE_SLOW_TICK));
	econet_rmw(qdma->regs, REG_QDMA_TX_RATE_CHN_FAST, bit,
		   rate.slow ? 0 : bit);

	err = econet_qdma_rate_param_write(qdma, channel, ECONET_RATE_PARAM_PIR,
					   rate.pir);
	if (!err)
		err = econet_qdma_rate_param_write(qdma, channel,
						   ECONET_RATE_PARAM_PBS,
						   rate.pbs);
	if (err)
		return err;

	econet_rmw(qdma->regs, REG_QDMA_TX_RATE_CHN_EN, 0, bit);
	qdma->tx_rate[channel] = kbps;

	return 0;
}

static void econet_qdma_hw_init(struct econet_qdma *qdma)
{
	econet_wr(qdma->regs, REG_QDMA_INT_ENABLE, 0);
	econet_wr(qdma->regs, REG_QDMA_INT_STATUS, U32_MAX);
	econet_wr(qdma->regs, REG_QDMA_GLOBAL_CFG,
		  QDMA_CFG_MSG_WORD_SWAP_MASK | QDMA_CFG_DSCP_BYTE_SWAP_MASK |
		  QDMA_CFG_PAYLOAD_BYTE_SWAP_MASK | QDMA_CFG_IRQ_EN_MASK |
		  QDMA_CFG_CHECK_DONE_MASK | QDMA_CFG_TX_WB_DONE_MASK |
		  FIELD_PREP(QDMA_CFG_BURST_SIZE_MASK,
			     ECONET_QDMA_BURST_128_BYTES));
	econet_wr(qdma->regs, REG_QDMA_TX_INT_DELAY, 0);
	econet_wr(qdma->regs, REG_QDMA_RX_INT_DELAY, 0);
	econet_wr(qdma->regs, REG_QDMA_RX_CPU_LIMIT, 0);
	econet_qdma_cngst_init(qdma);
}

static int econet_qdma_weight_set(struct econet_qdma *qdma, u8 channel,
				  u8 queue, u8 weight)
{
	u32 val;

	econet_wr(qdma->regs, REG_QDMA_TXWRR_WEIGHT,
		  QDMA_TXWRR_WRITE_MASK |
		  FIELD_PREP(QDMA_TXWRR_CHANNEL_MASK, channel) |
		  FIELD_PREP(QDMA_TXWRR_QUEUE_MASK, queue) |
		  FIELD_PREP(QDMA_TXWRR_VALUE_MASK, weight));

	return read_poll_timeout(econet_rr, val, val & QDMA_TXWRR_DONE_MASK,
				 USEC_PER_MSEC, ECONET_QDMA_WEIGHT_TIMEOUT_US,
				 true, qdma->regs, REG_QDMA_TXWRR_WEIGHT);
}

static int econet_qdma_weights_set(struct econet_qdma *qdma, u8 channel,
				   const u8 *weight)
{
	int err, i;

	econet_rmw(qdma->regs, REG_QDMA_TXWRR_MODE, 0,
		   QDMA_TXWRR_UNIT_16B_MASK | QDMA_TXWRR_COUNT_BYTES_MASK);

	for (i = 0; i < ECONET_NUM_QUEUES; i++) {
		err = econet_qdma_weight_set(qdma, channel, i, weight[i]);
		if (err)
			return err;
	}

	return 0;
}

int econet_qdma_sched_set(struct econet_qdma *qdma, u8 channel,
			  const struct econet_sched *sched)
{
	u32 shift = QDMA_CHN_QOS_MODE_SHIFT(channel);
	int err;

	if (sched->mode != ECONET_SCHED_SP) {
		err = econet_qdma_weights_set(qdma, channel, sched->weight);
		if (err)
			return err;
	}

	econet_rmw(qdma->regs, REG_QDMA_CHN_QOS_MODE(channel),
		   QDMA_CHN_QOS_MODE_MASK << shift, sched->mode << shift);

	return 0;
}

static int econet_qdma_rings_init(struct econet_qdma *qdma)
{
	int err, i;

	for (i = 0; i < ECONET_NUM_RINGS; i++) {
		err = econet_qdma_rx_ring_init(qdma, i);
		if (err)
			return err;
	}

	err = econet_qdma_done_init(qdma);
	if (err)
		return err;

	for (i = 0; i < ECONET_NUM_RINGS; i++) {
		err = econet_qdma_tx_ring_init(qdma, i);
		if (err)
			return err;
	}

	return econet_qdma_hwf_init(qdma);
}

int econet_qdma_init(struct econet_eth *eth, struct econet_qdma *qdma,
		     int irq)
{
	int id = qdma - eth->qdma;
	const char *name;
	int err;

	qdma->eth = eth;
	qdma->regs = eth->regs + ECONET_QDMA_BASE(id);
	raw_spin_lock_init(&qdma->irq_lock);
	INIT_WORK(&qdma->tx_restart_work, econet_qdma_tx_restart_work);
	ratelimit_state_init(&qdma->tx_restart_ratelimit,
			     ECONET_TX_LOG_INTERVAL, ECONET_TX_LOG_BURST);
	ratelimit_state_init(&qdma->tx_state_ratelimit, ECONET_TX_LOG_INTERVAL,
			     ECONET_TX_LOG_BURST);

	econet_wr(qdma->regs, REG_QDMA_GLOBAL_CFG, 0);
	econet_wr(qdma->regs, REG_QDMA_TX_CNGST_CFG, 0);

	err = econet_qdma_rings_init(qdma);
	if (err)
		return err;

	econet_qdma_hw_init(qdma);

	if (id == ECONET_QDMA_PON) {
		err = econet_qdma_irq_domain_init(qdma);
		if (err)
			return err;
	}

	name = devm_kasprintf(eth->dev, GFP_KERNEL, "%s-qdma%d",
			      dev_name(eth->dev), id);
	if (!name)
		return -ENOMEM;

	return devm_request_irq(eth->dev, irq, econet_qdma_irq, 0, name, qdma);
}

void econet_qdma_cleanup(struct econet_qdma *qdma)
{
	int i;

	if (qdma->tx_napi.dev)
		netif_napi_del(&qdma->tx_napi);

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		econet_qdma_rx_ring_cleanup(&qdma->rx[i]);
}

void econet_qdma_start(struct econet_qdma *qdma)
{
	int i;

	napi_enable(&qdma->tx_napi);
	for (i = 0; i < ECONET_NUM_RINGS; i++)
		napi_enable(&qdma->rx[i].napi);

	econet_rmw(qdma->regs, REG_QDMA_GLOBAL_CFG, 0,
		   QDMA_CFG_RX_DMA_EN_MASK | QDMA_CFG_TX_DMA_EN_MASK);

	local_bh_disable();
	napi_schedule(&qdma->tx_napi);
	for (i = 0; i < ECONET_NUM_RINGS; i++)
		napi_schedule(&qdma->rx[i].napi);
	local_bh_enable();
}

static u32 econet_qdma_tx_used(struct econet_qdma *qdma)
{
	u32 used = 0;
	int i;

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		used += ECONET_TX_NDESC - READ_ONCE(qdma->tx[i].free);

	return used;
}

static void econet_qdma_tx_held_log(struct econet_qdma *qdma)
{
	u32 held = econet_qdma_tx_used(qdma);

	WRITE_ONCE(qdma->tx_close_held, held);
	WRITE_ONCE(qdma->tx_close_held_total,
		   qdma->tx_close_held_total + held);
	if (held && __ratelimit(&qdma->tx_restart_ratelimit))
		netdev_warn(qdma->port->netdev,
			    "%u transmit descriptors not done at close\n",
			    held);
}

void econet_qdma_stop(struct econet_qdma *qdma)
{
	int err, i;

	cancel_work_sync(&qdma->tx_restart_work);
	err = econet_qdma_dma_disable(qdma, QDMA_CFG_RX_DMA_EN_MASK |
				      QDMA_CFG_TX_DMA_EN_MASK,
				      QDMA_CFG_DMA_BUSY_MASK);
	if (err)
		dev_warn(qdma->eth->dev, "qdma%d is still busy\n",
			 (int)(qdma - qdma->eth->qdma));

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		napi_disable(&qdma->rx[i].napi);
	napi_disable(&qdma->tx_napi);
	econet_qdma_irq_disable(qdma, ECONET_QDMA_INT_DONE_MASK);

	econet_qdma_tx_done(qdma, ECONET_DONE_NDESC);
	for (i = 0; i < ECONET_NUM_RINGS; i++)
		econet_qdma_tx_ring_flush(qdma, i);

	econet_qdma_tx_held_log(qdma);
}

static void econet_qdma_tx_state_log(struct econet_qdma *qdma,
				     struct net_device *netdev,
				     unsigned int queue)
{
	u32 done = econet_rr(qdma->regs, REG_QDMA_DONE_STATE);
	struct econet_ppe *ppe = qdma->eth->ppe;
	int id = qdma - qdma->eth->qdma;
	int i;

	netdev_err(netdev, "queue %u: qdma%d cfg %08x done head %u len %u\n",
		   queue, id, econet_rr(qdma->regs, REG_QDMA_GLOBAL_CFG),
		   (u32)FIELD_GET(QDMA_DONE_HEAD_MASK, done),
		   (u32)FIELD_GET(QDMA_DONE_LEN_MASK, done));
	netdev_err(netdev, "irq mask %08x enable %08x status %08x, ppe armed %d fault %d\n",
		   READ_ONCE(qdma->irq_mask),
		   econet_rr(qdma->regs, REG_QDMA_INT_ENABLE),
		   econet_rr(qdma->regs, REG_QDMA_INT_STATUS),
		   READ_ONCE(ppe->armed), READ_ONCE(ppe->fault));

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		netdev_err(netdev, "ring %d cpu %u dma %u free %u\n", i,
			   econet_rr(qdma->regs, REG_QDMA_TX_CPU_IDX(i)),
			   econet_rr(qdma->regs, REG_QDMA_TX_HW_IDX(i)),
			   READ_ONCE(qdma->tx[i].free));
}

void econet_qdma_tx_kick(struct econet_qdma *qdma, struct net_device *netdev,
			 unsigned int queue)
{
	if (!READ_ONCE(qdma->tx_stalled) && __ratelimit(&qdma->tx_state_ratelimit))
		econet_qdma_tx_state_log(qdma, netdev, queue);

	WRITE_ONCE(qdma->tx_stalled, true);
	napi_schedule(&qdma->tx_napi);
}

void econet_qdma_tx_timeout(struct econet_qdma *qdma,
			    struct net_device *netdev, unsigned int queue)
{
	if (READ_ONCE(qdma->tx_stalled) && !qdma->port->pon_conduit &&
	    READ_ONCE(qdma->tx_restart_fails) < ECONET_TX_RESTART_MAX)
		schedule_work(&qdma->tx_restart_work);
	else
		econet_qdma_tx_kick(qdma, netdev, queue);
}
