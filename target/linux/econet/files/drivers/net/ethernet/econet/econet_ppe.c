// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on mtk_ppe_offload.c in Linux for the flow block handling; register
 * facts from patches 930-271 and 930-306 of
 * https://github.com/Sirherobrine23/openwrt
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/jhash.h>
#include <linux/log2.h>
#include <linux/moduleparam.h>
#include <linux/ppp_defs.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/string_choices.h>
#include <linux/unaligned.h>
#include <net/addrconf.h>
#include <net/dsa.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/pon.h>

#include "econet_eth.h"
#include "econet_ppe.h"

#define ECONET_PPE_ENTRIES_MIN		1024
#define ECONET_PPE_ENTRIES_MAX		16384
#define ECONET_PPE_ACCOUNT_PERIOD	(10 * HZ)

#define ECONET_PPE_CACHE_POLL_US	1
#define ECONET_PPE_CACHE_TIMEOUT_US	USEC_PER_MSEC
#define ECONET_PPE_BUSY_POLL_US		20
#define ECONET_PPE_BUSY_TIMEOUT_US	USEC_PER_MSEC
#define ECONET_PPE_DRAIN_US		1000
#define ECONET_PPE_CHECK_INTERVAL	(HZ / 10)
#define ECONET_PPE_CLEAR_CHUNK		256
#define ECONET_PPE_LAN_QDMA		0
#define ECONET_PPE_DSA_PROTO_OFFSET	2
#define ECONET_PPE_DSA_DATA_OFFSET	4

#define ECONET_PPE_GLO_CFG_CHIP8_SET	\
	(BIT(1) | BIT(5) | BIT(6) | BIT(8) | BIT(9))
#define ECONET_PPE_GLO_CFG_CHIP8_CLEAR	\
	(GENMASK(4, 2) | BIT(10) | BIT(12))
#define ECONET_PPE_FLOW_CFG_CHIP8	0x0601f7c0
#define ECONET_PPE_IP_PROTO_CHK_ALL	U32_MAX
#define ECONET_PPE_IP_PROT0		\
	(FIELD_PREP_CONST(PPE_IP_PROT_MASK(0), IPPROTO_TCP) | \
	 FIELD_PREP_CONST(PPE_IP_PROT_MASK(1), IPPROTO_UDP) | \
	 FIELD_PREP_CONST(PPE_IP_PROT_MASK(2), IPPROTO_IPV6) | \
	 FIELD_PREP_CONST(PPE_IP_PROT_MASK(3), IPPROTO_IPIP))
#define ECONET_PPE_CAH_GATE_CHIP8	0x33
#define ECONET_PPE_MTU_REGS		3
#define ECONET_PPE_MTU_LAYERS		5
#define ECONET_PPE_HASH_MODE_CHIP8	0
#define ECONET_PPE_SEARCH_MISS_BUILD	3
#define ECONET_PPE_KEEPALIVE_OFF	0
#define ECONET_PPE_SCAN_MODE_OFF	0
#define ECONET_PPE_TB_CFG_AGE		\
	(PPE_TB_CFG_AGE_TCP_FIN_MASK | PPE_TB_CFG_AGE_UDP_MASK | \
	 PPE_TB_CFG_AGE_TCP_MASK | PPE_TB_CFG_AGE_UNBIND_MASK | \
	 PPE_TB_CFG_AGE_NON_L4_MASK)
#define ECONET_PPE_TB_CFG_MASK		\
	(PPE_TB_CFG_SCAN_MODE_MASK | PPE_TB_CFG_HASH_MODE_MASK | \
	 PPE_TB_CFG_KEEPALIVE_MASK | ECONET_PPE_TB_CFG_AGE | \
	 PPE_TB_CFG_AGE_PREBIND_MASK | PPE_TB_CFG_SEARCH_MISS_MASK)
#define ECONET_PPE_TB_CFG		\
	(FIELD_PREP_CONST(PPE_TB_CFG_SCAN_MODE_MASK, \
			  ECONET_PPE_SCAN_MODE_OFF) | \
	 FIELD_PREP_CONST(PPE_TB_CFG_HASH_MODE_MASK, \
			  ECONET_PPE_HASH_MODE_CHIP8) | \
	 FIELD_PREP_CONST(PPE_TB_CFG_KEEPALIVE_MASK, \
			  ECONET_PPE_KEEPALIVE_OFF) | \
	 ECONET_PPE_TB_CFG_AGE | \
	 FIELD_PREP_CONST(PPE_TB_CFG_SEARCH_MISS_MASK, \
			  ECONET_PPE_SEARCH_MISS_BUILD))
#define ECONET_PPE_UNBIND_AGE_PACKETS	1000
#define ECONET_PPE_UNBIND_AGE_DELTA	3
#define ECONET_PPE_BIND_AGE_NON_L4	1
#define ECONET_PPE_BIND_AGE_UDP		12
#define ECONET_PPE_BIND_AGE_TCP_FIN	1
#define ECONET_PPE_BIND_AGE_TCP		7
#define ECONET_PPE_HASH_SEED		0x12345678
#define ECONET_PPE_BIND_LIMIT_QUARTER	PPE_BIND_LIMIT0_QUARTER_MASK
#define ECONET_PPE_BIND_LIMIT_HALF	(PPE_BIND_LIMIT0_HALF_MASK >> 16)
#define ECONET_PPE_BIND_LIMIT_FULL	PPE_BIND_LIMIT1_FULL_MASK
#define ECONET_PPE_BIND_LIMIT_NON_L4	1
#define ECONET_PPE_BIND_RATE		30
#define ECONET_PPE_L2B_CFG_CHIP8	0x77d
#define ECONET_PPE_DFT_CPORT		\
	(FIELD_PREP_CONST(PPE_DFT_CPORT_MASK(ECONET_FPORT_GDM1), \
			  ECONET_FPORT_QDMA0_CPU) | \
	 FIELD_PREP_CONST(PPE_DFT_CPORT_MASK(ECONET_FPORT_GDM2), \
			  ECONET_FPORT_QDMA1_CPU))

#define ECONET_PPE_CFG_SET(_reg, _val)		{ (_reg), U32_MAX, (_val) }
#define ECONET_PPE_CFG_RMW(_reg, _mask, _val)	{ (_reg), (_mask), (_val) }
#define ECONET_PPE_CFG_SAVE(_reg)		{ (_reg), 0, 0 }

#define ECONET_PPE_REG(_reg)		(ECONET_PPE_BASE + (_reg))
#define ECONET_GDM_FWD_CFG(_base)	((_base) + REG_GDM_FWD_CFG)

#define ECONET_PPE_RULE_KEYS		\
	(BIT_ULL(FLOW_DISSECTOR_KEY_META) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_PORTS))
#define ECONET_PPE_RULE_KEYS_OPTIONAL	\
	(BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_PPPOE) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_VLAN) | \
	 BIT_ULL(FLOW_DISSECTOR_KEY_TCP))
#define ECONET_PPE_MANGLE_ETH_DEST_LO	((u32)~GENMASK(15, 0))

enum econet_ppe_cache_cmd {
	ECONET_PPE_CACHE_CMD_CLEAR_ALL = 4,
};

enum econet_ppe_crsn {
	ECONET_PPE_CRSN_HIT_UNBIND = 0x0e,
	ECONET_PPE_CRSN_HIT_UNBIND_RATE = 0x0f,
};

enum econet_ppe_omci_dev_id {
	ECONET_PPE_OMCI_DEV_ID_OFFSET = 3,
	ECONET_PPE_OMCI_DEV_ID_BASELINE = 0x0a,
	ECONET_PPE_OMCI_DEV_ID_EXTENDED = 0x0b,
};

enum econet_ppe_mangle_eth_offset {
	ECONET_PPE_MANGLE_ETH_DEST = 0,
	ECONET_PPE_MANGLE_ETH_MID = 4,
	ECONET_PPE_MANGLE_ETH_SRC = 8,
};

struct econet_ppe_l2 {
	struct net_device *odev;
	u8 dest[ETH_ALEN];
	u8 src[ETH_ALEN];
	int iif;
	__be16 proto;
	__be16 pppoe_iif_sid;
	u16 pppoe_sid;
	struct pon_flow_key iif_key;
	struct pon_flow_key odev_key;
	u8 vlan_pops;
};

struct econet_ppe_foe_layout {
	u8 tuple_words;
	u8 ib2;
	u8 data;
	u8 l2;
};

static const struct econet_ppe_foe_layout econet_ppe_foe_ipv4_layout = {
	.tuple_words	= ECONET_PPE_FOE_TUPLE_WORDS,
	.ib2		= ECONET_PPE_FOE_IPV4_IB2,
	.data		= ECONET_PPE_FOE_IPV4_DATA,
	.l2		= ECONET_PPE_FOE_IPV4_L2,
};

static const struct econet_ppe_foe_layout econet_ppe_foe_ipv6_layout = {
	.tuple_words	= ECONET_PPE_FOE_IPV6_TUPLE_WORDS,
	.ib2		= ECONET_PPE_FOE_IPV6_IB2,
	.data		= ECONET_PPE_FOE_IPV6_DATA,
	.l2		= ECONET_PPE_FOE_IPV6_L2,
};

struct econet_ppe_cfg_write {
	u32 reg;
	u32 mask;
	u32 val;
};

static const struct econet_ppe_cfg_write econet_ppe_cfg_writes[] = {
	ECONET_PPE_CFG_SET(REG_PPE_IP_PROTO_CHK, ECONET_PPE_IP_PROTO_CHK_ALL),
	ECONET_PPE_CFG_SET(REG_PPE_IP_PROT0, ECONET_PPE_IP_PROT0),
	ECONET_PPE_CFG_SET(REG_PPE_CAH_GATE, ECONET_PPE_CAH_GATE_CHIP8),
	ECONET_PPE_CFG_SAVE(REG_PPE_MTU(0)),
	ECONET_PPE_CFG_SAVE(REG_PPE_MTU(1)),
	ECONET_PPE_CFG_SAVE(REG_PPE_MTU(2)),
	ECONET_PPE_CFG_SET(REG_PPE_FLOW_CFG, ECONET_PPE_FLOW_CFG_CHIP8),
	ECONET_PPE_CFG_SET(REG_PPE_UNBIND_AGE,
			   FIELD_PREP_CONST(PPE_UNBIND_AGE_MIN_PACKETS_MASK,
					    ECONET_PPE_UNBIND_AGE_PACKETS) |
			   FIELD_PREP_CONST(PPE_UNBIND_AGE_DELTA_MASK,
					    ECONET_PPE_UNBIND_AGE_DELTA)),
	ECONET_PPE_CFG_SET(REG_PPE_BIND_AGE0,
			   FIELD_PREP_CONST(PPE_BIND_AGE0_DELTA_NON_L4_MASK,
					    ECONET_PPE_BIND_AGE_NON_L4) |
			   FIELD_PREP_CONST(PPE_BIND_AGE0_DELTA_UDP_MASK,
					    ECONET_PPE_BIND_AGE_UDP)),
	ECONET_PPE_CFG_SET(REG_PPE_BIND_AGE1,
			   FIELD_PREP_CONST(PPE_BIND_AGE1_DELTA_TCP_FIN_MASK,
					    ECONET_PPE_BIND_AGE_TCP_FIN) |
			   FIELD_PREP_CONST(PPE_BIND_AGE1_DELTA_TCP_MASK,
					    ECONET_PPE_BIND_AGE_TCP)),
	ECONET_PPE_CFG_RMW(REG_PPE_TB_CFG, ECONET_PPE_TB_CFG_MASK,
			   ECONET_PPE_TB_CFG),
	ECONET_PPE_CFG_SET(REG_PPE_HASH_SEED, ECONET_PPE_HASH_SEED),
	ECONET_PPE_CFG_SET(REG_PPE_BIND_LIMIT0,
			   FIELD_PREP_CONST(PPE_BIND_LIMIT0_HALF_MASK,
					    ECONET_PPE_BIND_LIMIT_HALF) |
			   FIELD_PREP_CONST(PPE_BIND_LIMIT0_QUARTER_MASK,
					    ECONET_PPE_BIND_LIMIT_QUARTER)),
	ECONET_PPE_CFG_SET(REG_PPE_BIND_LIMIT1,
			   FIELD_PREP_CONST(PPE_BIND_LIMIT1_NON_L4_MASK,
					    ECONET_PPE_BIND_LIMIT_NON_L4) |
			   FIELD_PREP_CONST(PPE_BIND_LIMIT1_FULL_MASK,
					    ECONET_PPE_BIND_LIMIT_FULL)),
	ECONET_PPE_CFG_SET(REG_PPE_BIND_RATE, ECONET_PPE_BIND_RATE),
	ECONET_PPE_CFG_SET(REG_PPE_L2B_CFG, ECONET_PPE_L2B_CFG_CHIP8),
	ECONET_PPE_CFG_RMW(REG_PPE_GLO_CFG,
			   ECONET_PPE_GLO_CFG_CHIP8_SET |
			   ECONET_PPE_GLO_CFG_CHIP8_CLEAR,
			   ECONET_PPE_GLO_CFG_CHIP8_SET),
	ECONET_PPE_CFG_SET(REG_PPE_DFT_CPORT, ECONET_PPE_DFT_CPORT),
};

static_assert(ARRAY_SIZE(econet_ppe_cfg_writes) == ECONET_PPE_CFG_REGS);

struct econet_ppe_reg_range {
	u16 first;
	u16 last;
};

static const struct econet_ppe_reg_range econet_ppe_reg_ranges[] = {
	{ REG_FE_FOE_TS, REG_FE_FOE_TS },
	{ ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE),
	  ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE) },
	{ ECONET_PPE_REG(REG_PPE_GLO_CFG), ECONET_PPE_REG(REG_PPE_DFT_CPORT) },
	{ ECONET_PPE_REG(REG_PPE_E84), ECONET_PPE_REG(REG_PPE_L2B_CFG) },
	{ ECONET_PPE_REG(REG_PPE_F08), ECONET_PPE_REG(REG_PPE_CAH_GATE) },
	{ ECONET_PPE_REG(REG_PPE_F80), ECONET_PPE_REG(REG_PPE_F80) },
	{ ECONET_GDM_FWD_CFG(ECONET_GDM2_BASE),
	  ECONET_GDM_FWD_CFG(ECONET_GDM2_BASE) },
	{ ECONET_GDM2_BASE + REG_GDM_MAC_LSB,
	  ECONET_GDM2_BASE + REG_GDM_MAC_MSB },
};

static const char * const econet_ppe_port_names[ECONET_NUM_QDMA] = {
	"gdm1", "gdm2",
};

static unsigned int econet_ppe_foe_entries = ECONET_PPE_ENTRIES_MAX;

static int econet_ppe_foe_entries_set(const char *val,
				      const struct kernel_param *kp)
{
	unsigned int num;
	int err;

	err = kstrtouint(val, 0, &num);
	if (err)
		return err;

	if (!is_power_of_2(num) || num < ECONET_PPE_ENTRIES_MIN ||
	    num > ECONET_PPE_ENTRIES_MAX)
		return -EINVAL;

	*(unsigned int *)kp->arg = num;

	return 0;
}

static const struct kernel_param_ops econet_ppe_foe_entries_ops = {
	.set	= econet_ppe_foe_entries_set,
	.get	= param_get_uint,
};

module_param_cb(ppe_entries, &econet_ppe_foe_entries_ops,
		&econet_ppe_foe_entries, 0444);
MODULE_PARM_DESC(ppe_entries,
		 "FOE table entries: 1024, 2048, 4096, 8192 or 16384");

static size_t econet_ppe_table_size(const struct econet_ppe *ppe)
{
	return ppe->foe_entries * sizeof(*ppe->foe);
}

static void econet_ppe_engine_stop(struct econet_ppe *ppe)
{
	ppe->glo_cfg = econet_rr(ppe->regs, REG_PPE_GLO_CFG);
	econet_wr(ppe->regs, REG_PPE_GLO_CFG,
		  ppe->glo_cfg & ~PPE_GLO_CFG_EN_MASK);
}

static void econet_ppe_table_set(struct econet_ppe *ppe)
{
	u32 size = ilog2(ppe->foe_entries / ECONET_PPE_ENTRIES_MIN);

	ppe->tb_base = econet_rr(ppe->regs, REG_PPE_TB_BASE);
	ppe->tb_cfg = econet_rr(ppe->regs, REG_PPE_TB_CFG);

	econet_wr(ppe->regs, REG_PPE_TB_BASE, lower_32_bits(ppe->foe_dma));
	econet_rmw(ppe->regs, REG_PPE_TB_CFG,
		   PPE_TB_CFG_ENTRY_80B_MASK | PPE_TB_CFG_SIZE_MASK,
		   PPE_TB_CFG_ENTRY_80B_MASK |
		   FIELD_PREP(PPE_TB_CFG_SIZE_MASK, size));
}

static void econet_ppe_table_restore(struct econet_ppe *ppe)
{
	econet_wr(ppe->regs, REG_PPE_TB_CFG, ppe->tb_cfg);
	econet_wr(ppe->regs, REG_PPE_TB_BASE, ppe->tb_base);
}

static void econet_ppe_engine_restore(struct econet_ppe *ppe)
{
	econet_wr(ppe->regs, REG_PPE_GLO_CFG, ppe->glo_cfg);
}

static void econet_ppe_engine_set(struct econet_ppe *ppe, bool on)
{
	econet_rmw(ppe->regs, REG_PPE_GLO_CFG, PPE_GLO_CFG_EN_MASK,
		   on ? PPE_GLO_CFG_EN_MASK : 0);
}

static int econet_ppe_cache_clear(struct econet_ppe *ppe)
{
	u32 val;
	int err;

	econet_rmw(ppe->regs, REG_PPE_CAH_GATE, PPE_CAH_GATE_EN_MASK, 0);
	econet_wr(ppe->regs, REG_PPE_CACHE_CTL,
		  FIELD_PREP(PPE_CACHE_CTL_CMD_MASK,
			     ECONET_PPE_CACHE_CMD_CLEAR_ALL) |
		  PPE_CACHE_CTL_REQ_MASK);
	err = readl_poll_timeout_atomic(ppe->regs + REG_PPE_CACHE_CTL, val,
					!(val & PPE_CACHE_CTL_REQ_MASK),
					ECONET_PPE_CACHE_POLL_US,
					ECONET_PPE_CACHE_TIMEOUT_US);
	econet_rmw(ppe->regs, REG_PPE_CAH_GATE, PPE_CAH_GATE_EN_MASK,
		   PPE_CAH_GATE_EN_MASK);
	if (err)
		dev_warn_ratelimited(ppe->eth->dev,
				     "PPE cache clear timed out\n");

	return err;
}

static int econet_ppe_idle_wait(struct econet_ppe *ppe)
{
	u32 val;
	int err;

	err = readl_poll_timeout(ppe->regs + REG_PPE_GLO_CFG, val,
				 !(val & PPE_GLO_CFG_BUSY_MASK),
				 ECONET_PPE_BUSY_POLL_US,
				 ECONET_PPE_BUSY_TIMEOUT_US);
	if (err)
		dev_warn(ppe->eth->dev, "PPE still busy\n");

	return err;
}

static void econet_ppe_table_clear(struct econet_ppe *ppe)
{
	u32 i;

	for (i = 0; i < ppe->foe_entries; i += ECONET_PPE_CLEAR_CHUNK) {
		memset(&ppe->foe[i], 0,
		       ECONET_PPE_CLEAR_CHUNK * sizeof(*ppe->foe));
		cond_resched();
	}
}

static unsigned int econet_ppe_mtu_max(struct econet_eth *eth)
{
	unsigned int mtu = ETH_DATA_LEN;
	int i;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++)
		if (eth->ports[i])
			mtu = max(mtu, READ_ONCE(eth->ports[i]->netdev->mtu));

	return mtu;
}

static void econet_ppe_mtu_set(struct econet_ppe *ppe)
{
	u32 len = ETH_HLEN + econet_ppe_mtu_max(ppe->eth);
	u32 val;
	int i;

	for (i = 0; i < ECONET_PPE_MTU_REGS; i++) {
		val = FIELD_PREP(PPE_MTU_EVEN_MASK, len + 2 * i * VLAN_HLEN);
		if (2 * i + 1 < ECONET_PPE_MTU_LAYERS)
			val |= FIELD_PREP(PPE_MTU_ODD_MASK,
					  len + (2 * i + 1) * VLAN_HLEN);
		econet_wr(ppe->regs, REG_PPE_MTU(i), val);
	}
}

static void econet_ppe_cfg_set(struct econet_ppe *ppe)
{
	const struct econet_ppe_cfg_write *write;
	u32 *saved = ppe->cfg_saved;
	int i;

	for (i = 0; i < ARRAY_SIZE(econet_ppe_cfg_writes); i++) {
		write = &econet_ppe_cfg_writes[i];
		saved[i] = econet_rr(ppe->regs, write->reg);
		econet_wr(ppe->regs, write->reg,
			  (saved[i] & ~write->mask) | write->val);
	}

	econet_ppe_mtu_set(ppe);
}

static void econet_ppe_cfg_restore(struct econet_ppe *ppe)
{
	int i = ARRAY_SIZE(econet_ppe_cfg_writes);

	while (i--)
		econet_wr(ppe->regs, econet_ppe_cfg_writes[i].reg,
			  ppe->cfg_saved[i]);
}

static void econet_ppe_account_update(struct econet_ppe *ppe,
				      enum econet_ppe_account_id id)
{
	void __iomem *regs = ppe->eth->regs + ECONET_PPE_ACCOUNT_BASE(id);
	struct econet_ppe_account *account = &ppe->accounts[id];

	lockdep_assert_held(&ppe->account_lock);

	account->packets += econet_rr(regs, REG_PPE_ACCOUNT_PKT_CNT);
	account->bytes += econet_rr(regs, REG_PPE_ACCOUNT_BYTE_CNT_L);
	account->bytes += (u64)econet_rr(regs, REG_PPE_ACCOUNT_BYTE_CNT_H) << 32;
}

static void econet_ppe_tx_drops_update(struct econet_ppe *ppe)
{
	void __iomem *regs = ppe->eth->regs + ECONET_GDM2_BASE;
	struct econet_ppe_tx_drops *drops = &ppe->tx_drops;
	u32 count = econet_rr(regs, REG_CDM_RXHWF_DROP_CNT);

	lockdep_assert_held(&ppe->account_lock);

	drops->packets += count - drops->last;
	drops->last = count;
}

static void econet_ppe_tx_sent_update(struct econet_ppe *ppe)
{
	u64 packets = ppe->accounts[ECONET_PPE_ACCOUNT_PON_TX].packets;
	u64 dropped = min(packets, ppe->tx_drops.packets);

	lockdep_assert_held(&ppe->account_lock);

	ppe->tx_sent = max(ppe->tx_sent, packets - dropped);
}

static void econet_ppe_accounts_update(struct econet_ppe *ppe)
{
	econet_ppe_tx_drops_update(ppe);
	econet_ppe_account_update(ppe, ECONET_PPE_ACCOUNT_PON_RX);
	econet_ppe_account_update(ppe, ECONET_PPE_ACCOUNT_PON_TX);
	econet_ppe_tx_sent_update(ppe);
}

static void econet_ppe_account_work_queue(struct econet_ppe *ppe)
{
	queue_delayed_work(system_freezable_wq, &ppe->account_work,
			   ECONET_PPE_ACCOUNT_PERIOD);
}

static void econet_ppe_account_work(struct work_struct *work)
{
	struct econet_ppe *ppe = container_of(to_delayed_work(work),
					      struct econet_ppe, account_work);

	spin_lock_bh(&ppe->account_lock);
	econet_ppe_accounts_update(ppe);
	spin_unlock_bh(&ppe->account_lock);

	econet_ppe_account_work_queue(ppe);
}

static bool econet_ppe_live(const struct econet_ppe *ppe)
{
	return ppe->armed && !ppe->fault;
}

static bool econet_ppe_pon_addr_valid(const struct net_device *netdev)
{
	u8 dev_id = netdev->dev_addr[ECONET_PPE_OMCI_DEV_ID_OFFSET];

	return dev_id != ECONET_PPE_OMCI_DEV_ID_BASELINE &&
	       dev_id != ECONET_PPE_OMCI_DEV_ID_EXTENDED;
}

static void econet_ppe_pon_fwd_set(struct econet_ppe *ppe)
{
	struct econet_port *port = ppe->eth->qdma[ECONET_QDMA_PON].port;
	u32 fport = ECONET_FPORT_QDMA1_CPU;

	lockdep_assert_held(&ppe->lock);

	if (!port || !port->pon_conduit)
		return;

	if (!ppe->pon_held && econet_ppe_live(ppe) &&
	    netif_running(port->netdev) &&
	    econet_ppe_pon_addr_valid(port->netdev))
		fport = ECONET_FPORT_PPE;

	econet_rmw(port->regs, REG_GDM_FWD_CFG, GDM_MYMAC_FPORT_MASK,
		   FIELD_PREP(GDM_MYMAC_FPORT_MASK, fport));
}

void econet_ppe_pon_update(struct econet_ppe *ppe)
{
	spin_lock_bh(&ppe->lock);
	econet_ppe_pon_fwd_set(ppe);
	spin_unlock_bh(&ppe->lock);
}

void econet_ppe_pon_hold(struct econet_ppe *ppe, bool hold)
{
	spin_lock_bh(&ppe->lock);
	ppe->pon_held = hold;
	econet_ppe_pon_fwd_set(ppe);
	spin_unlock_bh(&ppe->lock);
}

static void econet_ppe_cache_flush(struct econet_ppe *ppe)
{
	lockdep_assert_held(&ppe->lock);

	if (!econet_ppe_cache_clear(ppe) || !econet_ppe_live(ppe))
		return;

	econet_wr(ppe->eth->regs, ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE),
		  ppe->gdm1_fwd);
	econet_rmw(ppe->regs, REG_PPE_CAH_GATE, PPE_CAH_GATE_EN_MASK, 0);
	ppe->fault = true;
	econet_ppe_pon_fwd_set(ppe);
	dev_err(ppe->eth->dev, "PPE cache clear failed, disarming\n");
	schedule_work(&ppe->fault_work);
}

static const struct econet_ppe_foe_layout *econet_ppe_foe_layout_get(u32 ib1)
{
	switch (FIELD_GET(ECONET_PPE_FOE_IB1_PACKET_TYPE_MASK, ib1)) {
	case ECONET_PPE_FOE_PACKET_IPV4_HNAPT:
		return &econet_ppe_foe_ipv4_layout;
	case ECONET_PPE_FOE_PACKET_IPV6_5T:
		return &econet_ppe_foe_ipv6_layout;
	default:
		return NULL;
	}
}

static const struct econet_ppe_foe_layout *
econet_ppe_foe_layout(const struct econet_ppe_foe *foe)
{
	return econet_ppe_foe_layout_get(foe->word[ECONET_PPE_FOE_IB1]);
}

static u32 econet_ppe_tuple_hash(const struct econet_ppe_foe *foe)
{
	return jhash2(&foe->word[ECONET_PPE_FOE_TUPLE],
		      econet_ppe_foe_layout(foe)->tuple_words,
		      foe->word[ECONET_PPE_FOE_IB1] &
		      ECONET_PPE_FOE_IB1_UDP_MASK);
}

static bool econet_ppe_tuple_equal(const struct econet_ppe_foe *a,
				   const struct econet_ppe_foe *b)
{
	u32 ib1 = a->word[ECONET_PPE_FOE_IB1] ^ b->word[ECONET_PPE_FOE_IB1];

	return !(ib1 & (ECONET_PPE_FOE_IB1_UDP_MASK |
			ECONET_PPE_FOE_IB1_PACKET_TYPE_MASK)) &&
	       !memcmp(&a->word[ECONET_PPE_FOE_TUPLE],
		       &b->word[ECONET_PPE_FOE_TUPLE],
		       econet_ppe_foe_layout(a)->tuple_words * sizeof(u32));
}

static const struct econet_ppe_foe_layout *
econet_ppe_entry_key_read(const struct econet_ppe_foe *hwe,
			  struct econet_ppe_foe *key)
{
	const struct econet_ppe_foe_layout *layout;
	int i;

	key->word[ECONET_PPE_FOE_IB1] = READ_ONCE(hwe->word[ECONET_PPE_FOE_IB1]);
	layout = econet_ppe_foe_layout(key);
	if (!layout)
		return NULL;

	for (i = 0; i < layout->tuple_words; i++)
		key->word[ECONET_PPE_FOE_TUPLE + i] =
			READ_ONCE(hwe->word[ECONET_PPE_FOE_TUPLE + i]);

	return layout;
}

static struct econet_ppe_flow *econet_ppe_flow_find(struct econet_ppe *ppe,
						    unsigned long cookie)
{
	struct econet_ppe_flow *flow;

	hash_for_each_possible(ppe->flows, flow, cookie_node, cookie)
		if (flow->cookie == cookie)
			return flow;

	return NULL;
}

static struct econet_ppe_flow *
econet_ppe_tuple_find(struct econet_ppe *ppe, const struct econet_ppe_foe *foe)
{
	struct econet_ppe_flow *flow;

	hash_for_each_possible(ppe->tuples, flow, tuple_node,
			       econet_ppe_tuple_hash(foe))
		if (econet_ppe_tuple_equal(&flow->foe, foe))
			return flow;

	return NULL;
}

static void econet_ppe_entry_invalidate(struct econet_ppe *ppe, u32 index)
{
	u32 *ib1 = &ppe->foe[index].word[ECONET_PPE_FOE_IB1];

	WRITE_ONCE(*ib1, (READ_ONCE(*ib1) & ~ECONET_PPE_FOE_IB1_STATE_MASK) |
		   FIELD_PREP(ECONET_PPE_FOE_IB1_STATE_MASK,
			      ECONET_PPE_FOE_STATE_INVALID));
}

static u32 econet_ppe_flow_state(struct econet_ppe *ppe,
				 struct econet_ppe_flow *flow)
{
	struct econet_ppe_foe key;

	if (flow->index == ECONET_PPE_FOE_INDEX_NONE)
		return ECONET_PPE_FOE_STATE_INVALID;

	if (!econet_ppe_entry_key_read(&ppe->foe[flow->index], &key) ||
	    !econet_ppe_tuple_equal(&flow->foe, &key)) {
		flow->index = ECONET_PPE_FOE_INDEX_NONE;
		return ECONET_PPE_FOE_STATE_INVALID;
	}

	return FIELD_GET(ECONET_PPE_FOE_IB1_STATE_MASK,
			 key.word[ECONET_PPE_FOE_IB1]);
}

static bool econet_ppe_flow_remove(struct econet_ppe *ppe,
				   struct econet_ppe_flow *flow)
{
	bool bound;

	lockdep_assert_held(&ppe->lock);

	bound = econet_ppe_flow_state(ppe, flow) !=
		ECONET_PPE_FOE_STATE_INVALID;

	if (bound)
		econet_ppe_entry_invalidate(ppe, flow->index);

	hash_del(&flow->cookie_node);
	hash_del(&flow->tuple_node);
	kfree(flow);

	return bound;
}

static void econet_ppe_flows_drop(struct econet_ppe *ppe, u16 gem)
{
	struct econet_ppe_flow *flow;
	struct hlist_node *tmp;
	bool bound = false;
	int bkt;

	hash_for_each_safe(ppe->flows, bkt, tmp, flow, cookie_node) {
		if (gem != PON_GEM_ANY && flow->pon_gem != gem &&
		    flow->pon_gem != PON_GEM_ANY)
			continue;

		bound |= econet_ppe_flow_remove(ppe, flow);
	}

	if (bound)
		econet_ppe_cache_flush(ppe);
}

static int econet_ppe_engine_arm(struct econet_ppe *ppe)
{
	void __iomem *regs = ppe->eth->regs;
	struct econet_port *lan;
	int err;

	lan = ppe->eth->qdma[ECONET_PPE_LAN_QDMA].port;
	if (ppe->armed)
		return 0;

	if (!lan || !netif_running(lan->netdev))
		return -ENETDOWN;

	econet_ppe_table_clear(ppe);
	econet_ppe_cfg_set(ppe);
	econet_ppe_engine_set(ppe, true);
	err = econet_ppe_cache_clear(ppe);
	if (err) {
		econet_ppe_engine_set(ppe, false);
		econet_ppe_cfg_restore(ppe);
		return err;
	}

	spin_lock_bh(&ppe->lock);
	ppe->gdm1_fwd = econet_rr(regs, ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE));
	ppe->armed = true;
	spin_unlock_bh(&ppe->lock);

	econet_wr(regs, ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE),
		  (ppe->gdm1_fwd & ~ECONET_GDM_FPORT_MASK) |
		  econet_gdm_fport(ECONET_FPORT_PPE));
	econet_ppe_pon_update(ppe);

	return 0;
}

static void econet_ppe_engine_disarm(struct econet_ppe *ppe)
{
	if (!ppe->armed)
		return;

	econet_wr(ppe->eth->regs, ECONET_GDM_FWD_CFG(ECONET_GDM1_BASE),
		  ppe->gdm1_fwd);

	spin_lock_bh(&ppe->lock);
	ppe->armed = false;
	econet_ppe_pon_fwd_set(ppe);
	econet_ppe_flows_drop(ppe, PON_GEM_ANY);
	spin_unlock_bh(&ppe->lock);

	usleep_range(ECONET_PPE_DRAIN_US, 2 * ECONET_PPE_DRAIN_US);
	econet_ppe_idle_wait(ppe);
	econet_ppe_table_clear(ppe);
	econet_ppe_cache_clear(ppe);
	econet_ppe_engine_set(ppe, false);
	econet_ppe_cfg_restore(ppe);
}

void econet_ppe_arm(struct econet_ppe *ppe)
{
	mutex_lock(&ppe->arm_lock);
	if (!READ_ONCE(ppe->fault) && !econet_ppe_engine_arm(ppe))
		econet_ppe_account_work_queue(ppe);
	mutex_unlock(&ppe->arm_lock);
}

static void econet_ppe_fault_disarm(struct econet_ppe *ppe)
{
	econet_ppe_engine_disarm(ppe);
	cancel_delayed_work_sync(&ppe->account_work);
	spin_lock_bh(&ppe->lock);
	ppe->fault = false;
	spin_unlock_bh(&ppe->lock);
}

void econet_ppe_disarm(struct econet_ppe *ppe)
{
	mutex_lock(&ppe->arm_lock);
	econet_ppe_fault_disarm(ppe);
	mutex_unlock(&ppe->arm_lock);
}

void econet_ppe_mtu_update(struct econet_ppe *ppe)
{
	mutex_lock(&ppe->arm_lock);
	if (ppe->armed)
		econet_ppe_mtu_set(ppe);
	mutex_unlock(&ppe->arm_lock);
}

static void econet_ppe_fault_work(struct work_struct *work)
{
	struct econet_ppe *ppe = container_of(work, struct econet_ppe,
					      fault_work);

	mutex_lock(&ppe->arm_lock);
	if (READ_ONCE(ppe->fault))
		econet_ppe_fault_disarm(ppe);
	mutex_unlock(&ppe->arm_lock);
}

void econet_ppe_pon_stats_get(struct econet_ppe *ppe,
			      struct pon_conduit_stats *stats)
{
	const struct econet_ppe_account *rx, *tx;

	rx = &ppe->accounts[ECONET_PPE_ACCOUNT_PON_RX];
	tx = &ppe->accounts[ECONET_PPE_ACCOUNT_PON_TX];

	spin_lock_bh(&ppe->account_lock);
	econet_ppe_accounts_update(ppe);
	stats->rx_packets = rx->packets;
	stats->rx_bytes = rx->bytes;
	stats->tx_packets = ppe->tx_sent;
	stats->tx_bytes = tx->bytes;
	stats->tx_dropped = tx->packets - ppe->tx_sent;
	spin_unlock_bh(&ppe->account_lock);
}

static void econet_ppe_accounts_init(struct econet_ppe *ppe)
{
	struct pon_conduit_stats stats;

	spin_lock_init(&ppe->account_lock);
	INIT_DELAYED_WORK(&ppe->account_work, econet_ppe_account_work);
	econet_ppe_pon_stats_get(ppe, &stats);
	memset(ppe->accounts, 0, sizeof(ppe->accounts));
	ppe->tx_drops.packets = 0;
	ppe->tx_sent = 0;
}

int econet_ppe_init(struct econet_eth *eth)
{
	struct econet_ppe *ppe;
	u32 chip;
	int err;

	ppe = devm_kzalloc(eth->dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe)
		return -ENOMEM;

	err = regmap_read(eth->scu, REG_SCU_CHIP_ID, &chip);
	if (err)
		return err;

	err = devm_mutex_init(eth->dev, &ppe->arm_lock);
	if (err)
		return err;

	spin_lock_init(&ppe->lock);
	INIT_LIST_HEAD(&ppe->blocks);
	INIT_WORK(&ppe->fault_work, econet_ppe_fault_work);
	ppe->eth = eth;
	ppe->regs = eth->regs + ECONET_PPE_BASE;
	ppe->chip_id = FIELD_GET(SCU_CHIP_ID_MASK, chip);
	ppe->foe_entries = econet_ppe_foe_entries;
	ppe->check_time = devm_kcalloc(eth->dev, ppe->foe_entries,
				       sizeof(*ppe->check_time), GFP_KERNEL);
	if (!ppe->check_time)
		return -ENOMEM;

	ppe->foe = dma_alloc_coherent(eth->dev, econet_ppe_table_size(ppe),
				      &ppe->foe_dma, GFP_KERNEL);
	if (!ppe->foe)
		return -ENOMEM;

	econet_ppe_engine_stop(ppe);
	econet_ppe_table_set(ppe);
	econet_ppe_accounts_init(ppe);
	eth->ppe = ppe;

	return 0;
}

void econet_ppe_deinit(struct econet_eth *eth)
{
	struct econet_ppe *ppe = eth->ppe;

	cancel_work_sync(&ppe->fault_work);
	econet_ppe_table_restore(ppe);
	econet_ppe_engine_restore(ppe);
	dma_free_coherent(eth->dev, econet_ppe_table_size(ppe), ppe->foe,
			  ppe->foe_dma);
}

static __be16 econet_ppe_pppoe_iif_sid_get(const struct flow_rule *rule)
{
	struct flow_match_pppoe pppoe;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PPPOE))
		return 0;

	flow_rule_match_pppoe(rule, &pppoe);

	return pppoe.key->session_id;
}

static int econet_ppe_vlan_iif_get(const struct flow_rule *rule,
				   struct pon_flow_key *key)
{
	struct flow_match_vlan vlan;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN))
		return 0;

	flow_rule_match_vlan(rule, &vlan);
	if (vlan.mask->vlan_id != VLAN_VID_MASK || vlan.mask->vlan_priority)
		return -EOPNOTSUPP;

	key->tags[0].tpid = ntohs(vlan.key->vlan_tpid);
	key->tags[0].vid = vlan.key->vlan_id;
	key->num_tags = 1;

	return 0;
}

static u32 econet_ppe_ports_word(const struct flow_rule *rule)
{
	struct flow_match_ports ports;

	flow_rule_match_ports(rule, &ports);

	return FIELD_PREP(ECONET_PPE_FOE_SPORT_MASK,
			  be16_to_cpu(ports.key->src)) |
	       FIELD_PREP(ECONET_PPE_FOE_DPORT_MASK,
			  be16_to_cpu(ports.key->dst));
}

static void econet_ppe_ipv4_tuple_set(const struct flow_rule *rule,
				      struct econet_ppe_foe *foe)
{
	struct flow_match_ipv4_addrs addrs;

	flow_rule_match_ipv4_addrs(rule, &addrs);

	foe->word[ECONET_PPE_FOE_ORIG_SADDR] = be32_to_cpu(addrs.key->src);
	foe->word[ECONET_PPE_FOE_ORIG_DADDR] = be32_to_cpu(addrs.key->dst);
	foe->word[ECONET_PPE_FOE_ORIG_PORTS] = econet_ppe_ports_word(rule);
	memcpy(&foe->word[ECONET_PPE_FOE_NEW_SADDR],
	       &foe->word[ECONET_PPE_FOE_ORIG_SADDR],
	       ECONET_PPE_FOE_TUPLE_WORDS * sizeof(u32));
}

static void econet_ppe_ipv6_tuple_set(const struct flow_rule *rule,
				      struct econet_ppe_foe *foe)
{
	struct flow_match_ipv6_addrs addrs;

	flow_rule_match_ipv6_addrs(rule, &addrs);

	be32_to_cpu_array(&foe->word[ECONET_PPE_FOE_IPV6_SADDR],
			  addrs.key->src.s6_addr32,
			  ARRAY_SIZE(addrs.key->src.s6_addr32));
	be32_to_cpu_array(&foe->word[ECONET_PPE_FOE_IPV6_DADDR],
			  addrs.key->dst.s6_addr32,
			  ARRAY_SIZE(addrs.key->dst.s6_addr32));
	foe->word[ECONET_PPE_FOE_IPV6_PORTS] = econet_ppe_ports_word(rule);
}

static int econet_ppe_rule_match(struct flow_cls_offload *cls,
				 struct econet_ppe_foe *foe,
				 struct econet_ppe_l2 *l2)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	u64 keys = rule->match.dissector->used_keys;
	struct flow_match_control control;
	struct flow_match_basic basic;
	struct flow_match_meta meta;
	u16 addr_type;
	bool ipv6;

	if ((keys & ECONET_PPE_RULE_KEYS) != ECONET_PPE_RULE_KEYS ||
	    keys & ~(ECONET_PPE_RULE_KEYS | ECONET_PPE_RULE_KEYS_OPTIONAL))
		return -EOPNOTSUPP;

	flow_rule_match_meta(rule, &meta);
	l2->iif = meta.key->ingress_ifindex;

	flow_rule_match_control(rule, &control);
	addr_type = control.key->addr_type;
	ipv6 = addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS;
	if ((!ipv6 && addr_type != FLOW_DISSECTOR_KEY_IPV4_ADDRS) ||
	    !flow_rule_match_key(rule, addr_type) ||
	    flow_rule_has_control_flags(control.mask->flags,
					cls->common.extack))
		return -EOPNOTSUPP;

	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_TCP &&
	    basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	l2->proto = basic.key->n_proto;
	l2->pppoe_iif_sid = econet_ppe_pppoe_iif_sid_get(rule);
	if (econet_ppe_vlan_iif_get(rule, &l2->iif_key))
		return -EOPNOTSUPP;

	foe->word[ECONET_PPE_FOE_IB1] =
		FIELD_PREP(ECONET_PPE_FOE_IB1_STATE_MASK,
			   ECONET_PPE_FOE_STATE_BIND) |
		FIELD_PREP(ECONET_PPE_FOE_IB1_PACKET_TYPE_MASK,
			   ipv6 ? ECONET_PPE_FOE_PACKET_IPV6_5T :
				  ECONET_PPE_FOE_PACKET_IPV4_HNAPT) |
		FIELD_PREP(ECONET_PPE_FOE_IB1_UDP_MASK,
			   basic.key->ip_proto == IPPROTO_UDP) |
		ECONET_PPE_FOE_IB1_TTL_MASK | ECONET_PPE_FOE_IB1_CACHE_MASK;
	if (ipv6)
		econet_ppe_ipv6_tuple_set(rule, foe);
	else
		econet_ppe_ipv4_tuple_set(rule, foe);

	return 0;
}

static int econet_ppe_mangle_eth_mid(u32 mask, u32 val,
				     struct econet_ppe_l2 *l2)
{
	u16 half;

	if (mask == ECONET_PPE_MANGLE_ETH_DEST_LO) {
		half = val;
		memcpy(&l2->dest[4], &half, sizeof(half));
		return 0;
	}

	half = val >> 16;
	memcpy(l2->src, &half, sizeof(half));

	return 0;
}

static int econet_ppe_mangle_eth(const struct flow_action_entry *act,
				 struct econet_ppe_l2 *l2)
{
	u32 val = act->mangle.val;

	switch (act->mangle.offset) {
	case ECONET_PPE_MANGLE_ETH_DEST:
		memcpy(l2->dest, &val, sizeof(val));
		return 0;
	case ECONET_PPE_MANGLE_ETH_MID:
		return econet_ppe_mangle_eth_mid(act->mangle.mask, val, l2);
	case ECONET_PPE_MANGLE_ETH_SRC:
		memcpy(&l2->src[2], &val, sizeof(val));
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static void econet_ppe_mangle_word(const struct flow_action_entry *act,
				   u32 *word)
{
	u32 mask = be32_to_cpu((__force __be32)act->mangle.mask);
	u32 val = be32_to_cpu((__force __be32)act->mangle.val);

	*word = (*word & mask) | (val & ~mask);
}

static int econet_ppe_mangle_ip4(const struct flow_action_entry *act,
				 struct econet_ppe_foe *foe)
{
	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		econet_ppe_mangle_word(act, &foe->word[ECONET_PPE_FOE_NEW_SADDR]);
		return 0;
	case offsetof(struct iphdr, daddr):
		econet_ppe_mangle_word(act, &foe->word[ECONET_PPE_FOE_NEW_DADDR]);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int econet_ppe_mangle_ports(const struct flow_action_entry *act,
				   struct econet_ppe_foe *foe)
{
	if (act->mangle.offset)
		return -EOPNOTSUPP;

	econet_ppe_mangle_word(act, &foe->word[ECONET_PPE_FOE_NEW_PORTS]);

	return 0;
}

static int econet_ppe_mangle_apply(const struct flow_action_entry *act,
				   struct econet_ppe_foe *foe,
				   struct econet_ppe_l2 *l2)
{
	if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH)
		return econet_ppe_mangle_eth(act, l2);

	if (econet_ppe_foe_layout(foe) != &econet_ppe_foe_ipv4_layout)
		return -EOPNOTSUPP;

	switch (act->mangle.htype) {
	case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
		return econet_ppe_mangle_ip4(act, foe);
	case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
	case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
		return econet_ppe_mangle_ports(act, foe);
	default:
		return -EOPNOTSUPP;
	}
}

static int econet_ppe_pppoe_push(const struct flow_action_entry *act,
				 struct econet_ppe_l2 *l2)
{
	if (!act->pppoe.sid || l2->pppoe_sid)
		return -EOPNOTSUPP;

	l2->pppoe_sid = act->pppoe.sid;

	return 0;
}

static int econet_ppe_vlan_push(const struct flow_action_entry *act,
				struct econet_ppe_l2 *l2)
{
	struct pon_flow_key *key = &l2->odev_key;

	if (key->num_tags || l2->pppoe_sid)
		return -EOPNOTSUPP;

	key->tags[0].tpid = ntohs(act->vlan.proto);
	key->tags[0].vid = act->vlan.vid;
	key->num_tags = 1;
	key->pbit = act->vlan.prio;
	key->pbit_valid = true;

	return 0;
}

static int econet_ppe_action_apply(const struct flow_action_entry *act,
				   struct econet_ppe_foe *foe,
				   struct econet_ppe_l2 *l2)
{
	switch (act->id) {
	case FLOW_ACTION_MANGLE:
		return econet_ppe_mangle_apply(act, foe, l2);
	case FLOW_ACTION_REDIRECT:
		l2->odev = act->dev;
		return 0;
	case FLOW_ACTION_PPPOE_PUSH:
		return econet_ppe_pppoe_push(act, l2);
	case FLOW_ACTION_VLAN_PUSH:
		return econet_ppe_vlan_push(act, l2);
	case FLOW_ACTION_VLAN_POP:
		l2->vlan_pops++;
		return 0;
	case FLOW_ACTION_CSUM:
	case FLOW_ACTION_PRIORITY:
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int econet_ppe_rule_parse(struct flow_cls_offload *cls,
				 struct econet_ppe_foe *foe,
				 struct econet_ppe_l2 *l2)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	struct flow_action_entry *act;
	int err, i;

	err = econet_ppe_rule_match(cls, foe, l2);
	if (err)
		return err;

	flow_action_for_each(i, act, &rule->action) {
		err = econet_ppe_action_apply(act, foe, l2);
		if (err)
			return err;
	}

	if (!l2->odev || !is_valid_ether_addr(l2->dest) ||
	    !is_valid_ether_addr(l2->src) ||
	    l2->vlan_pops != l2->iif_key.num_tags)
		return -EOPNOTSUPP;

	return 0;
}

static int econet_ppe_egress_tag_set(struct econet_ppe_egress *egress)
{
	const struct pon_vlan_tag *tag = &egress->tags[0];

	if (!egress->num_tags)
		return 0;

	if (egress->num_tags > 1)
		return -EOPNOTSUPP;

	switch (tag->tpid) {
	case ETH_P_8021Q:
		egress->vlan_tpid = ECONET_PPE_FOE_VLAN_TPID_8021Q;
		break;
	case ETH_P_8021AD:
		egress->vlan_tpid = ECONET_PPE_FOE_VLAN_TPID_8021AD;
		break;
	default:
		return -EOPNOTSUPP;
	}

	egress->vlan_layer = egress->num_tags;
	egress->vlan_tci = FIELD_PREP(VLAN_PRIO_MASK, tag->pbit) |
			   FIELD_PREP(VLAN_VID_MASK, tag->vid);

	return 0;
}

static int econet_ppe_pon_egress_get(struct econet_ppe *ppe,
				     const struct econet_ppe_l2 *l2,
				     struct econet_ppe_egress *egress)
{
	int err;

	if (l2->iif_key.num_tags)
		return -EOPNOTSUPP;

	err = econet_pon_flow_egress(ppe->eth, l2->odev, &l2->odev_key,
				     egress);
	if (!err)
		err = econet_ppe_egress_tag_set(egress);
	if (err)
		return err;

	egress->etype = egress->pon_gem;
	egress->pse_port = ECONET_FPORT_QDMA_HWF;
	egress->qos = true;

	return 0;
}

static bool econet_ppe_dev_is_lan(struct net_device *netdev,
				  struct net_device *lan)
{
	struct dsa_port *dp;

	if (netdev == lan)
		return true;

	if (!IS_ENABLED(CONFIG_NET_DSA))
		return false;

	dp = dsa_port_from_netdev(netdev);

	return !IS_ERR(dp) && dsa_port_to_conduit(dp) == lan;
}

static bool econet_ppe_ingress_is_lan(struct net_device *lan, int ifindex)
{
	struct net_device *netdev;
	bool is_lan;

	netdev = dev_get_by_index(dev_net(lan), ifindex);
	if (!netdev)
		return false;

	is_lan = econet_ppe_dev_is_lan(netdev, lan);
	dev_put(netdev);

	return is_lan;
}

static void econet_ppe_lan_queue_set(struct econet_ppe_egress *egress,
				     int channel)
{
	if (channel >= ECONET_LAN_NUM_CHANNELS)
		return;

	egress->qos = true;
	egress->queue = ECONET_BULK_QUEUE;
	egress->channel = channel;
}

static void econet_ppe_dsa_tag_set(struct net_device *netdev,
				   struct econet_ppe_egress *egress)
{
	struct dsa_port *dp;

	if (!IS_ENABLED(CONFIG_NET_DSA))
		return;

	dp = dsa_port_from_netdev(netdev);
	if (IS_ERR(dp))
		return;

	egress->etype = BIT(dp->index);
	egress->vlan_layer = 1;
	econet_ppe_lan_queue_set(egress, dp->index);
}

static int econet_ppe_lan_egress_get(struct econet_ppe *ppe,
				     struct econet_ppe_l2 *l2,
				     struct econet_ppe_egress *egress)
{
	int err;

	if (l2->odev_key.num_tags)
		return -EOPNOTSUPP;

	err = econet_pon_flow_ingress(ppe->eth, dev_net(l2->odev), l2->iif,
				      &l2->iif_key, egress);
	if (err)
		return err;

	if (egress->rx_tag.tpid && l2->pppoe_iif_sid)
		return -EOPNOTSUPP;

	l2->iif = egress->rx_iif;
	egress->etype = be16_to_cpu(l2->proto);
	egress->pse_port = ECONET_FPORT_GDM1;
	econet_ppe_dsa_tag_set(l2->odev, egress);

	return 0;
}

static int econet_ppe_egress_get(struct econet_ppe *ppe,
				 struct econet_ppe_l2 *l2,
				 struct econet_ppe_egress *egress)
{
	struct econet_port *lan = ppe->eth->qdma[ECONET_PPE_LAN_QDMA].port;

	if (!lan)
		return -EOPNOTSUPP;

	if (!l2->pppoe_iif_sid &&
	    econet_ppe_ingress_is_lan(lan->netdev, l2->iif)) {
		l2->iif = lan->netdev->ifindex;
		return econet_ppe_pon_egress_get(ppe, l2, egress);
	}

	if (!l2->pppoe_sid && econet_ppe_dev_is_lan(l2->odev, lan->netdev))
		return econet_ppe_lan_egress_get(ppe, l2, egress);

	return -EOPNOTSUPP;
}

static void econet_ppe_foe_egress_set(struct econet_ppe_foe *foe,
				      const struct econet_ppe_l2 *l2,
				      const struct econet_ppe_egress *egress)
{
	const struct econet_ppe_foe_layout *layout = econet_ppe_foe_layout(foe);
	u32 *l2_word = &foe->word[layout->l2];

	foe->word[ECONET_PPE_FOE_IB1] |=
		FIELD_PREP(ECONET_PPE_FOE_IB1_PPPOE_MASK, !!l2->pppoe_sid) |
		FIELD_PREP(ECONET_PPE_FOE_IB1_VLAN_TPID_MASK,
			   egress->vlan_tpid) |
		FIELD_PREP(ECONET_PPE_FOE_IB1_VLAN_LAYER_MASK,
			   egress->vlan_layer);
	foe->word[layout->ib2] =
		FIELD_PREP(ECONET_PPE_FOE_IB2_PORT_AG_MASK, egress->account) |
		FIELD_PREP(ECONET_PPE_FOE_IB2_PORT_MG_MASK,
			   ECONET_PPE_FOE_PORT_MG_NONE) |
		FIELD_PREP(ECONET_PPE_FOE_IB2_PSE_PORT_MASK, egress->pse_port) |
		FIELD_PREP(ECONET_PPE_FOE_IB2_PSE_QOS_MASK, egress->qos) |
		FIELD_PREP(ECONET_PPE_FOE_IB2_QID_MASK, egress->queue);
	foe->word[layout->data] =
		FIELD_PREP(ECONET_PPE_FOE_DATA_CHANNEL_MASK, egress->channel);
	l2_word[ECONET_PPE_L2_ETYPE] =
		FIELD_PREP(ECONET_PPE_FOE_L2_ETYPE_MASK, egress->etype) |
		FIELD_PREP(ECONET_PPE_FOE_L2_VLAN1_MASK, egress->vlan_tci);
	l2_word[ECONET_PPE_L2_DMAC_HI] = get_unaligned_be32(l2->dest);
	l2_word[ECONET_PPE_L2_DMAC_LO] =
		FIELD_PREP(ECONET_PPE_FOE_L2_MAC_LO_MASK,
			   get_unaligned_be16(&l2->dest[4]));
	l2_word[ECONET_PPE_L2_SMAC_HI] = get_unaligned_be32(l2->src);
	l2_word[ECONET_PPE_L2_SMAC_LO] =
		FIELD_PREP(ECONET_PPE_FOE_L2_MAC_LO_MASK,
			   get_unaligned_be16(&l2->src[4])) |
		FIELD_PREP(ECONET_PPE_FOE_L2_PPPOE_ID_MASK, l2->pppoe_sid);
}

static u32 econet_ppe_flush_gen_get(struct econet_ppe *ppe)
{
	u32 gen;

	spin_lock_bh(&ppe->lock);
	gen = ppe->flush_gen;
	spin_unlock_bh(&ppe->lock);

	return gen;
}

static bool econet_ppe_tc_enabled(struct econet_ppe *ppe)
{
	struct econet_port *lan = ppe->eth->qdma[ECONET_PPE_LAN_QDMA].port;

	return lan && tc_can_offload(lan->netdev);
}

static bool econet_ppe_flow_same(const struct econet_ppe_flow *a,
				 const struct econet_ppe_flow *b)
{
	return a->iif == b->iif && a->proto == b->proto &&
	       a->pppoe_sid == b->pppoe_sid &&
	       !memcmp(&a->foe, &b->foe, sizeof(a->foe));
}

static int econet_ppe_flow_insert(struct econet_ppe *ppe,
				  struct econet_ppe_flow *flow, u32 gen)
{
	struct econet_ppe_flow *old;
	bool bound = false;

	if (!econet_ppe_live(ppe))
		return -ENETDOWN;

	if (gen != ppe->flush_gen)
		return -EAGAIN;

	old = econet_ppe_flow_find(ppe, flow->cookie);
	if (old && econet_ppe_flow_same(old, flow))
		return -EEXIST;

	if (old)
		bound |= econet_ppe_flow_remove(ppe, old);

	old = econet_ppe_tuple_find(ppe, &flow->foe);
	if (old)
		bound |= econet_ppe_flow_remove(ppe, old);

	if (bound)
		econet_ppe_cache_flush(ppe);

	hash_add(ppe->flows, &flow->cookie_node, flow->cookie);
	hash_add(ppe->tuples, &flow->tuple_node,
		 econet_ppe_tuple_hash(&flow->foe));

	return 0;
}

static unsigned int econet_ppe_dev_mtu(const struct net_device *netdev,
				       __be16 proto)
{
	unsigned int mtu = READ_ONCE(netdev->mtu);
	struct inet6_dev *idev;

	if (proto != htons(ETH_P_IPV6))
		return mtu;

	idev = __in6_dev_get(netdev);
	if (idev)
		mtu = min_t(unsigned int, mtu, READ_ONCE(idev->cnf.mtu6));

	return mtu;
}

static struct net_device *
econet_ppe_vlan_dev_get(const struct econet_ppe_l2 *l2)
{
	const struct pon_vlan_tag *tag = &l2->odev_key.tags[0];

	if (!l2->odev_key.num_tags)
		return NULL;

	return __vlan_find_dev_deep_rcu(l2->odev, htons(tag->tpid), tag->vid);
}

static unsigned int econet_ppe_flow_mtu(const struct econet_ppe_l2 *l2)
{
	struct net_device *netdev;
	unsigned int mtu;

	rcu_read_lock();
	netdev = econet_ppe_vlan_dev_get(l2) ?: l2->odev;
	mtu = econet_ppe_dev_mtu(netdev, l2->proto);
	rcu_read_unlock();

	if (l2->pppoe_sid)
		mtu -= PPPOE_SES_HLEN;

	return mtu;
}

static int econet_ppe_flow_replace(struct econet_ppe *ppe,
				   struct flow_cls_offload *cls)
{
	struct econet_ppe_egress egress = {};
	struct econet_ppe_l2 l2 = {};
	struct econet_ppe_flow *flow;
	struct econet_ppe_foe foe = {};
	u32 gen;
	int err;

	err = econet_ppe_rule_parse(cls, &foe, &l2);
	if (err)
		return err;

	gen = econet_ppe_flush_gen_get(ppe);
	if (!econet_ppe_tc_enabled(ppe))
		return -EOPNOTSUPP;

	err = econet_ppe_egress_get(ppe, &l2, &egress);
	if (err)
		return err;

	econet_ppe_foe_egress_set(&foe, &l2, &egress);

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow)
		return -ENOMEM;

	flow->foe = foe;
	flow->cookie = cls->cookie;
	flow->iif = l2.iif;
	flow->proto = l2.proto;
	flow->pppoe_sid = l2.pppoe_iif_sid;
	flow->pon_gem = egress.pon_gem;
	flow->rx_tpid = htons(egress.rx_tag.tpid);
	flow->rx_vid = egress.rx_tag.vid;
	flow->index = ECONET_PPE_FOE_INDEX_NONE;
	flow->mtu = econet_ppe_flow_mtu(&l2);

	spin_lock_bh(&ppe->lock);
	err = econet_ppe_flow_insert(ppe, flow, gen);
	spin_unlock_bh(&ppe->lock);
	if (!err)
		return 0;

	kfree(flow);

	return err == -EEXIST ? 0 : err;
}

void econet_ppe_flow_flush(struct econet_ppe *ppe, u16 gem)
{
	spin_lock_bh(&ppe->lock);
	ppe->flush_gen++;
	econet_ppe_flows_drop(ppe, gem);
	spin_unlock_bh(&ppe->lock);
}

static int econet_ppe_flow_destroy(struct econet_ppe *ppe,
				   unsigned long cookie)
{
	struct econet_ppe_flow *flow;

	spin_lock_bh(&ppe->lock);
	flow = econet_ppe_flow_find(ppe, cookie);
	if (flow && econet_ppe_flow_remove(ppe, flow))
		econet_ppe_cache_flush(ppe);
	spin_unlock_bh(&ppe->lock);

	return 0;
}

static unsigned long econet_ppe_flow_lastused(struct econet_ppe *ppe,
					      struct econet_ppe_flow *flow)
{
	u32 state = econet_ppe_flow_state(ppe, flow);
	u32 now, ib1, idle;

	if (state != ECONET_PPE_FOE_STATE_BIND &&
	    state != ECONET_PPE_FOE_STATE_FIN)
		return 0;

	ib1 = READ_ONCE(ppe->foe[flow->index].word[ECONET_PPE_FOE_IB1]);
	now = econet_rr(ppe->eth->regs, REG_FE_FOE_TS);

	idle = FIELD_GET(ECONET_PPE_FOE_IB1_TIMESTAMP_MASK,
			 now - FIELD_GET(ECONET_PPE_FOE_IB1_TIMESTAMP_MASK, ib1));

	return jiffies - idle * HZ;
}

static int econet_ppe_flow_stats(struct econet_ppe *ppe,
				 struct flow_cls_offload *cls)
{
	struct econet_ppe_flow *flow;
	unsigned long lastused = 0;
	int err = 0;

	spin_lock_bh(&ppe->lock);
	flow = econet_ppe_flow_find(ppe, cls->cookie);
	if (!flow)
		err = -ENOENT;
	else
		lastused = econet_ppe_flow_lastused(ppe, flow);
	spin_unlock_bh(&ppe->lock);

	if (lastused)
		flow_stats_update(&cls->stats, 0, 0, 0, lastused,
				  FLOW_ACTION_HW_STATS_DELAYED);

	return err;
}

int econet_ppe_flow_setup(enum tc_setup_type type, void *type_data,
			  void *cb_priv)
{
	struct flow_cls_offload *cls = type_data;
	struct econet_ppe *ppe = cb_priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		return econet_ppe_flow_replace(ppe, cls);
	case FLOW_CLS_DESTROY:
		return econet_ppe_flow_destroy(ppe, cls->cookie);
	case FLOW_CLS_STATS:
		return econet_ppe_flow_stats(ppe, cls);
	default:
		return -EOPNOTSUPP;
	}
}

static int econet_ppe_block_bind(struct econet_ppe *ppe,
				 struct flow_block_offload *f,
				 struct flow_block_cb *block_cb)
{
	if (block_cb) {
		flow_block_cb_incref(block_cb);
		return 0;
	}

	block_cb = flow_block_cb_alloc(econet_ppe_flow_setup, ppe, ppe, NULL);
	if (IS_ERR(block_cb))
		return PTR_ERR(block_cb);

	flow_block_cb_incref(block_cb);
	flow_block_cb_add(block_cb, f);
	list_add_tail(&block_cb->driver_list, &ppe->blocks);

	return 0;
}

static int econet_ppe_block_unbind(struct econet_ppe *ppe,
				   struct flow_block_offload *f,
				   struct flow_block_cb *block_cb)
{
	if (!block_cb)
		return -ENOENT;

	if (flow_block_cb_decref(block_cb))
		return 0;

	flow_block_cb_remove(block_cb, f);
	list_del(&block_cb->driver_list);
	econet_ppe_flow_flush(ppe, PON_GEM_ANY);

	return 0;
}

int econet_ppe_setup_tc(struct econet_ppe *ppe, struct flow_block_offload *f)
{
	struct flow_block_cb *block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &ppe->blocks;
	block_cb = flow_block_cb_lookup(f->block, econet_ppe_flow_setup, ppe);

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		return econet_ppe_block_bind(ppe, f, block_cb);
	case FLOW_BLOCK_UNBIND:
		return econet_ppe_block_unbind(ppe, f, block_cb);
	default:
		return -EOPNOTSUPP;
	}
}

static struct econet_ppe_flow *econet_ppe_entry_flow(struct econet_ppe *ppe,
						     u32 index)
{
	struct econet_ppe_flow *flow;
	struct econet_ppe_foe key;
	u32 state;

	if (!econet_ppe_entry_key_read(&ppe->foe[index], &key))
		return NULL;

	state = FIELD_GET(ECONET_PPE_FOE_IB1_STATE_MASK,
			  key.word[ECONET_PPE_FOE_IB1]);
	if (state != ECONET_PPE_FOE_STATE_UNBIND)
		return NULL;

	flow = econet_ppe_tuple_find(ppe, &key);

	return flow;
}

static void econet_ppe_entry_write(struct econet_ppe *ppe,
				   struct econet_ppe_flow *flow, u32 index)
{
	struct econet_ppe_foe *hwe = &ppe->foe[index];
	u32 now = econet_rr(ppe->eth->regs, REG_FE_FOE_TS);
	int i;

	for (i = ECONET_PPE_FOE_IB1 + 1; i < ECONET_PPE_FOE_WORDS; i++)
		WRITE_ONCE(hwe->word[i], flow->foe.word[i]);

	dma_wmb();
	WRITE_ONCE(hwe->word[ECONET_PPE_FOE_IB1],
		   flow->foe.word[ECONET_PPE_FOE_IB1] |
		   FIELD_PREP(ECONET_PPE_FOE_IB1_TIMESTAMP_MASK, now));
	econet_ppe_cache_flush(ppe);

	flow->index = index;
}

static __be16 econet_ppe_frame_proto(const struct sk_buff *skb)
{
	__be16 buf, *proto;

	if (skb->protocol != htons(ETH_P_XDSA))
		return skb->protocol;

	proto = skb_header_pointer(skb, ECONET_PPE_DSA_PROTO_OFFSET,
				   sizeof(buf), &buf);

	return proto ? *proto : 0;
}

static __be16 econet_ppe_ppp_proto(__be16 proto)
{
	return proto == htons(ETH_P_IPV6) ? htons(PPP_IPV6) : htons(PPP_IP);
}

static bool econet_ppe_pppoe_owns(const struct econet_ppe_flow *flow,
				  const struct sk_buff *skb)
{
	struct econet_ppe_pppoe_hdr buf;
	const struct econet_ppe_pppoe_hdr *hdr;

	if (skb->protocol != htons(ETH_P_PPP_SES))
		return false;

	hdr = skb_header_pointer(skb, 0, sizeof(buf), &buf);

	return hdr && hdr->pppoe.ver == 1 && hdr->pppoe.type == 1 &&
	       !hdr->pppoe.code && hdr->pppoe.sid == flow->pppoe_sid &&
	       hdr->proto == econet_ppe_ppp_proto(flow->proto);
}

static bool econet_ppe_vlan_owns(const struct econet_ppe_flow *flow,
				 const struct sk_buff *skb)
{
	const struct vlan_hdr *hdr;
	struct vlan_hdr buf;

	if (skb->protocol != flow->rx_tpid)
		return false;

	hdr = skb_header_pointer(skb, 0, sizeof(buf), &buf);

	return hdr && hdr->h_vlan_encapsulated_proto == flow->proto &&
	       (ntohs(hdr->h_vlan_TCI) & VLAN_VID_MASK) == flow->rx_vid;
}

static bool econet_ppe_flow_owns(const struct econet_ppe_flow *flow,
				 const struct sk_buff *skb)
{
	if (skb->dev->ifindex != flow->iif)
		return false;

	if (flow->pppoe_sid)
		return econet_ppe_pppoe_owns(flow, skb);

	if (flow->rx_tpid)
		return econet_ppe_vlan_owns(flow, skb);

	return econet_ppe_frame_proto(skb) == flow->proto;
}

static unsigned int econet_ppe_frame_l3_len(const struct sk_buff *skb)
{
	switch (skb->protocol) {
	case htons(ETH_P_XDSA):
		return skb->len - ECONET_PPE_DSA_DATA_OFFSET;
	case htons(ETH_P_PPP_SES):
		return skb->len - PPPOE_SES_HLEN;
	case htons(ETH_P_8021Q):
	case htons(ETH_P_8021AD):
		return skb->len - VLAN_HLEN;
	default:
		return skb->len;
	}
}

static void econet_ppe_flow_bind(struct econet_ppe *ppe,
				 const struct sk_buff *skb, u32 index)
{
	struct econet_ppe_flow *flow;

	flow = econet_ppe_entry_flow(ppe, index);
	if (!flow) {
		index ^= 1;
		flow = econet_ppe_entry_flow(ppe, index);
	}

	if (flow && econet_ppe_flow_owns(flow, skb) &&
	    econet_ppe_frame_l3_len(skb) <= flow->mtu)
		econet_ppe_entry_write(ppe, flow, index);
}

void econet_ppe_rx_check(struct econet_ppe *ppe, const struct sk_buff *skb,
			 u32 msg1)
{
	u32 reason = FIELD_GET(QDMA_RX_MSG1_CRSN_MASK, msg1);
	u32 index = FIELD_GET(QDMA_RX_MSG1_PPE_ENTRY_MASK, msg1);
	u16 now = jiffies;

	if (reason != ECONET_PPE_CRSN_HIT_UNBIND_RATE)
		return;

	if (index >= ppe->foe_entries)
		return;

	if ((u16)(now - ppe->check_time[index]) < ECONET_PPE_CHECK_INTERVAL)
		return;

	ppe->check_time[index] = now;

	spin_lock(&ppe->lock);
	if (econet_ppe_live(ppe))
		econet_ppe_flow_bind(ppe, skb, index);
	spin_unlock(&ppe->lock);
}

static int econet_ppe_regs_show(struct seq_file *s, void *unused)
{
	struct econet_ppe *ppe = s->private;
	const struct econet_ppe_reg_range *range;
	unsigned int i;
	u32 reg;

	for (i = 0; i < ARRAY_SIZE(econet_ppe_reg_ranges); i++) {
		range = &econet_ppe_reg_ranges[i];
		for (reg = range->first; reg <= range->last; reg += sizeof(u32))
			seq_printf(s, "%04x: %08x\n", reg,
				   econet_rr(ppe->eth->regs, reg));
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(econet_ppe_regs);

static void econet_ppe_ipv4_tuple_show(struct seq_file *s, const u32 *word)
{
	seq_printf(s, " %pI4h:%lu > %pI4h:%lu new %pI4h:%lu > %pI4h:%lu",
		   &word[ECONET_PPE_FOE_ORIG_SADDR],
		   FIELD_GET(ECONET_PPE_FOE_SPORT_MASK,
			     word[ECONET_PPE_FOE_ORIG_PORTS]),
		   &word[ECONET_PPE_FOE_ORIG_DADDR],
		   FIELD_GET(ECONET_PPE_FOE_DPORT_MASK,
			     word[ECONET_PPE_FOE_ORIG_PORTS]),
		   &word[ECONET_PPE_FOE_NEW_SADDR],
		   FIELD_GET(ECONET_PPE_FOE_SPORT_MASK,
			     word[ECONET_PPE_FOE_NEW_PORTS]),
		   &word[ECONET_PPE_FOE_NEW_DADDR],
		   FIELD_GET(ECONET_PPE_FOE_DPORT_MASK,
			     word[ECONET_PPE_FOE_NEW_PORTS]));
}

static void econet_ppe_ipv6_tuple_show(struct seq_file *s, const u32 *word)
{
	struct in6_addr src, dst;

	cpu_to_be32_array(src.s6_addr32, &word[ECONET_PPE_FOE_IPV6_SADDR],
			  ARRAY_SIZE(src.s6_addr32));
	cpu_to_be32_array(dst.s6_addr32, &word[ECONET_PPE_FOE_IPV6_DADDR],
			  ARRAY_SIZE(dst.s6_addr32));
	seq_printf(s, " [%pI6c]:%lu > [%pI6c]:%lu", &src,
		   FIELD_GET(ECONET_PPE_FOE_SPORT_MASK,
			     word[ECONET_PPE_FOE_IPV6_PORTS]),
		   &dst,
		   FIELD_GET(ECONET_PPE_FOE_DPORT_MASK,
			     word[ECONET_PPE_FOE_IPV6_PORTS]));
}

static void econet_ppe_tuple_show(struct seq_file *s,
				  const struct econet_ppe_foe *foe)
{
	const struct econet_ppe_foe_layout *layout = econet_ppe_foe_layout(foe);
	u32 ib1 = foe->word[ECONET_PPE_FOE_IB1];

	seq_printf(s, " %s", ib1 & ECONET_PPE_FOE_IB1_UDP_MASK ? "udp" : "tcp");
	if (layout == &econet_ppe_foe_ipv6_layout)
		econet_ppe_ipv6_tuple_show(s, foe->word);
	else
		econet_ppe_ipv4_tuple_show(s, foe->word);
}

static struct econet_ppe_foe *econet_ppe_entry_find(struct econet_ppe *ppe,
						    loff_t *pos)
{
	for (; *pos < ppe->foe_entries; (*pos)++) {
		if (memchr_inv(&ppe->foe[*pos], 0, sizeof(*ppe->foe)))
			return &ppe->foe[*pos];
	}

	return NULL;
}

static void *econet_ppe_entries_start(struct seq_file *s, loff_t *pos)
{
	return econet_ppe_entry_find(s->private, pos);
}

static void *econet_ppe_entries_next(struct seq_file *s, void *v, loff_t *pos)
{
	(*pos)++;

	return econet_ppe_entry_find(s->private, pos);
}

static void econet_ppe_entries_stop(struct seq_file *s, void *v)
{
}

static int econet_ppe_entries_show(struct seq_file *s, void *v)
{
	struct econet_ppe *ppe = s->private;
	const struct econet_ppe_foe_layout *layout;
	struct econet_ppe_foe *foe = v;
	struct econet_ppe_foe copy;
	unsigned int i;

	seq_printf(s, "%05tx:", foe - ppe->foe);
	for (i = 0; i < ECONET_PPE_FOE_WORDS; i++) {
		copy.word[i] = READ_ONCE(foe->word[i]);
		seq_printf(s, " %08x", copy.word[i]);
	}

	layout = econet_ppe_foe_layout(&copy);
	if (layout) {
		econet_ppe_tuple_show(s, &copy);
		seq_printf(s, " ib2 %08x data %08x l2 %08x",
			   copy.word[layout->ib2], copy.word[layout->data],
			   copy.word[layout->l2 + ECONET_PPE_L2_ETYPE]);
	}
	seq_putc(s, '\n');

	return 0;
}

static const struct seq_operations econet_ppe_entries_sops = {
	.start	= econet_ppe_entries_start,
	.next	= econet_ppe_entries_next,
	.stop	= econet_ppe_entries_stop,
	.show	= econet_ppe_entries_show,
};
DEFINE_SEQ_ATTRIBUTE(econet_ppe_entries);

static u64 econet_ppe_ring_reason_read(const struct econet_rx_ring *ring,
				       unsigned int reason)
{
	const struct econet_rx_reasons *reasons = &ring->reasons;
	unsigned int start;
	u64 count;

	do {
		start = u64_stats_fetch_begin(&reasons->syncp);
		count = u64_stats_read(&reasons->count[reason]);
	} while (u64_stats_fetch_retry(&reasons->syncp, start));

	return count;
}

static u64 econet_ppe_reason_read(const struct econet_qdma *qdma,
				  unsigned int reason)
{
	u64 count = 0;
	int i;

	for (i = 0; i < ECONET_NUM_RINGS; i++)
		count += econet_ppe_ring_reason_read(&qdma->rx[i], reason);

	return count;
}

static int econet_ppe_stats_show(struct seq_file *s, void *unused)
{
	struct econet_ppe *ppe = s->private;
	struct econet_eth *eth = ppe->eth;
	u32 glo = econet_rr(ppe->regs, REG_PPE_GLO_CFG);
	struct pon_conduit_stats stats;
	unsigned int reason;
	int i;

	seq_printf(s, "chip id: %04x\n", ppe->chip_id);
	seq_printf(s, "entries: %u\n", ppe->foe_entries);
	seq_printf(s, "table: %pad\n", &ppe->foe_dma);
	seq_printf(s, "engine: %s\n", str_on_off(glo & PPE_GLO_CFG_EN_MASK));

	econet_ppe_pon_stats_get(ppe, &stats);
	seq_printf(s, "pon rx: %llu packets %llu bytes\n", stats.rx_packets,
		   stats.rx_bytes);
	seq_printf(s, "pon tx: %llu packets %llu bytes %llu dropped\n",
		   stats.tx_packets, stats.tx_bytes, stats.tx_dropped);

	seq_puts(s, "reason");
	for (i = 0; i < ECONET_NUM_QDMA; i++)
		seq_printf(s, " %s", econet_ppe_port_names[i]);
	seq_putc(s, '\n');

	for (reason = 0; reason < ECONET_RX_NUM_REASONS; reason++) {
		seq_printf(s, "%02x", reason);
		for (i = 0; i < ECONET_NUM_QDMA; i++)
			seq_printf(s, " %llu",
				   econet_ppe_reason_read(&eth->qdma[i],
							  reason));
		seq_putc(s, '\n');
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(econet_ppe_stats);

static void econet_ppe_flow_show(struct seq_file *s, struct econet_ppe *ppe,
				 struct econet_ppe_flow *flow)
{
	const struct econet_ppe_foe_layout *layout;
	const u32 *word = flow->foe.word;
	const u32 *l2_word;
	u32 tci;

	layout = econet_ppe_foe_layout(&flow->foe);
	l2_word = &word[layout->l2];

	seq_printf(s, "%lx", flow->cookie);
	econet_ppe_tuple_show(s, &flow->foe);
	seq_printf(s, " port %lu gem %u channel %lu queue %lu",
		   FIELD_GET(ECONET_PPE_FOE_IB2_PSE_PORT_MASK,
			     word[layout->ib2]),
		   flow->pon_gem,
		   FIELD_GET(ECONET_PPE_FOE_DATA_CHANNEL_MASK,
			     word[layout->data]),
		   FIELD_GET(ECONET_PPE_FOE_IB2_QID_MASK,
			     word[layout->ib2]));

	if (word[ECONET_PPE_FOE_IB1] & ECONET_PPE_FOE_IB1_VLAN_TPID_MASK) {
		tci = FIELD_GET(ECONET_PPE_FOE_L2_VLAN1_MASK,
				l2_word[ECONET_PPE_L2_ETYPE]);
		seq_printf(s, " vlan %u pbit %u",
			   FIELD_GET(VLAN_VID_MASK, tci),
			   FIELD_GET(VLAN_PRIO_MASK, tci));
	}

	if (word[ECONET_PPE_FOE_IB1] & ECONET_PPE_FOE_IB1_PPPOE_MASK)
		seq_printf(s, " pppoe %lu",
			   FIELD_GET(ECONET_PPE_FOE_L2_PPPOE_ID_MASK,
				     l2_word[ECONET_PPE_L2_SMAC_LO]));
	if (flow->pppoe_sid)
		seq_printf(s, " from pppoe %u", be16_to_cpu(flow->pppoe_sid));

	if (econet_ppe_flow_state(ppe, flow) == ECONET_PPE_FOE_STATE_BIND)
		seq_printf(s, " entry %05x bound\n", flow->index);
	else
		seq_puts(s, " entry - pending\n");
}

static int econet_ppe_flows_show(struct seq_file *s, void *unused)
{
	struct econet_ppe *ppe = s->private;
	struct econet_ppe_flow *flow;
	int bkt;

	spin_lock_bh(&ppe->lock);
	hash_for_each(ppe->flows, bkt, flow, cookie_node)
		econet_ppe_flow_show(s, ppe, flow);
	spin_unlock_bh(&ppe->lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(econet_ppe_flows);

static int econet_ppe_enable_get(void *data, u64 *val)
{
	struct econet_ppe *ppe = data;

	*val = READ_ONCE(ppe->armed);

	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(econet_ppe_enable_fops, econet_ppe_enable_get,
			 NULL, "%llu\n");

void econet_ppe_debugfs_init(struct econet_ppe *ppe, struct dentry *root)
{
	struct dentry *dir = debugfs_create_dir("ppe", root);

	debugfs_create_file_unsafe("enable", 0400, dir, ppe,
				   &econet_ppe_enable_fops);
	debugfs_create_file("flows", 0400, dir, ppe, &econet_ppe_flows_fops);
	debugfs_create_file("regs", 0400, dir, ppe, &econet_ppe_regs_fops);
	debugfs_create_file("entries", 0400, dir, ppe,
			    &econet_ppe_entries_fops);
	debugfs_create_file("stats", 0400, dir, ppe, &econet_ppe_stats_fops);
}
