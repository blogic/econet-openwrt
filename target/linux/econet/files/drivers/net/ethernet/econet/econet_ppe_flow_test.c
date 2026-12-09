// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_ppe_init			t_flow_ppe_init
#define econet_ppe_deinit		t_flow_ppe_deinit
#define econet_ppe_arm			t_flow_ppe_arm
#define econet_ppe_disarm		t_flow_ppe_disarm
#define econet_ppe_mtu_update		t_flow_ppe_mtu_update
#define econet_ppe_setup_tc		t_flow_ppe_setup_tc
#define econet_ppe_flow_setup		t_flow_ppe_flow_setup
#define econet_ppe_flow_flush		t_flow_ppe_flow_flush
#define econet_ppe_rx_check		t_flow_ppe_rx_check
#define econet_ppe_pon_update		t_flow_ppe_pon_update
#define econet_ppe_pon_hold		t_flow_ppe_pon_hold
#define econet_ppe_pon_stats_get	t_flow_ppe_pon_stats_get
#define econet_ppe_debugfs_init		t_flow_ppe_debugfs_init
#define econet_pon_flow_egress		t_flow_pon_flow_egress
#define econet_pon_flow_ingress		t_flow_pon_flow_ingress

#include <kunit/test.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/module.h>
#include <net/dsa.h>

static u32 t_readl(const void __iomem *addr);
static void t_writel(u32 val, void __iomem *addr);
static struct dsa_port *t_dsa_port_from_netdev(struct net_device *netdev);
static struct net_device *t_dev_get_by_index(struct net *net, int ifindex);
static struct net_device *t_vlan_dev_get(const struct net_device *dev,
					 __be16 proto, u16 vid);

#undef readl
#undef writel
#define readl(addr)			t_readl(addr)
#define writel(val, addr)		t_writel(val, addr)
#define dsa_port_from_netdev(dev)	t_dsa_port_from_netdev(dev)
#define dev_get_by_index(net, ifindex)	t_dev_get_by_index(net, ifindex)
#undef __vlan_find_dev_deep_rcu
#define __vlan_find_dev_deep_rcu(dev, proto, vid)	\
	t_vlan_dev_get(dev, proto, vid)

#include "econet_ppe.c"

#define T_REGS_LEN		0x2000
#define T_ENTRIES		16
#define T_INDEX			4
#define T_GEM			261
#define T_CHANNEL		1
#define T_SADDR			0xc0a82a09
#define T_DADDR			0xc0a82afa
#define T_SPORT			45348
#define T_DPORT			5001
#define T_IB1_BIND		0x21400000
#define T_IB1_UNBIND		0x10000000
#define T_IB2_UPLOAD		0x0007f0d0
#define T_IB2_DOWNLOAD		0x000bf020
#define T_IB2_DSA_DOWNLOAD	0x000bf030
#define T_DATA_UPLOAD		0x00000100
#define T_ETYPE_UPLOAD		0x01050000
#define T_ETYPE_IPV4		0x08000000
#define T_VID			60
#define T_FLOW_VID		70
#define T_PBIT			5
#define T_IB1_8021Q		0x00110000
#define T_IB1_8021AD		0x00210000
#define T_ETYPE_TAGGED		0x0105a03c
#define T_IB1_PPPOE		0x00080000
#define T_SID			0x1234
#define T_IB1_BIND6		0x2b400000
#define T_IB1_UNBIND6		0x1a000000
#define T_ETYPE_IPV6		0x86dd0000
#define T_KEYS_NF		(ECONET_PPE_RULE_KEYS | \
				 BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) | \
				 BIT_ULL(FLOW_DISSECTOR_KEY_TCP))
#define T_KEYS_VLAN		(T_KEYS_NF | BIT_ULL(FLOW_DISSECTOR_KEY_VLAN))

enum t_dev_id {
	T_DEV_ETH0,
	T_DEV_PON0,
	T_DEV_GMAP,
	T_DEV_PON0_VLAN,
	T_DEV_LAN2,
	T_DEV_LAN4,
	T_DEV_OTHER_LAN,
	T_DEV_OTHER_CONDUIT,
	T_NUM_DEVS,
};

struct t_key {
	struct flow_dissector_key_meta meta;
	struct flow_dissector_key_control control;
	struct flow_dissector_key_basic basic;
	struct flow_dissector_key_ipv4_addrs ipv4;
	struct flow_dissector_key_ipv6_addrs ipv6;
	struct flow_dissector_key_ports ports;
	struct flow_dissector_key_vlan vlan;
};

static const struct flow_action_entry t_vlan_push = {
	.id = FLOW_ACTION_VLAN_PUSH,
	.vlan.proto = htons(ETH_P_8021Q),
	.vlan.vid = T_FLOW_VID,
};

static const struct flow_action_entry t_vlan_pop = {
	.id = FLOW_ACTION_VLAN_POP,
};

static const u32 t_ipv6_upload_tuple[ECONET_PPE_FOE_IPV6_TUPLE_WORDS] = {
	0x20010db8, 0x66000200, 0x00000000, 0x00000002,
	0x20010db8, 0x00660000, 0x00000000, 0x00000001,
	0xbbce1389,
};

static const u32 t_ipv6_reply_tuple[ECONET_PPE_FOE_IPV6_TUPLE_WORDS] = {
	0x20010db8, 0x00660000, 0x00000000, 0x00000001,
	0x20010db8, 0x66000200, 0x00000000, 0x00000002,
	0x1389bbce,
};

static struct {
	u32 regs[T_REGS_LEN / sizeof(u32)];
	struct econet_ppe_foe foe[T_ENTRIES];
	u16 check_time[T_ENTRIES];
	struct net_device *dev[T_NUM_DEVS];
	struct dsa_port cpu_port[2];
	struct dsa_port user_port[T_NUM_DEVS];
	struct flow_dissector dissector;
	struct t_key mask;
	struct t_key key;
	struct econet_port lan;
	struct econet_eth eth;
	struct econet_ppe ppe;
	struct device parent;
	struct pon_vlan_tag tags[PON_FLOW_TAGS_MAX];
	struct pon_vlan_tag rx_tag;
	struct pon_flow_key flow_key;
	enum t_dev_id rx_dev;
	int rx_err;
	u8 num_tags;
	u8 ip_proto;
	bool ipv6;
	bool reply;
} *t_ctx;

static u32 *t_reg(const void __iomem *addr)
{
	u32 reg = (__force const u8 *)addr - (const u8 *)t_ctx->regs;

	return &t_ctx->regs[reg / sizeof(u32)];
}

static u32 t_readl(const void __iomem *addr)
{
	return *t_reg(addr);
}

static void t_writel(u32 val, void __iomem *addr)
{
	if (addr == t_ctx->ppe.regs + REG_PPE_CACHE_CTL)
		val = 0;

	*t_reg(addr) = val;
}

static struct dsa_port *t_dsa_port_from_netdev(struct net_device *netdev)
{
	int i;

	for (i = 0; i < T_NUM_DEVS; i++)
		if (t_ctx->dev[i] == netdev && t_ctx->user_port[i].cpu_dp)
			return &t_ctx->user_port[i];

	return ERR_PTR(-ENODEV);
}

static struct net_device *t_dev_get_by_index(struct net *net, int ifindex)
{
	int i;

	for (i = 0; i < T_NUM_DEVS; i++) {
		if (t_ctx->dev[i]->ifindex != ifindex)
			continue;

		dev_hold(t_ctx->dev[i]);

		return t_ctx->dev[i];
	}

	return NULL;
}

static struct net_device *t_vlan_dev_get(const struct net_device *dev,
					 __be16 proto, u16 vid)
{
	if (dev != t_ctx->dev[T_DEV_PON0] || proto != htons(ETH_P_8021Q) ||
	    vid != T_FLOW_VID)
		return NULL;

	return t_ctx->dev[T_DEV_PON0_VLAN];
}

int econet_pon_flow_egress(struct econet_eth *eth, struct net_device *dev,
			   const struct pon_flow_key *key,
			   struct econet_ppe_egress *egress)
{
	if (dev != t_ctx->dev[T_DEV_PON0])
		return -EOPNOTSUPP;

	t_ctx->flow_key = *key;
	egress->pon_gem = T_GEM;
	egress->account = ECONET_PPE_ACCOUNT_PON_TX;
	egress->channel = T_CHANNEL;
	egress->num_tags = t_ctx->num_tags;
	memcpy(egress->tags, t_ctx->tags, sizeof(egress->tags));

	return 0;
}

int econet_pon_flow_ingress(struct econet_eth *eth, struct net *net,
			    int ifindex, const struct pon_flow_key *key,
			    struct econet_ppe_egress *egress)
{
	if (ifindex != t_ctx->dev[T_DEV_PON0]->ifindex)
		return -EOPNOTSUPP;

	t_ctx->flow_key = *key;
	if (t_ctx->rx_err)
		return t_ctx->rx_err;

	egress->pon_gem = PON_GEM_ANY;
	egress->rx_iif = t_ctx->dev[t_ctx->rx_dev]->ifindex;
	egress->account = ECONET_PPE_ACCOUNT_PON_RX;
	egress->rx_tag = t_ctx->rx_tag;

	return 0;
}

static void t_mangle_eth(struct flow_action_entry *act, u32 offset, u32 mask,
			 u32 val)
{
	act->id = FLOW_ACTION_MANGLE;
	act->mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_ETH;
	act->mangle.offset = offset;
	act->mangle.mask = mask;
	act->mangle.val = val;
}

static void t_actions_set(struct flow_action_entry *act,
			  struct net_device *odev)
{
	static const u8 dest[ETH_ALEN] = { 0x6c, 0xb3, 0x11, 0xb9, 0xfc, 0xdf };
	static const u8 src[ETH_ALEN] = { 0xf0, 0x10, 0xab, 0xa3, 0xbe, 0xb8 };
	u16 half;
	u32 val;

	memcpy(&val, dest, sizeof(val));
	t_mangle_eth(&act[0], ECONET_PPE_MANGLE_ETH_DEST, 0, val);
	memcpy(&half, &dest[4], sizeof(half));
	t_mangle_eth(&act[1], ECONET_PPE_MANGLE_ETH_MID,
		     ECONET_PPE_MANGLE_ETH_DEST_LO, half);
	memcpy(&half, src, sizeof(half));
	t_mangle_eth(&act[2], ECONET_PPE_MANGLE_ETH_MID,
		     ~ECONET_PPE_MANGLE_ETH_DEST_LO, (u32)half << 16);
	memcpy(&val, &src[2], sizeof(val));
	t_mangle_eth(&act[3], ECONET_PPE_MANGLE_ETH_SRC, 0, val);
	act[4].id = FLOW_ACTION_REDIRECT;
	act[4].dev = odev;
}

static const u32 *t_ipv6_tuple(void)
{
	return t_ctx->reply ? t_ipv6_reply_tuple : t_ipv6_upload_tuple;
}

static void t_ipv6_key_set(struct t_key *key)
{
	const u32 *tuple = t_ipv6_tuple();
	u32 ports = tuple[ECONET_PPE_FOE_IPV6_PORTS - ECONET_PPE_FOE_TUPLE];

	cpu_to_be32_array(key->ipv6.src.s6_addr32, tuple,
			  ARRAY_SIZE(key->ipv6.src.s6_addr32));
	cpu_to_be32_array(key->ipv6.dst.s6_addr32,
			  &tuple[ECONET_PPE_FOE_IPV6_DADDR - ECONET_PPE_FOE_TUPLE],
			  ARRAY_SIZE(key->ipv6.dst.s6_addr32));
	key->ports.src = cpu_to_be16(ports >> 16);
	key->ports.dst = cpu_to_be16(ports & 0xffff);
	key->control.addr_type = FLOW_DISSECTOR_KEY_IPV6_ADDRS;
	key->basic.n_proto = htons(ETH_P_IPV6);
}

static int t_flow_add_act(struct kunit *test, enum t_dev_id in,
			  enum t_dev_id out, u64 keys,
			  const struct flow_action_entry *extra)
{
	struct flow_cls_offload cls = { .command = FLOW_CLS_REPLACE };
	struct t_key *key = &t_ctx->key;
	struct flow_rule *rule;
	int err;

	rule = flow_rule_alloc(extra ? 6 : 5);
	KUNIT_ASSERT_NOT_NULL(test, rule);

	key->meta.ingress_ifindex = t_ctx->dev[in]->ifindex;
	key->control.addr_type = FLOW_DISSECTOR_KEY_IPV4_ADDRS;
	key->basic.n_proto = htons(ETH_P_IP);
	key->basic.ip_proto = t_ctx->ip_proto ?: IPPROTO_TCP;
	key->ipv4.src = cpu_to_be32(T_SADDR);
	key->ipv4.dst = cpu_to_be32(T_DADDR);
	key->ports.src = cpu_to_be16(T_SPORT);
	key->ports.dst = cpu_to_be16(T_DPORT);
	if (t_ctx->ipv6) {
		t_ipv6_key_set(key);
		keys &= ~BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS);
		keys |= BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS);
	}

	t_ctx->dissector.used_keys = keys;
	rule->match.dissector = &t_ctx->dissector;
	rule->match.mask = &t_ctx->mask;
	rule->match.key = key;
	t_actions_set(rule->action.entries, t_ctx->dev[out]);
	if (extra)
		rule->action.entries[5] = *extra;

	cls.rule = rule;
	cls.cookie = 1;
	err = econet_ppe_flow_replace(&t_ctx->ppe, &cls);
	kfree(rule);

	return err;
}

static int t_flow_add(struct kunit *test, enum t_dev_id in, enum t_dev_id out,
		      u64 keys)
{
	return t_flow_add_act(test, in, out, keys, NULL);
}

static u32 t_ib1_unbind(void)
{
	return t_ctx->ipv6 ? T_IB1_UNBIND6 : T_IB1_UNBIND;
}

static u32 t_ib1_bind(void)
{
	return t_ctx->ipv6 ? T_IB1_BIND6 : T_IB1_BIND;
}

static void t_entry_tuple_set(u32 *word)
{
	if (!t_ctx->ipv6) {
		word[ECONET_PPE_FOE_ORIG_SADDR] = T_SADDR;
		word[ECONET_PPE_FOE_ORIG_DADDR] = T_DADDR;
		word[ECONET_PPE_FOE_ORIG_PORTS] = T_SPORT << 16 | T_DPORT;
		return;
	}

	memcpy(&word[ECONET_PPE_FOE_TUPLE], t_ipv6_tuple(),
	       sizeof(t_ipv6_upload_tuple));
}

static void t_frame_check(struct kunit *test, enum t_dev_id dev,
			  __be16 protocol, const void *data, unsigned int len,
			  u32 reason)
{
	u32 *word = t_ctx->foe[T_INDEX].word;
	struct sk_buff *skb;

	word[ECONET_PPE_FOE_IB1] = t_ib1_unbind();
	t_entry_tuple_set(word);

	skb = alloc_skb(len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_data(skb, data, len);
	skb->dev = t_ctx->dev[dev];
	skb->protocol = protocol;

	econet_ppe_rx_check(&t_ctx->ppe, skb,
			    FIELD_PREP(QDMA_RX_MSG1_CRSN_MASK, reason) |
			    FIELD_PREP(QDMA_RX_MSG1_PPE_ENTRY_MASK, T_INDEX));
	kfree_skb(skb);
}

static void t_check_time_set(unsigned long time)
{
	t_ctx->ppe.check_time[T_INDEX] = time;
}

static void t_frame_rx(struct kunit *test, enum t_dev_id dev, __be16 protocol,
		       const void *data, unsigned int len)
{
	t_check_time_set(jiffies - ECONET_PPE_CHECK_INTERVAL);
	t_frame_check(test, dev, protocol, data, len,
		      ECONET_PPE_CRSN_HIT_UNBIND_RATE);
}

static void t_lan_frame_rx(struct kunit *test, u16 etype)
{
	const u8 data[] = { 0x00, 0x00, etype >> 8, etype & 0xff, 0x45, 0x00 };

	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_XDSA), data, sizeof(data));
}

static __be16 t_l3_proto(void)
{
	return t_ctx->ipv6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP);
}

static void t_pon_frame_rx(struct kunit *test)
{
	static const u8 data[] = { 0x45, 0x00 };

	t_frame_rx(test, T_DEV_PON0, t_l3_proto(), data, sizeof(data));
}

static void t_entry_expect(struct kunit *test, u32 ib1, u32 ib2, u32 data,
			   u32 etype)
{
	const struct econet_ppe_foe *foe = &t_ctx->foe[T_INDEX];
	const struct econet_ppe_foe_layout *layout;
	const u32 *l2_word;

	KUNIT_EXPECT_EQ(test, foe->word[ECONET_PPE_FOE_IB1], ib1);
	layout = econet_ppe_foe_layout(foe);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	l2_word = &foe->word[layout->l2];
	KUNIT_EXPECT_EQ(test, foe->word[layout->ib2], ib2);
	KUNIT_EXPECT_EQ(test, foe->word[layout->data], data);
	KUNIT_EXPECT_EQ(test, l2_word[ECONET_PPE_L2_ETYPE], etype);
	KUNIT_EXPECT_EQ(test, l2_word[ECONET_PPE_L2_DMAC_HI], 0x6cb311b9);
	KUNIT_EXPECT_EQ(test, l2_word[ECONET_PPE_L2_DMAC_LO], 0xfcdf0000);
	KUNIT_EXPECT_EQ(test, l2_word[ECONET_PPE_L2_SMAC_HI], 0xf010aba3);
	KUNIT_EXPECT_EQ(test, l2_word[ECONET_PPE_L2_SMAC_LO], 0xbeb80000);
}

static void t_unbound_expect(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1],
			t_ib1_unbind());
}

static void t_dsa_require(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_NET_DSA))
		kunit_skip(test, "needs CONFIG_NET_DSA");
}

static void ppe_flow_dsa_upload_test(struct kunit *test)
{
	t_dsa_require(test);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_LAN4, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_lan_frame_rx(test, ETH_P_IP);
	t_entry_expect(test, T_IB1_BIND, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);
}

static void ppe_flow_dsa_upload_foreign_test(struct kunit *test)
{
	static const u8 data[] = { 0x00, 0x00 };

	t_dsa_require(test);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_LAN4, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_lan_frame_rx(test, ETH_P_PPP_SES);
	t_unbound_expect(test);
	t_lan_frame_rx(test, ETH_P_8021Q);
	t_unbound_expect(test);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_XDSA), data, sizeof(data));
	t_unbound_expect(test);
	t_pon_frame_rx(test);
	t_unbound_expect(test);
}

static void t_dsa_download(struct kunit *test, enum t_dev_id out, u32 data,
			   u32 etype)
{
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, out, T_KEYS_NF), 0);
	t_pon_frame_rx(test);
	t_entry_expect(test, T_IB1_BIND | BIT(16), T_IB2_DSA_DOWNLOAD, data,
		       etype);
}

static void ppe_flow_dsa_download_test(struct kunit *test)
{
	t_dsa_require(test);

	t_dsa_download(test, T_DEV_LAN4, 0x00000400, 0x00100000);
	t_dsa_download(test, T_DEV_LAN2, 0x00000200, 0x00040000);
}

static void ppe_flow_dsa_other_test(struct kunit *test)
{
	t_dsa_require(test);

	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_OTHER_LAN, T_DEV_PON0,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_OTHER_LAN,
					 T_KEYS_NF), -EOPNOTSUPP);
}

static void ppe_flow_conduit_test(struct kunit *test)
{
	static const u8 data[] = { 0x45, 0x00 };

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IP), data, sizeof(data));
	t_entry_expect(test, T_IB1_BIND, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_NF), 0);
	t_pon_frame_rx(test);
	t_entry_expect(test, T_IB1_BIND, T_IB2_DOWNLOAD, 0, T_ETYPE_IPV4);
}

static void ppe_flow_tc_off_test(struct kunit *test)
{
	struct net_device *eth0 = t_ctx->dev[T_DEV_ETH0];

	eth0->features &= ~NETIF_F_HW_TC;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
	t_pon_frame_rx(test);
	t_unbound_expect(test);

	eth0->features |= NETIF_F_HW_TC;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_NF), 0);
	t_pon_frame_rx(test);
	t_entry_expect(test, T_IB1_BIND, T_IB2_DOWNLOAD, 0, T_ETYPE_IPV4);

	eth0->features &= ~NETIF_F_HW_TC;
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
	KUNIT_EXPECT_EQ(test, FIELD_GET(ECONET_PPE_FOE_IB1_STATE_MASK,
					t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1]),
			ECONET_PPE_FOE_STATE_INVALID);
}

static void ppe_flow_rx_trigger_test(struct kunit *test)
{
	static const u8 data[] = { 0x45, 0x00 };
	__be16 proto = htons(ETH_P_IP);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);

	t_check_time_set(jiffies - ECONET_PPE_CHECK_INTERVAL);
	t_frame_check(test, T_DEV_ETH0, proto, data, sizeof(data),
		      ECONET_PPE_CRSN_HIT_UNBIND);
	t_unbound_expect(test);

	t_check_time_set(jiffies);
	t_frame_check(test, T_DEV_ETH0, proto, data, sizeof(data),
		      ECONET_PPE_CRSN_HIT_UNBIND_RATE);
	t_unbound_expect(test);

	t_check_time_set(jiffies - ECONET_PPE_CHECK_INTERVAL);
	t_frame_check(test, T_DEV_ETH0, proto, data, sizeof(data),
		      ECONET_PPE_CRSN_HIT_UNBIND_RATE);
	t_entry_expect(test, T_IB1_BIND, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);
}

static void t_upload_bind(struct kunit *test)
{
	static const u8 data[] = { 0x45, 0x00 };

	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IP), data, sizeof(data));
	t_entry_expect(test, T_IB1_BIND, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);
}

static unsigned long t_lastused_get(struct kunit *test)
{
	struct flow_cls_offload cls = {
		.command = FLOW_CLS_STATS,
		.cookie = 1,
	};

	KUNIT_EXPECT_EQ(test, econet_ppe_flow_setup(TC_SETUP_CLSFLOWER, &cls,
						    &t_ctx->ppe), 0);

	return cls.stats.lastused;
}

static void ppe_flow_rebind_test(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_upload_bind(test);
	t_upload_bind(test);
}

static void ppe_flow_lastused_unbound_test(struct kunit *test)
{
	u32 *ib1 = &t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1];

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_upload_bind(test);
	KUNIT_EXPECT_NE(test, t_lastused_get(test), 0);

	*ib1 = T_IB1_UNBIND;
	KUNIT_EXPECT_EQ(test, t_lastused_get(test), 0);
	t_unbound_expect(test);

	t_upload_bind(test);
	KUNIT_EXPECT_NE(test, t_lastused_get(test), 0);
}

static void ppe_flow_remove_foreign_test(struct kunit *test)
{
	u32 *word = t_ctx->foe[T_INDEX].word;

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_upload_bind(test);

	word[ECONET_PPE_FOE_ORIG_SADDR] = T_SADDR + 1;
	KUNIT_EXPECT_EQ(test, t_lastused_get(test), 0);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);
	KUNIT_EXPECT_EQ(test, word[ECONET_PPE_FOE_IB1], T_IB1_BIND);

	word[ECONET_PPE_FOE_ORIG_SADDR] = T_SADDR;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_upload_bind(test);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);
	KUNIT_EXPECT_EQ(test, FIELD_GET(ECONET_PPE_FOE_IB1_STATE_MASK,
					word[ECONET_PPE_FOE_IB1]),
			ECONET_PPE_FOE_STATE_INVALID);
}

static void t_push_set(u16 tpid)
{
	t_ctx->num_tags = 1;
	t_ctx->tags[0] = (struct pon_vlan_tag){
		.tpid = tpid,
		.vid = T_VID,
		.pbit = T_PBIT,
	};
}

static void t_vlan_upload_expect(struct kunit *test, enum t_dev_id in,
				 u32 tag)
{
	static const u8 data[] = { 0x45, 0x00 };

	KUNIT_ASSERT_EQ(test, t_flow_add(test, in, T_DEV_PON0, T_KEYS_NF), 0);
	if (in == T_DEV_ETH0)
		t_frame_rx(test, T_DEV_ETH0, t_l3_proto(), data,
			   sizeof(data));
	else
		t_lan_frame_rx(test, ntohs(t_l3_proto()));
	t_entry_expect(test, t_ib1_bind() | tag, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_TAGGED);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);
}

static void ppe_flow_vlan_upload_test(struct kunit *test)
{
	t_push_set(ETH_P_8021Q);
	t_vlan_upload_expect(test, T_DEV_ETH0, T_IB1_8021Q);
	t_push_set(ETH_P_8021AD);
	t_vlan_upload_expect(test, T_DEV_ETH0, T_IB1_8021AD);
}

static void ppe_flow_dsa_vlan_upload_test(struct kunit *test)
{
	t_dsa_require(test);

	t_push_set(ETH_P_8021Q);
	t_vlan_upload_expect(test, T_DEV_LAN4, T_IB1_8021Q);
	t_push_set(ETH_P_8021AD);
	t_vlan_upload_expect(test, T_DEV_LAN2, T_IB1_8021AD);
}

static void ppe_flow_dsa_vlan_foreign_test(struct kunit *test)
{
	t_dsa_require(test);

	t_push_set(ETH_P_8021Q);
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_LAN4, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_lan_frame_rx(test, ETH_P_8021Q);
	t_unbound_expect(test);
	t_lan_frame_rx(test, ETH_P_8021AD);
	t_unbound_expect(test);
}

static void ppe_flow_dsa_vlan_download_test(struct kunit *test)
{
	t_dsa_require(test);

	t_ctx->rx_err = -EOPNOTSUPP;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_LAN4,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));

	t_ctx->rx_err = 0;
	t_dsa_download(test, T_DEV_LAN4, 0x00000400, 0x00100000);
}

static void t_dev_tagged_frame_rx(struct kunit *test, enum t_dev_id dev,
				  __be16 tpid, u16 vid, u16 etype,
				  unsigned int l3_len)
{
	unsigned int len = VLAN_HLEN + l3_len;
	u8 *data;

	data = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	data[0] = T_PBIT << 5 | vid >> 8;
	data[1] = vid & 0xff;
	data[2] = etype >> 8;
	data[3] = etype & 0xff;
	data[VLAN_HLEN] = etype == ETH_P_IPV6 ? 0x60 : 0x45;

	t_frame_rx(test, dev, tpid, data, len);
}

static void t_tagged_frame_rx(struct kunit *test, __be16 tpid, u16 vid,
			      u16 etype, unsigned int l3_len)
{
	t_dev_tagged_frame_rx(test, T_DEV_PON0, tpid, vid, etype, l3_len);
}

static u16 t_l3_etype(void)
{
	return t_ctx->ipv6 ? ETH_P_IPV6 : ETH_P_IP;
}

static u16 t_other_etype(void)
{
	return t_ctx->ipv6 ? ETH_P_IP : ETH_P_IPV6;
}

static u32 t_download_etype(void)
{
	return t_ctx->ipv6 ? T_ETYPE_IPV6 : T_ETYPE_IPV4;
}

static void t_rx_tag_set(void)
{
	t_ctx->rx_tag = (struct pon_vlan_tag){
		.tpid = ETH_P_8021Q,
		.vid = T_VID,
	};
}

static void t_rx_tag_download(struct kunit *test)
{
	__be16 tpid = htons(ETH_P_8021Q);

	t_rx_tag_set();
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_NF), 0);

	t_pon_frame_rx(test);
	t_unbound_expect(test);
	t_tagged_frame_rx(test, tpid, T_VID + 1, t_l3_etype(), ETH_DATA_LEN);
	t_unbound_expect(test);
	t_tagged_frame_rx(test, htons(ETH_P_8021AD), T_VID, t_l3_etype(),
			  ETH_DATA_LEN);
	t_unbound_expect(test);
	t_tagged_frame_rx(test, tpid, T_VID, t_other_etype(), ETH_DATA_LEN);
	t_unbound_expect(test);
	t_tagged_frame_rx(test, tpid, T_VID, t_l3_etype(), ETH_DATA_LEN + 1);
	t_unbound_expect(test);

	t_tagged_frame_rx(test, tpid, T_VID, t_l3_etype(), ETH_DATA_LEN);
	t_entry_expect(test, t_ib1_bind(), T_IB2_DOWNLOAD, 0,
		       t_download_etype());
}

static void t_dsa_rx_tag_download(struct kunit *test)
{
	t_dsa_require(test);

	t_rx_tag_set();
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_LAN4,
					 T_KEYS_NF), 0);
	t_tagged_frame_rx(test, htons(ETH_P_8021Q), T_VID, t_l3_etype(),
			  ETH_DATA_LEN);
	t_entry_expect(test, t_ib1_bind() | BIT(16), T_IB2_DSA_DOWNLOAD,
		       0x00000400, 0x00100000);
}

static void ppe_flow_rx_tag_download_test(struct kunit *test)
{
	t_rx_tag_download(test);
}

static void ppe_flow_dsa_rx_tag_download_test(struct kunit *test)
{
	t_dsa_rx_tag_download(test);
}

static void ppe_flow_vlan_refused_test(struct kunit *test)
{
	t_push_set(ETH_P_QINQ1);
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), -EOPNOTSUPP);

	t_push_set(ETH_P_8021Q);
	t_ctx->tags[1] = t_ctx->tags[0];
	t_ctx->num_tags = 2;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
}

static void t_flow_key_expect(struct kunit *test, bool pbit_valid)
{
	const struct pon_flow_key *key = &t_ctx->flow_key;

	KUNIT_ASSERT_EQ(test, key->num_tags, 1);
	KUNIT_EXPECT_EQ(test, key->tags[0].tpid, ETH_P_8021Q);
	KUNIT_EXPECT_EQ(test, key->tags[0].vid, T_FLOW_VID);
	KUNIT_EXPECT_EQ(test, key->pbit_valid, pbit_valid);
	KUNIT_EXPECT_EQ(test, key->pbit, 0);
}

static void t_vlan_key_set(void)
{
	t_ctx->key.vlan.vlan_id = T_FLOW_VID;
	t_ctx->key.vlan.vlan_tpid = htons(ETH_P_8021Q);
	t_ctx->mask.vlan.vlan_id = VLAN_VID_MASK;
	t_ctx->mask.vlan.vlan_tpid = htons(0xffff);
}

static void ppe_flow_vlan_push_test(struct kunit *test)
{
	static const u8 data[] = { 0x45, 0x00 };

	t_push_set(ETH_P_8021Q);
	KUNIT_ASSERT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &t_vlan_push), 0);
	t_flow_key_expect(test, true);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IP), data, sizeof(data));
	t_entry_expect(test, T_IB1_BIND | T_IB1_8021Q, T_IB2_UPLOAD,
		       T_DATA_UPLOAD, T_ETYPE_TAGGED);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	KUNIT_EXPECT_EQ(test, t_ctx->flow_key.num_tags, 0);
}

static void ppe_flow_vlan_pop_test(struct kunit *test)
{
	__be16 tpid = htons(ETH_P_8021Q);

	t_dsa_require(test);

	t_rx_tag_set();
	t_vlan_key_set();
	t_ctx->rx_dev = T_DEV_GMAP;
	KUNIT_ASSERT_EQ(test, t_flow_add_act(test, T_DEV_PON0, T_DEV_LAN4,
					     T_KEYS_VLAN, &t_vlan_pop), 0);
	t_flow_key_expect(test, false);

	t_dev_tagged_frame_rx(test, T_DEV_PON0, tpid, T_VID, ETH_P_IP,
			      ETH_DATA_LEN);
	t_unbound_expect(test);
	t_dev_tagged_frame_rx(test, T_DEV_GMAP, tpid, T_FLOW_VID, ETH_P_IP,
			      ETH_DATA_LEN);
	t_unbound_expect(test);
	t_dev_tagged_frame_rx(test, T_DEV_GMAP, tpid, T_VID, ETH_P_IP,
			      ETH_DATA_LEN);
	t_entry_expect(test, T_IB1_BIND | BIT(16), T_IB2_DSA_DOWNLOAD,
		       0x00000400, 0x00100000);
}

static void ppe_flow_vlan_action_test(struct kunit *test)
{
	t_push_set(ETH_P_8021Q);
	t_vlan_key_set();
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &t_vlan_pop),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_VLAN, &t_vlan_pop),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_PON0, T_DEV_ETH0,
					     T_KEYS_NF, &t_vlan_push),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_VLAN), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_PON0, T_DEV_ETH0,
					     T_KEYS_VLAN |
					     BIT_ULL(FLOW_DISSECTOR_KEY_CVLAN),
					     &t_vlan_pop), -EOPNOTSUPP);
	t_ctx->mask.vlan.vlan_priority = 7;
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_PON0, T_DEV_ETH0,
					     T_KEYS_VLAN, &t_vlan_pop),
			-EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
}

static void t_mtu_expect(struct kunit *test, unsigned int l3_len, u32 ib1)
{
	unsigned int len = ECONET_PPE_DSA_DATA_OFFSET + l3_len;
	u8 *data;

	data = kunit_kzalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	put_unaligned(t_l3_proto(),
		      (__be16 *)&data[ECONET_PPE_DSA_PROTO_OFFSET]);
	data[ECONET_PPE_DSA_DATA_OFFSET] = 0x45;

	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_XDSA), data, len);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1],
			ib1);
}

static void ppe_flow_mtu_test(struct kunit *test)
{
	struct flow_action_entry push = {
		.id = FLOW_ACTION_PPPOE_PUSH,
		.pppoe.sid = T_SID,
	};

	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_mtu_expect(test, ETH_DATA_LEN + 1, T_IB1_UNBIND);
	t_mtu_expect(test, ETH_DATA_LEN, T_IB1_BIND);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	KUNIT_ASSERT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &push), 0);
	t_mtu_expect(test, ETH_DATA_LEN - PPPOE_SES_HLEN + 1, T_IB1_UNBIND);
	t_mtu_expect(test, ETH_DATA_LEN - PPPOE_SES_HLEN,
		     T_IB1_BIND | T_IB1_PPPOE);
}

static void ppe_flow_vlan_mtu_test(struct kunit *test)
{
	t_ctx->dev[T_DEV_PON0_VLAN]->mtu = ETH_DATA_LEN - 100;
	KUNIT_ASSERT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &t_vlan_push), 0);
	t_mtu_expect(test, ETH_DATA_LEN - 99, T_IB1_UNBIND);
	t_mtu_expect(test, ETH_DATA_LEN - 100, T_IB1_BIND);
}

static void t_ipv6_tuple_expect(struct kunit *test)
{
	const u32 *word = t_ctx->foe[T_INDEX].word;
	const u32 *tuple = t_ipv6_tuple();
	int i;

	for (i = 0; i < ECONET_PPE_FOE_IPV6_TUPLE_WORDS; i++)
		KUNIT_EXPECT_EQ(test, word[ECONET_PPE_FOE_TUPLE + i], tuple[i]);
	KUNIT_EXPECT_EQ(test, word[10], 0);
	KUNIT_EXPECT_EQ(test, word[11], 0);
	KUNIT_EXPECT_EQ(test, word[12], 0);
}

static void ppe_flow_ipv6_upload_test(struct kunit *test)
{
	static const u8 data[] = { 0x60, 0x00 };

	t_ctx->ipv6 = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IP), data, sizeof(data));
	t_unbound_expect(test);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IPV6), data, sizeof(data));
	t_entry_expect(test, T_IB1_BIND6, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);
	t_ipv6_tuple_expect(test);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[13], T_DATA_UPLOAD);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[14], T_IB2_UPLOAD);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[15], T_ETYPE_UPLOAD);
}

static void ppe_flow_ipv6_type_test(struct kunit *test)
{
	static const u8 data[] = { 0x60, 0x00 };
	u32 *ib1 = &t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1];
	struct sk_buff *skb;

	t_ctx->ipv6 = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	skb = alloc_skb(sizeof(data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_data(skb, data, sizeof(data));
	skb->dev = t_ctx->dev[T_DEV_ETH0];
	skb->protocol = htons(ETH_P_IPV6);

	t_check_time_set(jiffies - ECONET_PPE_CHECK_INTERVAL);
	t_entry_tuple_set(t_ctx->foe[T_INDEX].word);
	*ib1 = T_IB1_UNBIND;
	econet_ppe_rx_check(&t_ctx->ppe, skb,
			    FIELD_PREP(QDMA_RX_MSG1_CRSN_MASK,
				       ECONET_PPE_CRSN_HIT_UNBIND_RATE) |
			    FIELD_PREP(QDMA_RX_MSG1_PPE_ENTRY_MASK, T_INDEX));
	kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, *ib1, T_IB1_UNBIND);
	t_frame_rx(test, T_DEV_ETH0, htons(ETH_P_IPV6), data, sizeof(data));
	KUNIT_EXPECT_EQ(test, *ib1, T_IB1_BIND6);
}

static void ppe_flow_ipv6_dsa_test(struct kunit *test)
{
	t_dsa_require(test);

	t_ctx->ipv6 = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_LAN4, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_lan_frame_rx(test, ETH_P_IP);
	t_unbound_expect(test);
	t_lan_frame_rx(test, ETH_P_IPV6);
	t_entry_expect(test, T_IB1_BIND6, T_IB2_UPLOAD, T_DATA_UPLOAD,
		       T_ETYPE_UPLOAD);
	t_ipv6_tuple_expect(test);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	t_ctx->reply = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_LAN4,
					 T_KEYS_NF), 0);
	t_pon_frame_rx(test);
	t_entry_expect(test, T_IB1_BIND6 | BIT(16), T_IB2_DSA_DOWNLOAD,
		       0x00000400, 0x00100000);
	t_ipv6_tuple_expect(test);
}

static void ppe_flow_ipv6_download_test(struct kunit *test)
{
	t_ctx->ipv6 = true;
	t_ctx->reply = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_PON0, T_DEV_ETH0,
					 T_KEYS_NF), 0);
	t_pon_frame_rx(test);
	t_entry_expect(test, T_IB1_BIND6, T_IB2_DOWNLOAD, 0, T_ETYPE_IPV6);
	t_ipv6_tuple_expect(test);
}

static void ppe_flow_ipv6_vlan_upload_test(struct kunit *test)
{
	t_ctx->ipv6 = true;
	t_push_set(ETH_P_8021Q);
	t_vlan_upload_expect(test, T_DEV_ETH0, T_IB1_8021Q);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[15], T_ETYPE_TAGGED);
}

static void ppe_flow_ipv6_dsa_vlan_upload_test(struct kunit *test)
{
	t_dsa_require(test);

	t_ctx->ipv6 = true;
	t_push_set(ETH_P_8021AD);
	t_vlan_upload_expect(test, T_DEV_LAN4, T_IB1_8021AD);
}

static void ppe_flow_ipv6_refused_test(struct kunit *test)
{
	struct flow_action_entry mangle = {
		.id = FLOW_ACTION_MANGLE,
		.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_IP6,
		.mangle.offset = offsetof(struct ipv6hdr, saddr),
	};

	t_ctx->ipv6 = true;
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &mangle), -EOPNOTSUPP);
	mangle.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_TCP;
	mangle.mangle.offset = 0;
	mangle.mangle.mask = 0xffff;
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &mangle), -EOPNOTSUPP);
	t_ctx->ip_proto = IPPROTO_GRE;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));

	t_ctx->ip_proto = 0;
	t_ctx->ipv6 = false;
	KUNIT_EXPECT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &mangle), 0);
}

static void ppe_flow_ipv6_mtu_test(struct kunit *test)
{
	struct flow_action_entry push = {
		.id = FLOW_ACTION_PPPOE_PUSH,
		.pppoe.sid = T_SID,
	};

	t_ctx->ipv6 = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, T_DEV_ETH0, T_DEV_PON0,
					 T_KEYS_NF), 0);
	t_mtu_expect(test, ETH_DATA_LEN + 1, T_IB1_UNBIND6);
	t_mtu_expect(test, ETH_DATA_LEN, T_IB1_BIND6);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	KUNIT_ASSERT_EQ(test, t_flow_add_act(test, T_DEV_ETH0, T_DEV_PON0,
					     T_KEYS_NF, &push), 0);
	t_mtu_expect(test, ETH_DATA_LEN - PPPOE_SES_HLEN + 1, T_IB1_UNBIND6);
	t_mtu_expect(test, ETH_DATA_LEN - PPPOE_SES_HLEN,
		     T_IB1_BIND6 | T_IB1_PPPOE);
}

static void ppe_flow_ipv6_rx_tag_download_test(struct kunit *test)
{
	t_ctx->ipv6 = true;
	t_ctx->reply = true;
	t_rx_tag_download(test);
	t_ipv6_tuple_expect(test);
}

static void ppe_flow_ipv6_dsa_rx_tag_download_test(struct kunit *test)
{
	t_ctx->ipv6 = true;
	t_ctx->reply = true;
	t_dsa_rx_tag_download(test);
	t_ipv6_tuple_expect(test);
}

static void t_offset_set(enum flow_dissector_key_id id, size_t offset)
{
	t_ctx->dissector.offset[id] = offset;
}

static void t_user_port_set(enum t_dev_id id, int index, int cpu)
{
	t_ctx->user_port[id].index = index;
	t_ctx->user_port[id].cpu_dp = &t_ctx->cpu_port[cpu];
}

static int econet_ppe_flow_test_init(struct kunit *test)
{
	int i;

	t_ctx = kunit_kzalloc(test, sizeof(*t_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx);

	for (i = 0; i < T_NUM_DEVS; i++) {
		t_ctx->dev[i] = alloc_etherdev(0);
		KUNIT_ASSERT_NOT_NULL(test, t_ctx->dev[i]);
		t_ctx->dev[i]->ifindex = i + 2;
	}

	t_ctx->cpu_port[0].conduit = t_ctx->dev[T_DEV_ETH0];
	t_ctx->cpu_port[1].conduit = t_ctx->dev[T_DEV_OTHER_CONDUIT];
	t_user_port_set(T_DEV_LAN2, 2, 0);
	t_user_port_set(T_DEV_LAN4, 4, 0);
	t_user_port_set(T_DEV_OTHER_LAN, 1, 1);

	t_offset_set(FLOW_DISSECTOR_KEY_META, offsetof(struct t_key, meta));
	t_offset_set(FLOW_DISSECTOR_KEY_CONTROL,
		     offsetof(struct t_key, control));
	t_offset_set(FLOW_DISSECTOR_KEY_BASIC, offsetof(struct t_key, basic));
	t_offset_set(FLOW_DISSECTOR_KEY_IPV4_ADDRS,
		     offsetof(struct t_key, ipv4));
	t_offset_set(FLOW_DISSECTOR_KEY_IPV6_ADDRS,
		     offsetof(struct t_key, ipv6));
	t_offset_set(FLOW_DISSECTOR_KEY_PORTS, offsetof(struct t_key, ports));
	t_offset_set(FLOW_DISSECTOR_KEY_VLAN, offsetof(struct t_key, vlan));
	t_ctx->rx_dev = T_DEV_PON0;

	t_ctx->dev[T_DEV_ETH0]->features |= NETIF_F_HW_TC;
	t_ctx->lan.netdev = t_ctx->dev[T_DEV_ETH0];
	t_ctx->eth.regs = (__force void __iomem *)t_ctx->regs;
	t_ctx->eth.qdma[ECONET_PPE_LAN_QDMA].port = &t_ctx->lan;
	t_ctx->eth.dev = &t_ctx->parent;
	t_ctx->ppe.eth = &t_ctx->eth;
	t_ctx->ppe.regs = t_ctx->eth.regs + ECONET_PPE_BASE;
	t_ctx->ppe.foe = t_ctx->foe;
	t_ctx->ppe.foe_entries = T_ENTRIES;
	t_ctx->ppe.check_time = t_ctx->check_time;
	t_ctx->ppe.armed = true;
	spin_lock_init(&t_ctx->ppe.lock);
	hash_init(t_ctx->ppe.flows);
	hash_init(t_ctx->ppe.tuples);

	return 0;
}

static void econet_ppe_flow_test_exit(struct kunit *test)
{
	int i;

	if (!t_ctx)
		return;

	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);
	KUNIT_EXPECT_FALSE(test, t_ctx->ppe.fault);
	for (i = 0; i < T_NUM_DEVS; i++)
		if (t_ctx->dev[i])
			free_netdev(t_ctx->dev[i]);
}

static struct kunit_case econet_ppe_flow_test_cases[] = {
	KUNIT_CASE(ppe_flow_dsa_upload_test),
	KUNIT_CASE(ppe_flow_dsa_upload_foreign_test),
	KUNIT_CASE(ppe_flow_dsa_download_test),
	KUNIT_CASE(ppe_flow_dsa_other_test),
	KUNIT_CASE(ppe_flow_conduit_test),
	KUNIT_CASE(ppe_flow_tc_off_test),
	KUNIT_CASE(ppe_flow_rx_trigger_test),
	KUNIT_CASE(ppe_flow_mtu_test),
	KUNIT_CASE(ppe_flow_vlan_mtu_test),
	KUNIT_CASE(ppe_flow_rebind_test),
	KUNIT_CASE(ppe_flow_lastused_unbound_test),
	KUNIT_CASE(ppe_flow_remove_foreign_test),
	KUNIT_CASE(ppe_flow_vlan_upload_test),
	KUNIT_CASE(ppe_flow_dsa_vlan_upload_test),
	KUNIT_CASE(ppe_flow_dsa_vlan_foreign_test),
	KUNIT_CASE(ppe_flow_dsa_vlan_download_test),
	KUNIT_CASE(ppe_flow_rx_tag_download_test),
	KUNIT_CASE(ppe_flow_dsa_rx_tag_download_test),
	KUNIT_CASE(ppe_flow_vlan_refused_test),
	KUNIT_CASE(ppe_flow_vlan_push_test),
	KUNIT_CASE(ppe_flow_vlan_pop_test),
	KUNIT_CASE(ppe_flow_vlan_action_test),
	KUNIT_CASE(ppe_flow_ipv6_upload_test),
	KUNIT_CASE(ppe_flow_ipv6_type_test),
	KUNIT_CASE(ppe_flow_ipv6_dsa_test),
	KUNIT_CASE(ppe_flow_ipv6_download_test),
	KUNIT_CASE(ppe_flow_ipv6_vlan_upload_test),
	KUNIT_CASE(ppe_flow_ipv6_dsa_vlan_upload_test),
	KUNIT_CASE(ppe_flow_ipv6_refused_test),
	KUNIT_CASE(ppe_flow_ipv6_mtu_test),
	KUNIT_CASE(ppe_flow_ipv6_rx_tag_download_test),
	KUNIT_CASE(ppe_flow_ipv6_dsa_rx_tag_download_test),
	{}
};

static struct kunit_suite econet_ppe_flow_test_suite = {
	.name = "econet_ppe_flow",
	.init = econet_ppe_flow_test_init,
	.exit = econet_ppe_flow_test_exit,
	.test_cases = econet_ppe_flow_test_cases,
};

kunit_test_suite(econet_ppe_flow_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 PPE flows");
MODULE_LICENSE("GPL");
