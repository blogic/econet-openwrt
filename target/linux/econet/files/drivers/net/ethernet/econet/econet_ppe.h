/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Register facts from patches 930-271 and 930-306 of
 * https://github.com/Sirherobrine23/openwrt
 */

#ifndef ECONET_PPE_H
#define ECONET_PPE_H

#include <linux/bits.h>
#include <linux/hashtable.h>
#include <linux/if_pppox.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <net/pon.h>

#define ECONET_PPE_FOE_SIZE		80
#define ECONET_PPE_FOE_WORDS		(ECONET_PPE_FOE_SIZE / sizeof(u32))
#define ECONET_PPE_FOE_INDEX_NONE	U32_MAX
#define ECONET_PPE_CFG_REGS		18
#define ECONET_PPE_FLOW_HASH_BITS	8

struct econet_ppe_pppoe_hdr {
	struct pppoe_hdr pppoe;
	__be16 proto;
};

enum econet_ppe_foe_word {
	ECONET_PPE_FOE_IB1,
	ECONET_PPE_FOE_ORIG_SADDR,
	ECONET_PPE_FOE_ORIG_DADDR,
	ECONET_PPE_FOE_ORIG_PORTS,
	ECONET_PPE_FOE_IPV4_IB2,
	ECONET_PPE_FOE_NEW_SADDR,
	ECONET_PPE_FOE_NEW_DADDR,
	ECONET_PPE_FOE_NEW_PORTS,
	ECONET_PPE_FOE_IPV4_DATA = 10,
	ECONET_PPE_FOE_IPV4_L2,
};

enum econet_ppe_foe_ipv6_word {
	ECONET_PPE_FOE_IPV6_SADDR = 1,
	ECONET_PPE_FOE_IPV6_DADDR = 5,
	ECONET_PPE_FOE_IPV6_PORTS = 9,
	ECONET_PPE_FOE_IPV6_DATA = 13,
	ECONET_PPE_FOE_IPV6_IB2,
	ECONET_PPE_FOE_IPV6_L2,
};

enum econet_ppe_l2_word {
	ECONET_PPE_L2_ETYPE,
	ECONET_PPE_L2_DMAC_HI,
	ECONET_PPE_L2_DMAC_LO,
	ECONET_PPE_L2_SMAC_HI,
	ECONET_PPE_L2_SMAC_LO,
};

#define ECONET_PPE_FOE_TUPLE		ECONET_PPE_FOE_ORIG_SADDR
#define ECONET_PPE_FOE_TUPLE_WORDS	\
	(ECONET_PPE_FOE_ORIG_PORTS - ECONET_PPE_FOE_TUPLE + 1)
#define ECONET_PPE_FOE_IPV6_TUPLE_WORDS	\
	(ECONET_PPE_FOE_IPV6_PORTS - ECONET_PPE_FOE_TUPLE + 1)

#define ECONET_PPE_FOE_IB1_UDP_MASK		BIT(30)
#define ECONET_PPE_FOE_IB1_STATE_MASK		GENMASK(29, 28)
#define ECONET_PPE_FOE_IB1_PACKET_TYPE_MASK	GENMASK(27, 25)
#define ECONET_PPE_FOE_IB1_TTL_MASK		BIT(24)
#define ECONET_PPE_FOE_IB1_CACHE_MASK		BIT(22)
#define ECONET_PPE_FOE_IB1_VLAN_TPID_MASK	GENMASK(21, 20)
#define ECONET_PPE_FOE_IB1_PPPOE_MASK		BIT(19)
#define ECONET_PPE_FOE_IB1_VLAN_LAYER_MASK	GENMASK(18, 16)
#define ECONET_PPE_FOE_IB1_TIMESTAMP_MASK	GENMASK(14, 0)

#define ECONET_PPE_FOE_SPORT_MASK		GENMASK(31, 16)
#define ECONET_PPE_FOE_DPORT_MASK		GENMASK(15, 0)

#define ECONET_PPE_FOE_IB2_PORT_AG_MASK		GENMASK(23, 18)
#define ECONET_PPE_FOE_IB2_PORT_MG_MASK		GENMASK(17, 12)
#define ECONET_PPE_FOE_IB2_PSE_PORT_MASK	GENMASK(7, 5)
#define ECONET_PPE_FOE_IB2_PSE_QOS_MASK		BIT(4)
#define ECONET_PPE_FOE_IB2_QID_MASK		GENMASK(3, 0)

#define ECONET_PPE_FOE_DATA_CHANNEL_MASK	GENMASK(15, 8)

#define ECONET_PPE_FOE_L2_ETYPE_MASK		GENMASK(31, 16)
#define ECONET_PPE_FOE_L2_VLAN1_MASK		GENMASK(15, 0)
#define ECONET_PPE_FOE_L2_MAC_LO_MASK		GENMASK(31, 16)
#define ECONET_PPE_FOE_L2_PPPOE_ID_MASK		GENMASK(15, 0)

#define ECONET_PPE_FOE_PORT_MG_NONE		0x3f

enum econet_ppe_foe_state {
	ECONET_PPE_FOE_STATE_INVALID,
	ECONET_PPE_FOE_STATE_UNBIND,
	ECONET_PPE_FOE_STATE_BIND,
	ECONET_PPE_FOE_STATE_FIN,
};

enum econet_ppe_foe_packet_type {
	ECONET_PPE_FOE_PACKET_IPV4_HNAPT = 0,
	ECONET_PPE_FOE_PACKET_IPV6_5T = 5,
};

enum econet_ppe_foe_vlan_tpid {
	ECONET_PPE_FOE_VLAN_TPID_8021Q = 1,
	ECONET_PPE_FOE_VLAN_TPID_8021AD = 2,
};

enum econet_ppe_account_id {
	ECONET_PPE_ACCOUNT_PON_TX = 1,
	ECONET_PPE_ACCOUNT_PON_RX = 2,
	ECONET_PPE_NUM_ACCOUNTS = 3,
	ECONET_PPE_ACCOUNT_NONE = 63,
};

struct dentry;
struct econet_eth;
struct flow_block_offload;
struct pon_conduit_stats;

struct econet_ppe_account {
	u64 packets;
	u64 bytes;
};

struct econet_ppe_foe {
	u32 word[ECONET_PPE_FOE_WORDS];
};

struct econet_ppe_egress {
	struct pon_vlan_tag tags[PON_FLOW_TAGS_MAX];
	struct pon_vlan_tag rx_tag;
	int rx_iif;
	u16 pon_gem;
	u16 etype;
	u16 vlan_tci;
	u8 vlan_tpid;
	u8 num_tags;
	u8 pse_port;
	u8 queue;
	u8 channel;
	u8 account;
	u8 vlan_layer;
	bool qos;
};

struct econet_ppe_tx_drops {
	u64 packets;
	u32 last;
};

struct econet_ppe_flow {
	struct hlist_node cookie_node;
	struct hlist_node tuple_node;
	struct econet_ppe_foe foe;
	unsigned long cookie;
	u32 index;
	unsigned int mtu;
	int iif;
	__be16 proto;
	__be16 pppoe_sid;
	__be16 rx_tpid;
	u16 rx_vid;
	u16 pon_gem;
};

struct econet_ppe {
	DECLARE_HASHTABLE(flows, ECONET_PPE_FLOW_HASH_BITS);
	DECLARE_HASHTABLE(tuples, ECONET_PPE_FLOW_HASH_BITS);
	struct econet_ppe_account accounts[ECONET_PPE_NUM_ACCOUNTS];
	struct econet_ppe_tx_drops tx_drops;
	u64 tx_sent;
	struct econet_ppe_foe *foe;
	u16 *check_time;
	struct econet_eth *eth;
	void __iomem *regs;
	struct list_head blocks;
	struct mutex arm_lock;
	struct work_struct fault_work;
	struct delayed_work account_work;
	spinlock_t account_lock;
	spinlock_t lock;
	dma_addr_t foe_dma;
	u32 cfg_saved[ECONET_PPE_CFG_REGS];
	u32 foe_entries;
	u32 flush_gen;
	u32 gdm1_fwd;
	u32 glo_cfg;
	u32 tb_base;
	u32 tb_cfg;
	u16 chip_id;
	bool armed;
	bool fault;
	bool pon_held;
};

int econet_ppe_init(struct econet_eth *eth);
void econet_ppe_deinit(struct econet_eth *eth);
void econet_ppe_arm(struct econet_ppe *ppe);
void econet_ppe_disarm(struct econet_ppe *ppe);
void econet_ppe_mtu_update(struct econet_ppe *ppe);
void econet_ppe_pon_update(struct econet_ppe *ppe);
void econet_ppe_pon_hold(struct econet_ppe *ppe, bool hold);
int econet_ppe_setup_tc(struct econet_ppe *ppe, struct flow_block_offload *f);
int econet_ppe_flow_setup(enum tc_setup_type type, void *type_data,
			  void *cb_priv);
void econet_ppe_flow_flush(struct econet_ppe *ppe, u16 gem);
void econet_ppe_rx_check(struct econet_ppe *ppe, const struct sk_buff *skb,
			 u32 msg1);
void econet_ppe_pon_stats_get(struct econet_ppe *ppe,
			      struct pon_conduit_stats *stats);
void econet_ppe_debugfs_init(struct econet_ppe *ppe, struct dentry *root);

#endif
