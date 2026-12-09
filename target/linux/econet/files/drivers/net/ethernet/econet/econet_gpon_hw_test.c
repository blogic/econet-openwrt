// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#define econet_gpon_alarm_set		t_regs_alarm_set
#define econet_gpon_alloc_assign	t_regs_alloc_assign
#define econet_gpon_alloc_default_set	t_regs_alloc_default_set
#define econet_gpon_alloc_flush		t_regs_alloc_flush
#define econet_gpon_alloc_release	t_regs_alloc_release
#define econet_gpon_alloc_slot_get	t_regs_alloc_slot_get
#define econet_gpon_bip_errors_get	t_regs_bip_errors_get
#define econet_gpon_conduit_xmit	t_regs_conduit_xmit
#define econet_gpon_encrypt_flush	t_regs_encrypt_flush
#define econet_gpon_gem_add		t_regs_gem_add
#define econet_gpon_gem_counters_reset	t_regs_gem_counters_reset
#define econet_gpon_gem_del		t_regs_gem_del
#define econet_gpon_gem_encrypted	t_regs_gem_encrypted
#define econet_gpon_gem_ports_forget	t_regs_gem_ports_forget
#define econet_gpon_gem_ports_set	t_regs_gem_ports_set
#define econet_gpon_gem_stats		t_regs_gem_stats
#define econet_gpon_gem_tx_get		t_regs_gem_tx_get
#define econet_gpon_gem_xmit		t_regs_gem_xmit
#define econet_gpon_gtc_fold		t_regs_gtc_fold
#define econet_gpon_gtc_stats_get	t_regs_gtc_stats_get
#define econet_gpon_gtc_sync		t_regs_gtc_sync
#define econet_gpon_hw_activation_reset	t_regs_hw_activation_reset
#define econet_gpon_hw_burst_length_set	t_regs_hw_burst_length_set
#define econet_gpon_hw_eqd_adjust	t_regs_hw_eqd_adjust
#define econet_gpon_hw_eqd_set		t_regs_hw_eqd_set
#define econet_gpon_hw_gem_base_set	t_regs_hw_gem_base_set
#define econet_gpon_hw_gem_set		t_regs_hw_gem_set
#define econet_gpon_hw_gem_stats_take	t_regs_hw_gem_stats_take
#define econet_gpon_hw_gtc_count_get	t_regs_hw_gtc_count_get
#define econet_gpon_hw_key_load		t_regs_hw_key_load
#define econet_gpon_hw_key_switch_set	t_regs_hw_key_switch_set
#define econet_gpon_hw_omcc_set		t_regs_hw_omcc_set
#define econet_gpon_hw_onu_id_set	t_regs_hw_onu_id_set
#define econet_gpon_hw_overhead_set	t_regs_hw_overhead_set
#define econet_gpon_hw_ploam_send	t_regs_hw_ploam_send
#define econet_gpon_hw_state_set	t_regs_hw_state_set
#define econet_gpon_hw_tcont_set	t_regs_hw_tcont_set
#define econet_gpon_hw_tx_set		t_regs_hw_tx_set
#define econet_gpon_omcc_report		t_regs_omcc_report
#define econet_gpon_omcc_set		t_regs_omcc_set
#define econet_gpon_ploam_disable	t_regs_ploam_disable
#define econet_gpon_ploam_init		t_regs_ploam_init
#define econet_gpon_hw_events_queue	t_regs_hw_events_queue
#define econet_gpon_ploam_link		t_regs_ploam_link
#define econet_gpon_ploam_queue_run	t_regs_ploam_queue_run
#define econet_gpon_ploam_rx		t_regs_ploam_rx
#define econet_gpon_ploam_sn_request	t_regs_ploam_sn_request
#define econet_gpon_ploam_start		t_regs_ploam_start
#define econet_gpon_ploam_stats_get	t_regs_ploam_stats_get
#define econet_gpon_ploam_stop		t_regs_ploam_stop
#define econet_gpon_ploam_timeout	t_regs_ploam_timeout
#define econet_gpon_port_encrypt	t_regs_port_encrypt
#define econet_gpon_restart		t_regs_restart
#define econet_gpon_state_report	t_regs_state_report
#define econet_gpon_tables_exit		t_regs_tables_exit
#define econet_gpon_tables_init		t_regs_tables_init
#define econet_gpon_tcont_channel	t_regs_tcont_channel
#define econet_gpon_tcont_clear		t_regs_tcont_clear
#define econet_gpon_tcont_set		t_regs_tcont_set
#define econet_gpon_timer_start		t_regs_timer_start
#define econet_gpon_timer_stop		t_regs_timer_stop

#include <kunit/test.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include <net/pon.h>

#include "econet_gpon.h"
#include "econet_gpon_regs.h"

#define T_REGS_LEN		0x400
#define T_PHY_TX		(T_REGS_LEN + 0x0)
#define T_PHY_BURST		(T_REGS_LEN + 0x4)
#define T_PHY_BITS		(T_REGS_LEN + 0x8)
#define T_REGS_END		(T_REGS_LEN + 0xc)

static u32 t_readl(const void __iomem *addr);
static void t_writel(u32 val, void __iomem *addr);
static int t_phy_tx_enable(struct phy *phy, bool on);
static int t_phy_burst_set(struct phy *phy, enum phy_pon_gpon_burst burst);
static int t_phy_bit_delay_set(struct phy *phy, u8 bits);
static int t_phy_overhead_set(struct phy *phy,
			      const struct phy_pon_gpon_overhead *overhead);
static int t_channel_set(struct pon_dev *pdev, unsigned int channel, bool on);
static void t_dev_event(struct pon_dev *pdev, const struct pon_event *ev);

#undef readl
#undef writel
#define readl(addr)			t_readl(addr)
#define writel(val, addr)		t_writel(val, addr)
#define pon_phy_tx_enable		t_phy_tx_enable
#define pon_phy_gpon_burst_set		t_phy_burst_set
#define pon_phy_gpon_bit_delay_set	t_phy_bit_delay_set
#define pon_phy_gpon_overhead_set	t_phy_overhead_set
#define pon_conduit_channel_set		t_channel_set
#define pon_dev_event			t_dev_event
#define econet_pon_rx_set		t_regs_pon_rx_set

#include "econet_gpon_gtc.c"
#include "econet_gpon_hw.c"
#include "econet_gpon_ploam.c"
#include "econet_gpon_table.c"

#define T_NUM_REGS		(T_REGS_END / sizeof(u32))
#define T_MAX_WRITES		256
#define T_MAX_UP_WORDS		64
#define T_MAX_DOWN_WORDS	16
#define T_FIFO_WORDS		125

#define T_ONU_ID		5
#define T_OTHER_ONU_ID		6
#define T_EQD_BYTES		0x00012340
#define T_EQD_BITS		5
#define T_EQD			(T_EQD_BYTES + T_EQD_BITS)
#define T_EQD_NEXT_BYTES	0x00012380
#define T_EQD_NEXT_BITS		2
#define T_EQD_NEXT		(T_EQD_NEXT_BYTES + T_EQD_NEXT_BITS)
#define T_PREASSIGNED		0x1234
#define T_OVERHEAD_FLAGS	7
#define T_OVERHEAD_USE_DELAY	BIT(5)
#define T_OVERHEAD_DELAY	8
#define T_ALLOC_ID		0x400
#define T_OMCC_PORT		T_ONU_ID
#define T_GEM_PORT		0x123
#define T_DATA			2
#define T_ID_SHIFT		4
#define T_BURST_PRERANGED	0x20
#define T_BURST_RANGED		0x10
#define T_FRAME_US		(USEC_PER_MSEC / ECONET_GPON_FRAMES_PER_MS)
#define T_COPY_US		(ECONET_GPON_PLOAM_COPY_MS * USEC_PER_MSEC)

struct t_write {
	u32 reg;
	u32 val;
};

struct t_fake {
	u32 regs[T_NUM_REGS];
	struct t_write writes[T_MAX_WRITES];
	u32 up[T_MAX_UP_WORDS];
	u32 down[T_MAX_DOWN_WORDS];
	u8 ports[ECONET_GPON_NUM_PORTS];
	bool channels[ECONET_GPON_NUM_SLOTS];
	bool timer_on[ECONET_GPON_NUM_TIMERS];
	unsigned int timer_starts[ECONET_GPON_NUM_TIMERS];
	enum pon_ploam_state reported;
	unsigned int num_writes;
	unsigned int num_up;
	unsigned int num_down;
	unsigned int down_read;
	unsigned int fifo_free;
	unsigned int num_allocs;
	unsigned int num_deallocs;
	unsigned int early_reports;
	unsigned int restarts;
	unsigned int tcont_cmds;
	int channel_err;
	ktime_t now;
	bool tcont_stuck;
};

static struct t_fake *t_fake;

static const u8 t_serial[PON_GPON_PLOAM_SN_LEN] = {
	'E', 'C', 'N', 'T', 0x12, 0x34, 0x56, 0x78,
};

static const u8 t_password[PON_GPON_PLOAM_PASSWORD_LEN] = {
	'0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
};

static u32 t_reg(u32 reg)
{
	return t_fake->regs[reg / sizeof(u32)];
}

static void t_reg_set(u32 reg, u32 val)
{
	t_fake->regs[reg / sizeof(u32)] = val;
}

static void t_write_note(u32 reg, u32 val)
{
	t_reg_set(reg, val);
	if (t_fake->num_writes < T_MAX_WRITES)
		t_fake->writes[t_fake->num_writes++] =
			(struct t_write) { .reg = reg, .val = val };
}

static void t_gem_port_cmd(u32 cmd)
{
	u16 port = FIELD_GET(GPON_GEM_PORT_CFG_ID, cmd);
	u8 flags = 0;

	if (cmd & GPON_GEM_PORT_CFG_VALID)
		flags |= GPON_GEM_PORT_STS_VALID;
	if (cmd & GPON_GEM_PORT_CFG_ENCRYPT)
		flags |= GPON_GEM_PORT_STS_ENCRYPT;
	if (cmd & GPON_GEM_PORT_CFG_WRITE)
		t_fake->ports[port] = flags;

	t_reg_set(GPON_GEM_PORT_STS,
		  GPON_GEM_PORT_STS_DONE | t_fake->ports[port]);
}

static void t_ploamu_put(u32 word)
{
	if (t_fake->num_up < T_MAX_UP_WORDS)
		t_fake->up[t_fake->num_up++] = word;
	if (t_fake->fifo_free)
		t_fake->fifo_free--;
}

static void t_tcont_cmd(void)
{
	t_fake->tcont_cmds++;
	t_reg_set(GPON_TCONT_CMD_STS,
		  t_fake->tcont_stuck ? 0 : GPON_TCONT_CMD_STS_DONE);
}

static u32 t_readl(const void __iomem *addr)
{
	u32 reg = (__force const u8 *)addr - (const u8 *)t_fake->regs;

	switch (reg) {
	case GPON_PLOAMU_FIFO_STS:
		return FIELD_PREP(GPON_PLOAMU_FIFO_FREE, t_fake->fifo_free);
	case GPON_PLOAMD_FIFO_STS:
		return FIELD_PREP(GPON_PLOAMD_FIFO_USED,
				  t_fake->num_down - t_fake->down_read);
	case GPON_PLOAMD_RDATA:
		return t_fake->down[t_fake->down_read++];
	case GPON_MIB_CTRL:
		return GPON_MIB_CTRL_DONE;
	case GPON_GPIDX_STS:
		return GPON_GPIDX_STS_DONE;
	default:
		return t_reg(reg);
	}
}

static void t_writel(u32 val, void __iomem *addr)
{
	u32 reg = (__force u8 *)addr - (u8 *)t_fake->regs;

	t_write_note(reg, val);

	switch (reg) {
	case GPON_GEM_PORT_CFG:
		t_gem_port_cmd(val);
		break;
	case GPON_PLOAMU_WDATA:
		t_ploamu_put(val);
		break;
	case GPON_TCONT_CMD:
		t_tcont_cmd();
		break;
	default:
		break;
	}
}

static int t_phy_tx_enable(struct phy *phy, bool on)
{
	t_write_note(T_PHY_TX, on);

	return 0;
}

static int t_phy_burst_set(struct phy *phy, enum phy_pon_gpon_burst burst)
{
	t_write_note(T_PHY_BURST, burst);

	return 0;
}

static int t_phy_bit_delay_set(struct phy *phy, u8 bits)
{
	t_write_note(T_PHY_BITS, bits);

	return 0;
}

static int t_phy_overhead_set(struct phy *phy,
			      const struct phy_pon_gpon_overhead *overhead)
{
	return 0;
}

static int t_channel_set(struct pon_dev *pdev, unsigned int channel, bool on)
{
	if (on && t_fake->channel_err)
		return t_fake->channel_err;

	t_fake->channels[channel] = on;

	return 0;
}

static bool t_channels_open(void)
{
	return memchr_inv(t_fake->channels, 0, sizeof(t_fake->channels));
}

static bool t_state_drops_alloc_ids(enum pon_ploam_state state)
{
	return state == PON_PLOAM_STATE_O1 || state == PON_PLOAM_STATE_O2 ||
	       state == PON_PLOAM_STATE_O3 || state == PON_PLOAM_STATE_O7;
}

static void t_dev_event(struct pon_dev *pdev, const struct pon_event *ev)
{
	if (ev->type == PON_EVENT_TYPE_TCONT_ALLOC)
		t_fake->num_allocs++;
	else if (ev->type == PON_EVENT_TYPE_TCONT_DEALLOC)
		t_fake->num_deallocs++;
}

void econet_pon_rx_set(unsigned int virq, bool on)
{
}

void econet_gpon_state_report(struct econet_gpon *gpon,
			      enum pon_ploam_state state)
{
	t_fake->reported = state;
	if (t_state_drops_alloc_ids(state) && t_channels_open())
		t_fake->early_reports++;
}

void econet_gpon_omcc_report(struct econet_gpon *gpon)
{
}

void econet_gpon_alarm_set(struct econet_gpon *gpon, enum pon_alarm alarm,
			   bool raised)
{
}

void econet_gpon_timer_start(struct econet_gpon *gpon,
			     enum econet_gpon_timer timer, unsigned int ms)
{
	t_fake->timer_starts[timer]++;
	t_fake->timer_on[timer] = true;
}

void econet_gpon_timer_stop(struct econet_gpon *gpon,
			    enum econet_gpon_timer timer)
{
	t_fake->timer_on[timer] = false;
}

int econet_gpon_bip_errors_get(struct econet_gpon *gpon, u32 *errors)
{
	*errors = 0;

	return 0;
}

void econet_gpon_restart(struct econet_gpon *gpon)
{
	t_fake->restarts++;
}

static void t_tables_exit(void *gpon)
{
	econet_gpon_tables_exit(gpon);
}

static struct econet_gpon *t_gpon_get(struct kunit *test)
{
	struct econet_gpon *gpon;

	t_fake = kunit_kzalloc(test, sizeof(*t_fake), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_fake);
	t_fake->fifo_free = T_FIFO_WORDS;

	gpon = kunit_kzalloc(test, sizeof(*gpon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gpon);
	gpon->pdev = kunit_kzalloc(test, sizeof(*gpon->pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gpon->pdev);
	gpon->pdev->drv_priv = gpon;
	gpon->base = (__force void __iomem *)t_fake->regs;
	spin_lock_init(&gpon->tx_lock);
	INIT_KFIFO(gpon->rx_fifo);

	econet_gpon_tables_init(gpon);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, t_tables_exit, gpon),
			0);
	econet_gpon_ploam_init(gpon);
	econet_gpon_hw_activation_reset(gpon);
	memcpy(gpon->ploam.serial, t_serial, sizeof(t_serial));
	memcpy(gpon->ploam.password, t_password, sizeof(t_password));

	return gpon;
}

static void t_wait(unsigned int us)
{
	t_fake->now = ktime_add_us(t_fake->now, us);
}

static void t_rx(struct econet_gpon *gpon, u8 onu_id, u8 msg_id,
		 const u8 *data, size_t len, unsigned int copies)
{
	u8 body[PON_GPON_PLOAM_BODY_LEN] = { onu_id, msg_id };

	if (len)
		memcpy(body + T_DATA, data, len);

	while (copies--) {
		econet_gpon_ploam_rx(gpon, body, t_fake->now);
		t_wait(T_FRAME_US);
	}
}

static void t_down_put(struct kunit *test, u8 onu_id, u8 msg_id,
		       const u8 *data, size_t len)
{
	u8 body[PON_GPON_PLOAM_BODY_LEN] = { onu_id, msg_id };
	unsigned int i;

	KUNIT_ASSERT_LE(test, t_fake->num_down + GPON_PLOAM_WORDS,
			T_MAX_DOWN_WORDS);
	memcpy(body + T_DATA, data, len);
	for (i = 0; i < GPON_PLOAM_WORDS; i++)
		t_fake->down[t_fake->num_down++] =
			get_unaligned_be32(body + i * sizeof(u32));
}

static void t_rx_empty(struct econet_gpon *gpon, u8 onu_id, u8 msg_id)
{
	t_rx(gpon, onu_id, msg_id, NULL, 0, ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_overhead(struct econet_gpon *gpon)
{
	u8 data[PON_GPON_PLOAM_BODY_LEN - T_DATA] = {};

	data[T_OVERHEAD_FLAGS] = T_OVERHEAD_USE_DELAY;
	put_unaligned_be16(T_PREASSIGNED, data + T_OVERHEAD_DELAY);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, data, sizeof(data),
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_onu_id(struct econet_gpon *gpon)
{
	u8 data[PON_GPON_PLOAM_SN_LEN + 1] = { T_ONU_ID };

	memcpy(data + 1, t_serial, sizeof(t_serial));
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, data, sizeof(data),
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_ranging_time(struct econet_gpon *gpon, u32 eqd)
{
	u8 data[sizeof(u8) + sizeof(u32)] = {};

	put_unaligned_be32(eqd, data + 1);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_RANGING_TIME, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_port(struct econet_gpon *gpon, u8 msg_id, u8 flags, u16 port)
{
	u8 data[sizeof(u8) + sizeof(u16)] = { flags };

	put_unaligned_be16(port << T_ID_SHIFT, data + 1);
	t_rx(gpon, T_ONU_ID, msg_id, data, sizeof(data),
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_alloc(struct econet_gpon *gpon, u16 alloc_id, u8 type,
		       unsigned int copies)
{
	u8 data[sizeof(u16) + sizeof(u8)] = {};

	put_unaligned_be16(alloc_id << T_ID_SHIFT, data);
	data[sizeof(u16)] = type;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), copies);
}

static void t_rx_disable(struct econet_gpon *gpon)
{
	u8 data[sizeof(u8) + PON_GPON_PLOAM_SN_LEN] = {
		PON_GPON_PLOAM_DISABLE_DENY_ONE,
	};

	memcpy(data + 1, t_serial, sizeof(t_serial));
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_DISABLE_SN, data, sizeof(data),
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_log_clear(void)
{
	t_fake->num_writes = 0;
	t_fake->num_up = 0;
	t_fake->fifo_free = T_FIFO_WORDS;
}

static void t_operation_reach(struct kunit *test, struct econet_gpon *gpon)
{
	const struct pon_gem_cfg cfg = { .id = T_GEM_PORT };

	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	t_rx_overhead(gpon);
	t_rx_onu_id(gpon);
	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_ASSERT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);

	KUNIT_ASSERT_EQ(test, econet_gpon_gem_add(gpon->pdev, &cfg, NULL), 0);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
		  T_OMCC_PORT);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID, BIT(1) | BIT(0),
		  T_GEM_PORT);
	t_rx_alloc(gpon, T_ALLOC_ID, PON_GPON_PLOAM_ALLOC_GEM,
		   ECONET_GPON_PLOAM_REPEAT);
	t_log_clear();
}

static void t_popup_reach(struct kunit *test, struct econet_gpon *gpon)
{
	t_operation_reach(test, gpon);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_ASSERT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
}

static u32 t_state_code(enum pon_ploam_state state)
{
	return gpon_state_code(state);
}

static int t_write_find(u32 reg, u32 val)
{
	unsigned int i;

	for (i = 0; i < t_fake->num_writes; i++) {
		if (t_fake->writes[i].reg == reg &&
		    t_fake->writes[i].val == val)
			return i;
	}

	return -ENOENT;
}

static void t_order_expect(struct kunit *test, const struct t_write *want,
			   unsigned int num)
{
	int last = -1;
	unsigned int i;
	int at;

	for (i = 0; i < num; i++) {
		at = t_write_find(want[i].reg, want[i].val);
		KUNIT_EXPECT_GT_MSG(test, at, last, "write %u: %03x = %08x", i,
				    want[i].reg, want[i].val);
		last = at;
	}
}

static bool t_fec_on(void)
{
	return t_reg(GPON_GBL_CFG) & GPON_GBL_CFG_US_FEC_EN;
}

static void t_session_expect(struct kunit *test, struct econet_gpon *gpon)
{
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ONU_ID),
			GPON_ONU_ID_VALID | T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_OMCI_ID),
			GPON_OMCI_ID_VALID | T_OMCC_PORT);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_TCONT_ID(0)),
			GPON_TCONT_EVEN_VALID | T_ONU_ID |
			GPON_TCONT_ODD_VALID |
			FIELD_PREP(GPON_TCONT_ODD_ID, T_ALLOC_ID));
	KUNIT_EXPECT_TRUE(test, t_fake->channels[0]);
	KUNIT_EXPECT_TRUE(test, t_fake->channels[1]);
	KUNIT_EXPECT_EQ(test, t_fake->ports[T_OMCC_PORT],
			GPON_GEM_PORT_STS_VALID);
	KUNIT_EXPECT_EQ(test, t_fake->ports[T_GEM_PORT],
			GPON_GEM_PORT_STS_VALID | GPON_GEM_PORT_STS_ENCRYPT);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 2);
	KUNIT_EXPECT_EQ(test, t_fake->num_deallocs, 0);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
}

static void t_session_gone_expect(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ONU_ID),
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_OMCI_ID), 0);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_TCONT_ID(0)), 0);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_EQD), 0);
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_TX), 0);
	KUNIT_EXPECT_FALSE(test, t_fake->channels[0]);
	KUNIT_EXPECT_FALSE(test, t_fake->channels[1]);
	KUNIT_EXPECT_EQ(test, t_fake->ports[T_OMCC_PORT], 0);
	KUNIT_EXPECT_EQ(test, t_fake->ports[T_GEM_PORT], 0);
}

static void t_up_expect(struct kunit *test, unsigned int index, u8 msg_id,
			const u8 *data, size_t len)
{
	u8 body[PON_GPON_PLOAM_BODY_LEN];
	unsigned int i;

	KUNIT_ASSERT_GE(test, t_fake->num_up, (index + 1) * GPON_PLOAM_WORDS);

	for (i = 0; i < GPON_PLOAM_WORDS; i++)
		put_unaligned_be32(t_fake->up[index * GPON_PLOAM_WORDS + i],
				   body + i * sizeof(u32));

	KUNIT_EXPECT_EQ(test, body[0], T_ONU_ID);
	KUNIT_EXPECT_EQ(test, body[1], msg_id);
	KUNIT_EXPECT_MEMEQ(test, body + T_DATA, data, len);
}

static void t_acks_expect(struct kunit *test, u8 msg_id, unsigned int num)
{
	const u8 down[] = { msg_id, T_ONU_ID, msg_id };
	unsigned int i;

	KUNIT_ASSERT_EQ(test, t_fake->num_up, num * GPON_PLOAM_WORDS);
	for (i = 0; i < num; i++)
		t_up_expect(test, i, PON_GPON_PLOAM_UP_ACKNOWLEDGE, down,
			    sizeof(down));
}

static void gpon_hw_reset_order_test(struct kunit *test)
{
	const struct t_write want[] = {
		{ GPON_ACTIVATION_ST, t_state_code(PON_PLOAM_STATE_O1) },
		{ GPON_ONU_ID, PON_GPON_PLOAM_ONU_ID_UNASSIGNED },
	};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(test, gpon);
	t_log_clear();
	econet_gpon_hw_activation_reset(gpon);

	t_order_expect(test, want, ARRAY_SIZE(want));
}

static void gpon_hw_overhead_order_test(struct kunit *test)
{
	const struct t_write want[] = {
		{ GPON_PRE_ASSIGNED_DLY,
		  GPON_PRE_ASSIGNED_DLY_EN | T_PREASSIGNED },
		{ T_PHY_BURST, PHY_PON_GPON_BURST_PRERANGED },
		{ GPON_ACTIVATION_ST, t_state_code(PON_PLOAM_STATE_O3) },
		{ T_PHY_TX, true },
	};
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	t_log_clear();
	t_rx_overhead(gpon);

	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O3);
	t_order_expect(test, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
}

static void gpon_hw_popup_enter_test(struct kunit *test)
{
	const struct t_write want[] = {
		{ T_PHY_TX, false },
		{ GPON_ACTIVATION_ST, t_state_code(PON_PLOAM_STATE_O6) },
	};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(test, gpon);
	KUNIT_EXPECT_TRUE(test, t_fec_on());
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_TX), 1);

	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O6);
	t_order_expect(test, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_FALSE(test, t_fec_on());
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_BURST), PHY_PON_GPON_BURST_RANGED);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_EQD), T_EQD_BYTES);
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_BITS), T_EQD_BITS);
	t_session_expect(test, gpon);

	econet_gpon_ploam_link(gpon, true);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_starts[ECONET_GPON_TIMER_TO2], 1);
}

static void gpon_hw_popup_directed_test(struct kunit *test)
{
	const struct t_write want[] = {
		{ T_PHY_BURST, PHY_PON_GPON_BURST_RANGED },
		{ GPON_ACTIVATION_ST, t_state_code(PON_PLOAM_STATE_O5) },
		{ T_PHY_TX, true },
	};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_popup_reach(test, gpon);
	econet_gpon_ploam_link(gpon, true);
	t_log_clear();

	t_rx_empty(gpon, T_OTHER_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_EQ(test, t_fake->num_writes, 0);

	t_rx_empty(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O5);
	t_order_expect(test, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_TRUE(test, t_fec_on());
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_TX), 1);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_EQD), T_EQD_BYTES);
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_BITS), T_EQD_BITS);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	t_session_expect(test, gpon);

	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	t_session_expect(test, gpon);
}

static void gpon_hw_popup_broadcast_test(struct kunit *test)
{
	const struct t_write want[] = {
		{ GPON_EQD, 0 },
		{ T_PHY_BITS, 0 },
		{ T_PHY_BURST, PHY_PON_GPON_BURST_PRERANGED },
		{ GPON_ACTIVATION_ST, t_state_code(PON_PLOAM_STATE_O4) },
		{ T_PHY_TX, true },
	};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_popup_reach(test, gpon);
	econet_gpon_ploam_link(gpon, true);
	t_log_clear();

	t_rx_empty(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O4);
	t_order_expect(test, want, ARRAY_SIZE(want));
	KUNIT_EXPECT_FALSE(test, t_fec_on());
	KUNIT_EXPECT_EQ(test, t_reg(GPON_PRE_ASSIGNED_DLY),
			GPON_PRE_ASSIGNED_DLY_EN | T_PREASSIGNED);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	t_session_expect(test, gpon);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);

	t_rx_ranging_time(gpon, T_EQD_NEXT);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_EQD), T_EQD_NEXT_BYTES);
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_BITS), T_EQD_NEXT_BITS);
	KUNIT_EXPECT_EQ(test, t_reg(T_PHY_BURST), PHY_PON_GPON_BURST_RANGED);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ACTIVATION_ST),
			t_state_code(PON_PLOAM_STATE_O5));
	KUNIT_EXPECT_TRUE(test, t_fec_on());
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	t_session_expect(test, gpon);
}

static void gpon_hw_popup_rerange_fail_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_popup_reach(test, gpon);
	econet_gpon_ploam_link(gpon, true);
	t_rx_empty(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_POPUP);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ACTIVATION_ST),
			t_state_code(PON_PLOAM_STATE_O2));
	t_session_gone_expect(test);

	t_popup_reach(test, gpon);
	econet_gpon_ploam_link(gpon, true);
	t_rx_empty(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_POPUP);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ACTIVATION_ST),
			t_state_code(PON_PLOAM_STATE_O1));
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	t_session_gone_expect(test);
}

static void gpon_hw_popup_early_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_popup_reach(test, gpon);
	t_rx_empty(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	t_log_clear();
	econet_gpon_ploam_link(gpon, true);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->num_writes, 0);

	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_starts[ECONET_GPON_TIMER_TO2], 2);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 1);
	t_session_gone_expect(test);
}

static void gpon_hw_popup_state_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	t_log_clear();
	t_rx_empty(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->num_writes, 0);

	t_operation_reach(test, gpon);
	t_rx_empty(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_POPUP);
	t_rx_empty(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->num_writes, 0);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_EQD), T_EQD_BYTES);
}

static bool t_burst_extended(void)
{
	return t_reg(GPON_PRMBL_TYPE3) & GPON_PRMBL_TYPE3_EXT_EN;
}

static void t_irq_burst_length(struct kunit *test, struct econet_gpon *gpon,
			       u32 status)
{
	const u8 burst[] = { T_BURST_PRERANGED, T_BURST_RANGED };

	t_down_put(test, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		   PON_GPON_PLOAM_DOWN_EXTENDED_BURST_LENGTH, burst,
		   sizeof(burst));
	econet_gpon_hw_events_queue(gpon, status);
}

static void gpon_hw_sn_request_order_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	t_rx_overhead(gpon);
	t_irq_burst_length(test, gpon,
			   GPON_INT_PLOAMD_RECV | GPON_INT_SN_REQ_RECV);
	econet_gpon_ploam_queue_run(gpon);
	KUNIT_EXPECT_TRUE(test, t_burst_extended());
	KUNIT_EXPECT_TRUE(test, gpon->ploam.sn_requested);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	t_wait(T_COPY_US);
	t_rx_overhead(gpon);
	KUNIT_ASSERT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_FALSE(test, t_burst_extended());
	KUNIT_EXPECT_FALSE(test, gpon->ploam.sn_requested);

	econet_gpon_hw_events_queue(gpon, GPON_INT_SN_REQ_RECV);
	t_irq_burst_length(test, gpon, GPON_INT_PLOAMD_RECV);
	econet_gpon_ploam_queue_run(gpon);
	KUNIT_EXPECT_FALSE(test, t_burst_extended());
	KUNIT_EXPECT_TRUE(test, gpon->ploam.sn_requested);
}

static void gpon_hw_password_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(test, gpon);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	t_rx(gpon, T_OTHER_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL,
	     0, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	KUNIT_ASSERT_EQ(test, t_fake->num_up,
			ECONET_GPON_PLOAM_REPEAT * GPON_PLOAM_WORDS);
	for (i = 0; i < ECONET_GPON_PLOAM_REPEAT; i++)
		t_up_expect(test, i, PON_GPON_PLOAM_UP_PASSWORD, t_password,
			    sizeof(t_password));
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);

	t_wait(T_COPY_US);
	econet_gpon_ploam_link(gpon, false);
	t_log_clear();
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
}

static void gpon_hw_send_full_test(struct kunit *test)
{
	const u8 ack = PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID;
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;
	u64 tx_acks;

	t_operation_reach(test, gpon);
	tx_acks = gpon->ploam.stats.tx_acknowledge;
	t_fake->fifo_free = GPON_PLOAM_WORDS - 1;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, t_fake->fifo_free, GPON_PLOAM_WORDS - 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_registration, 0);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 3);

	t_fake->fifo_free = T_FIFO_WORDS;
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM,
		   ECONET_GPON_PLOAM_REPEAT - 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 3);
	KUNIT_ASSERT_EQ(test, t_fake->num_up,
			2 * ECONET_GPON_PLOAM_REPEAT * GPON_PLOAM_WORDS);
	for (i = 0; i < ECONET_GPON_PLOAM_REPEAT; i++) {
		t_up_expect(test, i, PON_GPON_PLOAM_UP_PASSWORD, t_password,
			    sizeof(t_password));
		t_up_expect(test, ECONET_GPON_PLOAM_REPEAT + i,
			    PON_GPON_PLOAM_UP_ACKNOWLEDGE, &ack, sizeof(ack));
	}
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_acknowledge,
			tx_acks + ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_hw_send_partial_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;
	u64 tx_ploam;

	t_operation_reach(test, gpon);
	tx_ploam = gpon->ploam.stats.tx_ploam;
	t_fake->fifo_free = 2 * GPON_PLOAM_WORDS - 1;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);

	KUNIT_ASSERT_EQ(test, t_fake->num_up, GPON_PLOAM_WORDS);
	t_up_expect(test, 0, PON_GPON_PLOAM_UP_PASSWORD, t_password,
		    sizeof(t_password));
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_registration, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_ploam, tx_ploam + 1);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);

	t_fake->fifo_free = T_FIFO_WORDS;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_ASSERT_EQ(test, t_fake->num_up,
			ECONET_GPON_PLOAM_REPEAT * GPON_PLOAM_WORDS);
	for (i = 0; i < ECONET_GPON_PLOAM_REPEAT; i++)
		t_up_expect(test, i, PON_GPON_PLOAM_UP_PASSWORD, t_password,
			    sizeof(t_password));
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_hw_alloc_full_test(struct kunit *test)
{
	unsigned int spare = ECONET_GPON_NUM_SLOTS - 2;
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int cmds, i;

	t_operation_reach(test, gpon);
	for (i = 1; i <= spare; i++)
		t_rx_alloc(gpon, T_ALLOC_ID + i, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, ECONET_GPON_NUM_SLOTS);

	cmds = t_fake->tcont_cmds;
	t_log_clear();
	t_rx_alloc(gpon, T_ALLOC_ID + i, PON_GPON_PLOAM_ALLOC_GEM,
		   ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_writes, 0);
	KUNIT_EXPECT_EQ(test, t_fake->tcont_cmds, cmds);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, ECONET_GPON_NUM_SLOTS);

	t_rx_alloc(gpon, T_ALLOC_ID, PON_GPON_PLOAM_ALLOC_DEALLOCATE,
		   ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->num_deallocs, 1);
	t_log_clear();
	t_rx_alloc(gpon, T_ALLOC_ID + i, PON_GPON_PLOAM_ALLOC_GEM,
		   ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, ECONET_GPON_NUM_SLOTS + 1);
	KUNIT_EXPECT_EQ(test, econet_gpon_alloc_slot_get(gpon, T_ALLOC_ID + i),
			1);
	t_acks_expect(test, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID,
		      ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_hw_alloc_channel_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u32 tconts;

	t_operation_reach(test, gpon);
	tconts = t_reg(GPON_TCONT_ID(1));
	t_fake->channel_err = -EBUSY;
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM,
		   ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_TCONT_ID(1)), tconts);
	KUNIT_EXPECT_EQ(test, econet_gpon_alloc_slot_get(gpon, T_ALLOC_ID + 1),
			-ENOLINK);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 2);

	t_fake->channel_err = 0;
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_EQ(test, econet_gpon_alloc_slot_get(gpon, T_ALLOC_ID + 1),
			2);
	t_acks_expect(test, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, 1);
}

static void gpon_hw_alloc_default_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	t_rx_overhead(gpon);
	t_fake->channel_err = -EBUSY;
	t_rx_onu_id(gpon);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_TCONT_ID(0)), 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 0);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, ECONET_GPON_PLOAM_REPEAT);

	t_fake->channel_err = 0;
	t_rx_onu_id(gpon);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_ONU_ID),
			GPON_ONU_ID_VALID | T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_reg(GPON_TCONT_ID(0)),
			GPON_TCONT_EVEN_VALID | T_ONU_ID);
	KUNIT_EXPECT_TRUE(test, t_fake->channels[0]);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 1);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_FALSE(test, t_fake->channels[0]);
	KUNIT_EXPECT_EQ(test, t_fake->early_reports, 0);
}

static void gpon_hw_alloc_timeout_test(struct kunit *test)
{
	unsigned int slot = GPON_TCONT_DIRECT_SLOTS;
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(test, gpon);
	for (i = 2; i < slot; i++)
		t_rx_alloc(gpon, T_ALLOC_ID + i, PON_GPON_PLOAM_ALLOC_GEM, 1);
	t_log_clear();

	t_fake->tcont_stuck = true;
	t_rx_alloc(gpon, T_ALLOC_ID + slot, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->channels[slot]);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, slot);

	t_fake->tcont_stuck = false;
	t_rx_alloc(gpon, T_ALLOC_ID + slot, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->channels[slot]);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, slot + 1);
	t_acks_expect(test, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, 1);
}

static void gpon_hw_alloc_session_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(test, gpon);
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_ASSERT_EQ(test, t_fake->num_allocs, 3);

	t_rx_empty(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_FALSE(test, t_channels_open());

	t_rx_overhead(gpon);
	t_rx_onu_id(gpon);
	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_ASSERT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 4);
	t_rx_alloc(gpon, T_ALLOC_ID + 1, PON_GPON_PLOAM_ALLOC_GEM, 1);
	t_rx_alloc(gpon, T_ALLOC_ID, PON_GPON_PLOAM_ALLOC_GEM, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_allocs, 6);
	KUNIT_EXPECT_EQ(test, econet_gpon_alloc_slot_get(gpon, T_ALLOC_ID + 1),
			1);
	KUNIT_EXPECT_EQ(test, econet_gpon_alloc_slot_get(gpon, T_ALLOC_ID), 2);

	econet_gpon_ploam_link(gpon, false);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O1);

	t_operation_reach(test, gpon);
	econet_gpon_ploam_stop(gpon);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O1);

	t_operation_reach(test, gpon);
	t_rx_disable(gpon);
	KUNIT_EXPECT_EQ(test, t_fake->reported, PON_PLOAM_STATE_O7);
	KUNIT_EXPECT_EQ(test, t_fake->early_reports, 0);
}

static struct kunit_case gpon_hw_test_cases[] = {
	KUNIT_CASE(gpon_hw_reset_order_test),
	KUNIT_CASE(gpon_hw_overhead_order_test),
	KUNIT_CASE(gpon_hw_popup_enter_test),
	KUNIT_CASE(gpon_hw_popup_directed_test),
	KUNIT_CASE(gpon_hw_popup_broadcast_test),
	KUNIT_CASE(gpon_hw_popup_rerange_fail_test),
	KUNIT_CASE(gpon_hw_popup_early_test),
	KUNIT_CASE(gpon_hw_popup_state_test),
	KUNIT_CASE(gpon_hw_sn_request_order_test),
	KUNIT_CASE(gpon_hw_password_test),
	KUNIT_CASE(gpon_hw_send_full_test),
	KUNIT_CASE(gpon_hw_send_partial_test),
	KUNIT_CASE(gpon_hw_alloc_full_test),
	KUNIT_CASE(gpon_hw_alloc_channel_test),
	KUNIT_CASE(gpon_hw_alloc_default_test),
	KUNIT_CASE(gpon_hw_alloc_timeout_test),
	KUNIT_CASE(gpon_hw_alloc_session_test),
	{}
};

static struct kunit_suite gpon_hw_test_suite = {
	.name = "econet_gpon_hw",
	.test_cases = gpon_hw_test_cases,
};

kunit_test_suite(gpon_hw_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 GPON registers");
MODULE_LICENSE("GPL");
