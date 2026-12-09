// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_ppe_init			t_pppoe_ppe_init
#define econet_ppe_deinit		t_pppoe_ppe_deinit
#define econet_ppe_arm			t_pppoe_ppe_arm
#define econet_ppe_disarm		t_pppoe_ppe_disarm
#define econet_ppe_mtu_update		t_pppoe_ppe_mtu_update
#define econet_ppe_setup_tc		t_pppoe_ppe_setup_tc
#define econet_ppe_flow_setup		t_pppoe_ppe_flow_setup
#define econet_ppe_flow_flush		t_pppoe_ppe_flow_flush
#define econet_ppe_rx_check		t_pppoe_ppe_rx_check
#define econet_ppe_pon_update		t_pppoe_ppe_pon_update
#define econet_ppe_pon_hold		t_pppoe_ppe_pon_hold
#define econet_ppe_pon_stats_get	t_pppoe_ppe_pon_stats_get
#define econet_ppe_debugfs_init		t_pppoe_ppe_debugfs_init
#define econet_pon_flow_egress		t_pppoe_pon_flow_egress
#define econet_pon_flow_ingress		t_pppoe_pon_flow_ingress

#include <kunit/test.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/module.h>
#include <net/dsa.h>

static u32 t_readl(const void __iomem *addr);
static void t_writel(u32 val, void __iomem *addr);
static struct dsa_port *t_dsa_port_from_netdev(struct net_device *netdev);
static struct net_device *t_dev_get_by_index(struct net *net, int ifindex);

#undef readl
#undef writel
#define readl(addr)			t_readl(addr)
#define writel(val, addr)		t_writel(val, addr)
#define dsa_port_from_netdev(dev)	t_dsa_port_from_netdev(dev)
#define dev_get_by_index(net, ifindex)	t_dev_get_by_index(net, ifindex)

#include "econet_ppe.c"

#define T_REGS_LEN		0x3000
#define T_ENTRIES		16
#define T_INDEX			4
#define T_GEM			261
#define T_SID			0x1234
#define T_OTHER_SID		0x1235
#define T_SADDR			0xc0a82a09
#define T_DADDR			0xc0a82afa
#define T_SPORT			45348
#define T_DPORT			5001
#define T_IB1_BIND		0x21400000
#define T_IB1_UNBIND		0x10000000
#define T_IB1_PPPOE		0x00080000
#define T_IB1_DSA		0x00010000
#define T_IB2_DSA_DOWNLOAD	0x0003f030
#define T_DATA_LAN4		0x00000400
#define T_ETYPE_UPLOAD		0x01050000
#define T_ETYPE_TAGGED		0x0105a03c
#define T_IB1_8021Q		0x00110000
#define T_VID			60
#define T_PBIT			5
#define T_ETYPE_IPV4		0x08000000
#define T_ETYPE_LAN4		0x00100000
#define T_SMAC_LO		0x02020000
#define T_IB1_BIND6		0x2b400000
#define T_IB1_UNBIND6		0x1a000000
#define T_ACTS_MAX		2
#define T_FRAME_LEN		8
#define T_KEYS			(ECONET_PPE_RULE_KEYS | \
				 BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) | \
				 BIT_ULL(FLOW_DISSECTOR_KEY_TCP))

enum t_dev_id {
	T_DEV_ETH0,
	T_DEV_PON0,
	T_DEV_LAN4,
	T_NUM_DEVS,
};

enum t_frame_byte {
	T_FRAME_VER_TYPE = 0,
	T_FRAME_CODE = 1,
	T_FRAME_SID_LO = 3,
	T_FRAME_PROTO_HI = 6,
	T_FRAME_PROTO_LO = 7,
};

struct t_key {
	struct flow_dissector_key_meta meta;
	struct flow_dissector_key_control control;
	struct flow_dissector_key_basic basic;
	struct flow_dissector_key_ipv4_addrs ipv4;
	struct flow_dissector_key_ipv6_addrs ipv6;
	struct flow_dissector_key_ports ports;
	struct flow_dissector_key_pppoe pppoe;
};

static const u32 t_ipv6_upload_tuple[ECONET_PPE_FOE_IPV6_TUPLE_WORDS] = {
	0x20010db8, 0x00670000, 0x00000000, 0x00000002,
	0x20010db8, 0x00660000, 0x00000000, 0x00000001,
	T_SPORT << 16 | T_DPORT,
};

static const u32 t_ipv6_session_tuple[ECONET_PPE_FOE_IPV6_TUPLE_WORDS] = {
	0x20010db8, 0x00660000, 0x00000000, 0x00000001,
	0x20010db8, 0x00640000, 0xf85a5967, 0xbe025f33,
	0x138aa638,
};

struct t_flow {
	enum t_dev_id in;
	enum t_dev_id out;
	u16 push[T_ACTS_MAX];
	int num_push;
	u16 iif_sid;
	bool vlan_first;
	bool vlan_last;
};

static struct {
	u32 regs[T_REGS_LEN / sizeof(u32)];
	struct econet_ppe_foe foe[T_ENTRIES];
	u16 check_time[T_ENTRIES];
	int num_tags;
	bool ipv6;
	const u32 *tuple6;
	struct net_device *dev[T_NUM_DEVS];
	struct dsa_port cpu_port;
	struct dsa_port user_port;
	struct flow_dissector dissector;
	struct t_key mask;
	struct t_key key;
	struct econet_port lan;
	struct econet_eth eth;
	struct econet_ppe ppe;
	struct device parent;
	struct pon_vlan_tag rx_tag;
} *t_ctx;

static const u8 t_session_frame[T_FRAME_LEN] = {
	0x11, 0x00, T_SID >> 8, T_SID & 0xff, 0x00, 0x1e, 0x00, 0x21
};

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
	if (netdev == t_ctx->dev[T_DEV_LAN4])
		return &t_ctx->user_port;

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

int econet_pon_flow_egress(struct econet_eth *eth, struct net_device *dev,
			   const struct pon_flow_key *key,
			   struct econet_ppe_egress *egress)
{
	if (dev != t_ctx->dev[T_DEV_PON0])
		return -EOPNOTSUPP;

	egress->pon_gem = T_GEM;
	egress->channel = 1;
	egress->num_tags = t_ctx->num_tags;
	egress->tags[0] = (struct pon_vlan_tag){
		.tpid = ETH_P_8021Q,
		.vid = T_VID,
		.pbit = T_PBIT,
	};

	return 0;
}

int econet_pon_flow_ingress(struct econet_eth *eth, struct net *net,
			    int ifindex, const struct pon_flow_key *key,
			    struct econet_ppe_egress *egress)
{
	if (ifindex != t_ctx->dev[T_DEV_PON0]->ifindex)
		return -EOPNOTSUPP;

	egress->pon_gem = PON_GEM_ANY;
	egress->rx_iif = ifindex;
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

static void t_vlan_push(struct flow_action_entry *act)
{
	act->id = FLOW_ACTION_VLAN_PUSH;
	act->vlan.proto = htons(ETH_P_8021Q);
	act->vlan.vid = T_VID;
}

static struct flow_rule *t_rule_alloc(const struct t_flow *flow)
{
	struct flow_action_entry *act;
	struct flow_rule *rule;
	int i;

	rule = flow_rule_alloc(5 + flow->num_push + flow->vlan_first +
			       flow->vlan_last);
	if (!rule)
		return NULL;

	act = rule->action.entries;
	t_mangle_eth(act++, ECONET_PPE_MANGLE_ETH_DEST, 0, 0x02020202);
	t_mangle_eth(act++, ECONET_PPE_MANGLE_ETH_MID,
		     ECONET_PPE_MANGLE_ETH_DEST_LO, 0x0202);
	t_mangle_eth(act++, ECONET_PPE_MANGLE_ETH_MID,
		     ~ECONET_PPE_MANGLE_ETH_DEST_LO, 0x02020000);
	t_mangle_eth(act++, ECONET_PPE_MANGLE_ETH_SRC, 0, 0x02020202);
	if (flow->vlan_first)
		t_vlan_push(act++);
	for (i = 0; i < flow->num_push; i++, act++) {
		act->id = FLOW_ACTION_PPPOE_PUSH;
		act->pppoe.sid = flow->push[i];
	}
	if (flow->vlan_last)
		t_vlan_push(act++);
	act->id = FLOW_ACTION_REDIRECT;
	act->dev = t_ctx->dev[flow->out];

	return rule;
}

static const u32 *t_ipv6_tuple(void)
{
	return t_ctx->tuple6 ?: t_ipv6_upload_tuple;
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

static int t_flow_add(struct kunit *test, const struct t_flow *flow)
{
	struct flow_cls_offload cls = { .command = FLOW_CLS_REPLACE };
	struct t_key *key = &t_ctx->key;
	struct flow_rule *rule;
	int err;

	rule = t_rule_alloc(flow);
	KUNIT_ASSERT_NOT_NULL(test, rule);

	key->meta.ingress_ifindex = t_ctx->dev[flow->in]->ifindex;
	key->control.addr_type = FLOW_DISSECTOR_KEY_IPV4_ADDRS;
	key->basic.n_proto = htons(ETH_P_IP);
	key->basic.ip_proto = IPPROTO_TCP;
	key->ipv4.src = cpu_to_be32(T_SADDR);
	key->ipv4.dst = cpu_to_be32(T_DADDR);
	key->ports.src = cpu_to_be16(T_SPORT);
	key->ports.dst = cpu_to_be16(T_DPORT);
	key->pppoe.session_id = cpu_to_be16(flow->iif_sid);

	t_ctx->dissector.used_keys = T_KEYS;
	if (t_ctx->ipv6) {
		t_ipv6_key_set(key);
		t_ctx->dissector.used_keys ^=
			BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
			BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS);
	}
	if (flow->iif_sid)
		t_ctx->dissector.used_keys |=
			BIT_ULL(FLOW_DISSECTOR_KEY_PPPOE);
	rule->match.dissector = &t_ctx->dissector;
	rule->match.mask = &t_ctx->mask;
	rule->match.key = key;

	cls.rule = rule;
	cls.cookie = 1;
	err = econet_ppe_flow_replace(&t_ctx->ppe, &cls);
	kfree(rule);

	return err;
}

static void t_frame_rx(struct kunit *test, enum t_dev_id dev, u16 protocol,
		       const u8 *data, unsigned int len)
{
	u32 *word = t_ctx->foe[T_INDEX].word;
	struct sk_buff *skb;

	word[ECONET_PPE_FOE_IB1] = T_IB1_UNBIND;
	word[ECONET_PPE_FOE_ORIG_SADDR] = T_SADDR;
	word[ECONET_PPE_FOE_ORIG_DADDR] = T_DADDR;
	word[ECONET_PPE_FOE_ORIG_PORTS] = T_SPORT << 16 | T_DPORT;
	if (t_ctx->ipv6) {
		word[ECONET_PPE_FOE_IB1] = T_IB1_UNBIND6;
		memcpy(&word[ECONET_PPE_FOE_TUPLE], t_ipv6_tuple(),
		       sizeof(t_ipv6_upload_tuple));
	}

	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_data(skb, data, len);
	skb->dev = t_ctx->dev[dev];
	skb->protocol = htons(protocol);

	t_ctx->ppe.check_time[T_INDEX] = jiffies - ECONET_PPE_CHECK_INTERVAL;
	econet_ppe_rx_check(&t_ctx->ppe, skb,
			    FIELD_PREP(QDMA_RX_MSG1_CRSN_MASK,
				       ECONET_PPE_CRSN_HIT_UNBIND_RATE) |
			    FIELD_PREP(QDMA_RX_MSG1_PPE_ENTRY_MASK, T_INDEX));
	kfree_skb(skb);
}

static void t_session_rx(struct kunit *test, u16 sid)
{
	u8 data[T_FRAME_LEN];

	memcpy(data, t_session_frame, sizeof(data));
	data[T_FRAME_SID_LO] = sid & 0xff;
	if (t_ctx->ipv6)
		data[T_FRAME_PROTO_LO] = PPP_IPV6 & 0xff;
	t_frame_rx(test, T_DEV_PON0, ETH_P_PPP_SES, data, sizeof(data));
}

static void t_unbound_expect(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1],
			T_IB1_UNBIND);
}

static void t_entry_expect(struct kunit *test, u32 ib1, u32 etype,
			   u32 smac_lo)
{
	const struct econet_ppe_foe *foe = &t_ctx->foe[T_INDEX];
	const struct econet_ppe_foe_layout *layout;

	KUNIT_EXPECT_EQ(test, foe->word[ECONET_PPE_FOE_IB1], ib1);
	layout = econet_ppe_foe_layout(foe);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	KUNIT_EXPECT_EQ(test, foe->word[layout->l2 + ECONET_PPE_L2_ETYPE],
			etype);
	KUNIT_EXPECT_EQ(test, foe->word[layout->l2 + ECONET_PPE_L2_SMAC_LO],
			smac_lo);
}

static void t_egress_expect(struct kunit *test, u32 ib2, u32 data)
{
	const struct econet_ppe_foe *foe = &t_ctx->foe[T_INDEX];
	const struct econet_ppe_foe_layout *layout = econet_ppe_foe_layout(foe);

	KUNIT_ASSERT_NOT_NULL(test, layout);
	KUNIT_EXPECT_EQ(test, foe->word[layout->ib2], ib2);
	KUNIT_EXPECT_EQ(test, foe->word[layout->data], data);
}

static void t_refused_expect(struct kunit *test, const struct t_flow *flow)
{
	KUNIT_EXPECT_EQ(test, t_flow_add(test, flow), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
}

static void ppe_pppoe_upload_test(struct kunit *test)
{
	static const u8 ip[] = { 0x45, 0x00 };
	struct t_flow flow = {
		.in = T_DEV_ETH0,
		.out = T_DEV_PON0,
		.push = { T_SID },
		.num_push = 1,
	};

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IP, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND | T_IB1_PPPOE, T_ETYPE_UPLOAD,
		       T_SMAC_LO | T_SID);

	flow.num_push = 0;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IP, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND, T_ETYPE_UPLOAD, T_SMAC_LO);
}

static void ppe_pppoe_vlan_upload_test(struct kunit *test)
{
	static const u8 ip[] = { 0x45, 0x00 };
	struct t_flow flow = {
		.in = T_DEV_ETH0,
		.out = T_DEV_PON0,
		.push = { T_SID },
		.num_push = 1,
	};

	t_ctx->num_tags = 1;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IP, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND | T_IB1_8021Q | T_IB1_PPPOE,
		       T_ETYPE_TAGGED, T_SMAC_LO | T_SID);
}

static void ppe_pppoe_refused_test(struct kunit *test)
{
	static const struct t_flow flows[] = {
		{ .in = T_DEV_ETH0, .out = T_DEV_PON0, .push = { 0 },
		  .num_push = 1 },
		{ .in = T_DEV_ETH0, .out = T_DEV_PON0,
		  .push = { T_SID, T_OTHER_SID }, .num_push = 2 },
		{ .in = T_DEV_PON0, .out = T_DEV_ETH0, .push = { T_SID },
		  .num_push = 1 },
		{ .in = T_DEV_ETH0, .out = T_DEV_PON0, .iif_sid = T_SID },
		{ .in = T_DEV_PON0, .out = T_DEV_LAN4, .push = { T_SID },
		  .num_push = 1 },
		{ .in = T_DEV_LAN4, .out = T_DEV_PON0, .iif_sid = T_SID },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(flows); i++)
		t_refused_expect(test, &flows[i]);
}

static void ppe_pppoe_download_test(struct kunit *test)
{
	static const struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
		.iif_sid = T_SID,
	};

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_session_rx(test, T_SID);
	t_entry_expect(test, T_IB1_BIND, T_ETYPE_IPV4, T_SMAC_LO);
}

static void ppe_pppoe_vlan_push_test(struct kunit *test)
{
	static const u8 ip[] = { 0x45, 0x00 };
	struct t_flow flow = {
		.in = T_DEV_ETH0,
		.out = T_DEV_PON0,
		.push = { T_SID },
		.num_push = 1,
		.vlan_last = true,
	};

	t_ctx->num_tags = 1;
	t_refused_expect(test, &flow);

	flow.vlan_first = true;
	flow.num_push = 0;
	t_refused_expect(test, &flow);

	flow.num_push = 1;
	flow.vlan_last = false;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IP, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND | T_IB1_PPPOE | T_IB1_8021Q,
		       T_ETYPE_TAGGED, T_SMAC_LO | T_SID);
}

static void ppe_pppoe_rx_tag_download_test(struct kunit *test)
{
	static const struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
		.iif_sid = T_SID,
	};

	t_ctx->rx_tag.tpid = ETH_P_8021Q;
	t_ctx->rx_tag.vid = T_VID;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, &flow), -EOPNOTSUPP);
	t_ctx->ipv6 = true;
	KUNIT_EXPECT_EQ(test, t_flow_add(test, &flow), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, hash_empty(t_ctx->ppe.flows));
}

static void ppe_pppoe_foreign_frame_test(struct kunit *test)
{
	static const struct {
		enum t_frame_byte byte;
		u8 val;
	} changes[] = {
		{ T_FRAME_VER_TYPE, 0x12 },
		{ T_FRAME_VER_TYPE, 0x21 },
		{ T_FRAME_CODE, 0xa7 },
		{ T_FRAME_SID_LO, T_OTHER_SID & 0xff },
		{ T_FRAME_PROTO_HI, 0xc0 },
		{ T_FRAME_PROTO_LO, 0x57 },
	};
	static const struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
		.iif_sid = T_SID,
	};
	u8 data[T_FRAME_LEN];
	int i;

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	for (i = 0; i < ARRAY_SIZE(changes); i++) {
		memcpy(data, t_session_frame, sizeof(data));
		data[changes[i].byte] = changes[i].val;
		t_frame_rx(test, T_DEV_PON0, ETH_P_PPP_SES, data, sizeof(data));
		t_unbound_expect(test);
	}

	memcpy(data, t_session_frame, sizeof(data));
	t_frame_rx(test, T_DEV_PON0, ETH_P_PPP_SES, data, sizeof(data) - 1);
	t_unbound_expect(test);
	t_frame_rx(test, T_DEV_PON0, ETH_P_PPP_DISC, data, sizeof(data));
	t_unbound_expect(test);
	t_frame_rx(test, T_DEV_PON0, ETH_P_IP, data, sizeof(data));
	t_unbound_expect(test);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_PPP_SES, data, sizeof(data));
	t_unbound_expect(test);
}

static void ppe_pppoe_plain_flow_test(struct kunit *test)
{
	static const struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
	};

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_session_rx(test, T_SID);
	t_unbound_expect(test);
}

static void ppe_pppoe_session_change_test(struct kunit *test)
{
	struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
		.iif_sid = T_SID,
	};

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	flow.iif_sid = T_OTHER_SID;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_session_rx(test, T_SID);
	t_unbound_expect(test);
	t_session_rx(test, T_OTHER_SID);
	t_entry_expect(test, T_IB1_BIND, T_ETYPE_IPV4, T_SMAC_LO);
}

static void t_dsa_require(struct kunit *test)
{
	if (!IS_ENABLED(CONFIG_NET_DSA))
		kunit_skip(test, "needs CONFIG_NET_DSA");
}

static void ppe_pppoe_dsa_upload_test(struct kunit *test)
{
	static const u8 tagged_ip[] = { 0x00, 0x00, 0x08, 0x00, 0x45, 0x00 };
	static const struct t_flow flow = {
		.in = T_DEV_LAN4,
		.out = T_DEV_PON0,
		.push = { T_SID },
		.num_push = 1,
	};

	t_dsa_require(test);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_XDSA, tagged_ip, sizeof(tagged_ip));
	t_entry_expect(test, T_IB1_BIND | T_IB1_PPPOE, T_ETYPE_UPLOAD,
		       T_SMAC_LO | T_SID);
}

static void ppe_pppoe_dsa_download_test(struct kunit *test)
{
	static const struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_LAN4,
		.iif_sid = T_SID,
	};

	t_dsa_require(test);

	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_session_rx(test, T_OTHER_SID);
	t_unbound_expect(test);
	t_session_rx(test, T_SID);
	t_entry_expect(test, T_IB1_BIND | T_IB1_DSA, T_ETYPE_LAN4, T_SMAC_LO);
	t_egress_expect(test, T_IB2_DSA_DOWNLOAD, T_DATA_LAN4);
}

static void ppe_pppoe_ipv6_upload_test(struct kunit *test)
{
	static const u8 ip[] = { 0x60, 0x00 };
	static const struct t_flow flow = {
		.in = T_DEV_ETH0,
		.out = T_DEV_PON0,
		.push = { T_SID },
		.num_push = 1,
	};

	t_ctx->ipv6 = true;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IPV6, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND6 | T_IB1_PPPOE, T_ETYPE_UPLOAD,
		       T_SMAC_LO | T_SID);
	t_egress_expect(test, 0x0003f0d0, 0x00000100);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	t_ctx->num_tags = 1;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_ETH0, ETH_P_IPV6, ip, sizeof(ip));
	t_entry_expect(test, T_IB1_BIND6 | T_IB1_8021Q | T_IB1_PPPOE,
		       T_ETYPE_TAGGED, T_SMAC_LO | T_SID);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[15], T_ETYPE_TAGGED);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[19], T_SMAC_LO | T_SID);
}

static void t_ipv6_tuple_expect(struct kunit *test)
{
	const u32 *word = &t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_TUPLE];
	const u32 *tuple = t_ipv6_tuple();
	int i;

	for (i = 0; i < ECONET_PPE_FOE_IPV6_TUPLE_WORDS; i++)
		KUNIT_EXPECT_EQ(test, word[i], tuple[i]);
}

static void ppe_pppoe_ipv6_download_test(struct kunit *test)
{
	struct t_flow flow = {
		.in = T_DEV_PON0,
		.out = T_DEV_ETH0,
		.iif_sid = T_SID,
	};

	t_ctx->ipv6 = true;
	t_ctx->tuple6 = t_ipv6_session_tuple;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_frame_rx(test, T_DEV_PON0, ETH_P_PPP_SES, t_session_frame,
		   sizeof(t_session_frame));
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1],
			T_IB1_UNBIND6);
	t_session_rx(test, T_SID);
	t_entry_expect(test, T_IB1_BIND6, 0x86dd0000, T_SMAC_LO);
	t_ipv6_tuple_expect(test);
	econet_ppe_flow_flush(&t_ctx->ppe, PON_GEM_ANY);

	if (!IS_ENABLED(CONFIG_NET_DSA))
		return;

	flow.out = T_DEV_LAN4;
	KUNIT_ASSERT_EQ(test, t_flow_add(test, &flow), 0);
	t_session_rx(test, T_OTHER_SID);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[ECONET_PPE_FOE_IB1],
			T_IB1_UNBIND6);
	t_session_rx(test, T_SID);
	t_entry_expect(test, T_IB1_BIND6 | T_IB1_DSA, T_ETYPE_LAN4, T_SMAC_LO);
	t_ipv6_tuple_expect(test);
	t_egress_expect(test, T_IB2_DSA_DOWNLOAD, T_DATA_LAN4);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[13], T_DATA_LAN4);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[14],
			T_IB2_DSA_DOWNLOAD);
	KUNIT_EXPECT_EQ(test, t_ctx->foe[T_INDEX].word[15], T_ETYPE_LAN4);
}

static void t_offset_set(enum flow_dissector_key_id id, size_t offset)
{
	t_ctx->dissector.offset[id] = offset;
}

static int econet_ppe_pppoe_test_init(struct kunit *test)
{
	int i;

	t_ctx = kunit_kzalloc(test, sizeof(*t_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_ctx);

	for (i = 0; i < T_NUM_DEVS; i++) {
		t_ctx->dev[i] = alloc_etherdev(0);
		KUNIT_ASSERT_NOT_NULL(test, t_ctx->dev[i]);
		t_ctx->dev[i]->ifindex = i + 2;
	}

	t_offset_set(FLOW_DISSECTOR_KEY_META, offsetof(struct t_key, meta));
	t_offset_set(FLOW_DISSECTOR_KEY_CONTROL,
		     offsetof(struct t_key, control));
	t_offset_set(FLOW_DISSECTOR_KEY_BASIC, offsetof(struct t_key, basic));
	t_offset_set(FLOW_DISSECTOR_KEY_IPV4_ADDRS,
		     offsetof(struct t_key, ipv4));
	t_offset_set(FLOW_DISSECTOR_KEY_IPV6_ADDRS,
		     offsetof(struct t_key, ipv6));
	t_offset_set(FLOW_DISSECTOR_KEY_PORTS, offsetof(struct t_key, ports));
	t_offset_set(FLOW_DISSECTOR_KEY_PPPOE, offsetof(struct t_key, pppoe));

	t_ctx->cpu_port.conduit = t_ctx->dev[T_DEV_ETH0];
	t_ctx->user_port.cpu_dp = &t_ctx->cpu_port;
	t_ctx->user_port.index = 4;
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

static void econet_ppe_pppoe_test_exit(struct kunit *test)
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

static struct kunit_case econet_ppe_pppoe_test_cases[] = {
	KUNIT_CASE(ppe_pppoe_upload_test),
	KUNIT_CASE(ppe_pppoe_ipv6_upload_test),
	KUNIT_CASE(ppe_pppoe_ipv6_download_test),
	KUNIT_CASE(ppe_pppoe_vlan_upload_test),
	KUNIT_CASE(ppe_pppoe_vlan_push_test),
	KUNIT_CASE(ppe_pppoe_refused_test),
	KUNIT_CASE(ppe_pppoe_download_test),
	KUNIT_CASE(ppe_pppoe_rx_tag_download_test),
	KUNIT_CASE(ppe_pppoe_foreign_frame_test),
	KUNIT_CASE(ppe_pppoe_plain_flow_test),
	KUNIT_CASE(ppe_pppoe_session_change_test),
	KUNIT_CASE(ppe_pppoe_dsa_upload_test),
	KUNIT_CASE(ppe_pppoe_dsa_download_test),
	{}
};

static struct kunit_suite econet_ppe_pppoe_test_suite = {
	.name = "econet_ppe_pppoe",
	.init = econet_ppe_pppoe_test_init,
	.exit = econet_ppe_pppoe_test_exit,
	.test_cases = econet_ppe_pppoe_test_cases,
};

kunit_test_suite(econet_ppe_pppoe_test_suite);

MODULE_DESCRIPTION("KUnit tests for the PPPoE flows of the EcoNet EN751221 PPE");
MODULE_LICENSE("GPL");
