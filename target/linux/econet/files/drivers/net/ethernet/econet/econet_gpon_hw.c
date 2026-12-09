// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_xpon.c of https://github.com/cjdelisle/econet_xpon
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/phy/phy.h>
#include <linux/reset.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/unaligned.h>
#include <net/pon.h>

#include "econet_eth.h"
#include "econet_gpon.h"
#include "econet_gpon_regs.h"

static u32 gpon_rr(struct econet_gpon *gpon, u32 reg)
{
	return readl(gpon->base + reg);
}

static void gpon_wr(struct econet_gpon *gpon, u32 reg, u32 val)
{
	writel(val, gpon->base + reg);
}

static void gpon_rmw(struct econet_gpon *gpon, u32 reg, u32 mask, u32 val)
{
	gpon_wr(gpon, reg, (gpon_rr(gpon, reg) & ~mask) | val);
}

static void gpon_phy_check(struct econet_gpon *gpon, int err)
{
	if (err)
		dev_warn_ratelimited(gpon->dev, "PHY refused a setting: %d\n",
				     err);
}

static u32 gpon_state_code(enum pon_ploam_state state)
{
	return FIELD_PREP(GPON_ACTIVATION_ST_STATE,
			  state - PON_PLOAM_STATE_O1 + GPON_ACTIVATION_ST_O1);
}

void econet_gpon_hw_irq_mask(struct econet_gpon *gpon)
{
	gpon_wr(gpon, GPON_INT_ENABLE, 0);
	gpon_wr(gpon, GPON_INT_STATUS, GPON_INT_ALL);
}

static void gpon_ploamd_flush(struct econet_gpon *gpon)
{
	unsigned int budget = FIELD_MAX(GPON_PLOAMD_FIFO_USED);

	while (budget-- && FIELD_GET(GPON_PLOAMD_FIFO_USED,
				     gpon_rr(gpon, GPON_PLOAMD_FIFO_STS)))
		gpon_rr(gpon, GPON_PLOAMD_RDATA);
}

static bool gpon_ploamd_overrun(struct econet_gpon *gpon)
{
	u32 sts = gpon_rr(gpon, GPON_PLOAMD_FIFO_STS);
	bool seen = gpon->ploamd_overrun;

	gpon->ploamd_overrun = sts & GPON_PLOAMD_FIFO_OVERRUN;
	if (!gpon->ploamd_overrun)
		return false;

	return !seen || FIELD_GET(GPON_PLOAMD_FIFO_USED, sts) >=
			GPON_PLOAMD_FIFO_FULL_WORDS;
}

void econet_gpon_hw_irq_unmask(struct econet_gpon *gpon)
{
	gpon_wr(gpon, GPON_INT_STATUS, GPON_INT_ALL);
	gpon_ploamd_flush(gpon);
	gpon_ploamd_overrun(gpon);
	gpon_wr(gpon, GPON_INT_ENABLE,
		GPON_INT_PLOAMD_RECV | GPON_INT_SN_REQ_RECV);
}

u32 econet_gpon_hw_irq_ack(struct econet_gpon *gpon)
{
	u32 status = gpon_rr(gpon, GPON_INT_STATUS);

	gpon_wr(gpon, GPON_INT_STATUS, status);

	return status & gpon_rr(gpon, GPON_INT_ENABLE);
}

static bool gpon_serial_match(struct econet_gpon *gpon, const u8 *serial)
{
	return gpon_rr(gpon, GPON_VENDOR_ID) == get_unaligned_be32(serial) &&
	       gpon_rr(gpon, GPON_VS_SN) ==
	       get_unaligned_be32(serial + sizeof(u32));
}

static void gpon_onu_id_assign(struct econet_gpon *gpon, const u8 *body)
{
	struct pon_gpon_ploam_down msg;

	if (pon_gpon_ploam_down_parse(body, PON_GPON_PLOAM_BODY_LEN, &msg))
		return;

	if (msg.msg_id != PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID ||
	    !pon_gpon_ploam_onu_id_is_broadcast(msg.onu_id) ||
	    !pon_gpon_ploam_onu_id_is_assignable(msg.assign_onu_id.onu_id))
		return;

	if ((gpon_rr(gpon, GPON_ACTIVATION_ST) & GPON_ACTIVATION_ST_STATE) !=
	    gpon_state_code(PON_PLOAM_STATE_O3))
		return;

	if (!gpon_serial_match(gpon, msg.assign_onu_id.sn))
		return;

	gpon_wr(gpon, GPON_ACTIVATION_ST, gpon_state_code(PON_PLOAM_STATE_O4));
	econet_gpon_hw_onu_id_set(gpon, msg.assign_onu_id.onu_id);
}

static bool gpon_ploam_get(struct econet_gpon *gpon,
			   struct econet_gpon_msg *msg)
{
	unsigned int i;

	if (FIELD_GET(GPON_PLOAMD_FIFO_USED,
		      gpon_rr(gpon, GPON_PLOAMD_FIFO_STS)) < GPON_PLOAM_WORDS)
		return false;

	for (i = 0; i < GPON_PLOAM_WORDS; i++)
		put_unaligned_be32(gpon_rr(gpon, GPON_PLOAMD_RDATA),
				   msg->body + i * sizeof(u32));

	return true;
}

static void gpon_ploam_drain(struct econet_gpon *gpon)
{
	unsigned int budget = ECONET_GPON_RX_FIFO_LEN;
	bool overrun = gpon_ploamd_overrun(gpon);
	struct econet_gpon_msg msg = {
		.rx_time = ktime_get(),
	};
	unsigned int dropped = 0;

	while (budget-- && gpon_ploam_get(gpon, &msg)) {
		gpon_onu_id_assign(gpon, msg.body);
		if (!kfifo_put(&gpon->rx_fifo, msg))
			dropped++;
	}

	if (overrun)
		dev_warn_ratelimited(gpon->dev,
				     "PLOAMd FIFO overrun, messages lost\n");

	if (dropped)
		dev_warn_ratelimited(gpon->dev,
				     "PLOAM receive queue full, %u messages lost\n",
				     dropped);
}

static void gpon_sn_request_put(struct econet_gpon *gpon)
{
	const struct econet_gpon_msg msg = {
		.sn_request = true,
	};

	if (!kfifo_put(&gpon->rx_fifo, msg))
		dev_warn_ratelimited(gpon->dev,
				     "PLOAM receive queue full, serial number request lost\n");
}

void econet_gpon_hw_events_queue(struct econet_gpon *gpon, u32 status)
{
	if (status & GPON_INT_PLOAMD_RECV)
		gpon_ploam_drain(gpon);

	if (status & GPON_INT_SN_REQ_RECV)
		gpon_sn_request_put(gpon);
}

static int gpon_ploam_put(struct econet_gpon *gpon, const u8 *body)
{
	unsigned int i;
	u32 sts;
	int ret;

	ret = readl_poll_timeout_atomic(gpon->base + GPON_PLOAMU_FIFO_STS, sts,
					FIELD_GET(GPON_PLOAMU_FIFO_FREE, sts) >=
					GPON_PLOAM_WORDS,
					GPON_PLOAM_TX_POLL_US,
					GPON_PLOAM_TX_TIMEOUT_US);
	if (ret)
		return ret;

	for (i = 0; i < GPON_PLOAM_WORDS; i++)
		gpon_wr(gpon, GPON_PLOAMU_WDATA,
			get_unaligned_be32(body + i * sizeof(u32)));

	return 0;
}

unsigned int econet_gpon_hw_ploam_send(struct econet_gpon *gpon,
				       const u8 *body, unsigned int copies)
{
	unsigned int sent = 0;
	unsigned long flags;

	spin_lock_irqsave(&gpon->tx_lock, flags);
	while (sent < copies && !gpon_ploam_put(gpon, body))
		sent++;
	spin_unlock_irqrestore(&gpon->tx_lock, flags);

	return sent;
}

void econet_gpon_hw_activation_reset(struct econet_gpon *gpon)
{
	gpon_rmw(gpon, GPON_GBL_CFG, GPON_GBL_CFG_US_FEC_EN, 0);
	gpon_wr(gpon, GPON_ACTIVATION_ST, gpon_state_code(PON_PLOAM_STATE_O1));
	gpon_wr(gpon, GPON_ONU_ID, PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	gpon_wr(gpon, GPON_PRE_ASSIGNED_DLY, 0);
	gpon_wr(gpon, GPON_EQD, 0);
	gpon_wr(gpon, GPON_RSP_TIME, GPON_RSP_TIME_EN751221);
	gpon_rmw(gpon, GPON_SN_MSG_CFG,
		 GPON_SN_MSG_CFG_REQ_THRESHOLD | GPON_SN_MSG_CFG_TX_POWER |
		 GPON_SN_MSG_CFG_RANDOM_DELAY,
		 FIELD_PREP(GPON_SN_MSG_CFG_REQ_THRESHOLD,
			    GPON_SN_REQ_THRESHOLD) |
		 FIELD_PREP(GPON_SN_MSG_CFG_TX_POWER,
			    GPON_SN_TX_POWER_EN751221));

	gpon->byte_delay = 0;
	gpon->bit_delay = 0;
	gpon_phy_check(gpon, pon_phy_gpon_bit_delay_set(gpon->phy, 0));
}

static int gpon_table_init(struct econet_gpon *gpon, u32 reg)
{
	u32 sts;

	gpon_wr(gpon, reg, GPON_TBL_INIT_START);

	return readl_poll_timeout(gpon->base + reg, sts,
				  sts & GPON_TBL_INIT_DONE,
				  GPON_CMD_POLL_US, GPON_CMD_TIMEOUT_US);
}

int econet_gpon_hw_start(struct econet_gpon *gpon)
{
	u32 stop = GPON_MBI_STOP_TX | GPON_MBI_STOP_RX |
		   GPON_MPI_STOP_TX | GPON_MPI_STOP_RX;
	unsigned int i;
	int ret;

	gpon_rmw(gpon, GPON_MBI_STOP, stop, 0);
	usleep_range(2 * GPON_MBI_SETTLE_US, 3 * GPON_MBI_SETTLE_US);

	for (i = 0; i < GPON_DBG_GRP_NUM; i++)
		gpon_wr(gpon, GPON_DBG_GRP(i), GPON_DBG_GRP_ALL);

	gpon_rmw(gpon, GPON_DBG_DLY, GPON_DBG_DLY_FINE,
		 FIELD_PREP(GPON_DBG_DLY_FINE, GPON_FINE_DELAY_EN751221));
	gpon_rmw(gpon, GPON_IDLE_GEM_THLD, GPON_IDLE_GEM_THLD_MASK,
		 GPON_IDLE_GEM_THLD_EN751221);
	gpon_rmw(gpon, GPON_DYING_GASP_CTRL,
		 GPON_DYING_GASP_CTRL_COPIES | GPON_DYING_GASP_CTRL_HW_EN,
		 FIELD_PREP(GPON_DYING_GASP_CTRL_COPIES,
			    GPON_DYING_GASP_COPIES) |
		 GPON_DYING_GASP_CTRL_HW_EN);

	if (gpon_rr(gpon, GPON_MBI_STOP) & stop)
		return -EIO;

	ret = gpon_table_init(gpon, GPON_MIB_TBL_INIT);
	if (ret)
		return ret;

	ret = gpon_table_init(gpon, GPON_GPIDX_TBL_INIT);
	if (ret)
		return ret;

	econet_gpon_hw_activation_reset(gpon);

	return 0;
}

void econet_gpon_hw_stop(struct econet_gpon *gpon)
{
	u32 stop = GPON_MBI_STOP_TX | GPON_MBI_STOP_RX;

	gpon_rmw(gpon, GPON_MBI_STOP, stop, stop);
}

static void gpon_data_path_stop(struct econet_gpon *gpon)
{
	u32 stop = GPON_MPI_STOP_TX | GPON_MPI_STOP_RX;
	u32 done = GPON_MBI_STOP_DONE | GPON_MPI_STOP_DONE;
	u32 sts;

	econet_gpon_hw_stop(gpon);
	readl_poll_timeout(gpon->base + GPON_MBI_STOP, sts,
			   (sts & GPON_MBI_STOP_DONE) == GPON_MBI_STOP_DONE,
			   GPON_CMD_POLL_US, GPON_STOP_TIMEOUT_US);

	econet_pon_rx_set(gpon->irq, false);
	usleep_range(GPON_GDM_SETTLE_US, 2 * GPON_GDM_SETTLE_US);

	gpon_rmw(gpon, GPON_MBI_STOP, stop, stop);
	if (readl_poll_timeout(gpon->base + GPON_MBI_STOP, sts,
			       (sts & done) == done,
			       GPON_CMD_POLL_US, GPON_STOP_TIMEOUT_US))
		dev_dbg_ratelimited(gpon->dev,
				    "the data path did not stop: %08x\n", sts);
}

static int gpon_reset_pulse(struct econet_gpon *gpon)
{
	int phy_ret, ret;

	ret = reset_control_assert(gpon->rst);
	if (ret)
		return ret;

	phy_ret = phy_reset(gpon->phy);

	ret = reset_control_deassert(gpon->rst);
	if (ret)
		return ret;

	usleep_range(GPON_RST_SETTLE_US, 2 * GPON_RST_SETTLE_US);
	gpon_data_path_stop(gpon);
	econet_gpon_hw_irq_mask(gpon);

	return phy_ret;
}

int econet_gpon_hw_reset(struct econet_gpon *gpon)
{
	int ret;

	gpon_data_path_stop(gpon);

	disable_irq(gpon->irq);
	ret = gpon_reset_pulse(gpon);
	enable_irq(gpon->irq);

	econet_pon_rx_set(gpon->irq, true);

	return ret;
}

void econet_gpon_hw_serial_set(struct econet_gpon *gpon, const u8 *serial)
{
	gpon_wr(gpon, GPON_VENDOR_ID, get_unaligned_be32(serial));
	gpon_wr(gpon, GPON_VS_SN, get_unaligned_be32(serial + sizeof(u32)));
}

static bool gpon_burst_get(enum pon_ploam_state state,
			   enum phy_pon_gpon_burst *burst)
{
	switch (state) {
	case PON_PLOAM_STATE_O1:
	case PON_PLOAM_STATE_O2:
	case PON_PLOAM_STATE_O7:
		*burst = PHY_PON_GPON_BURST_OFF;
		return true;
	case PON_PLOAM_STATE_O3:
	case PON_PLOAM_STATE_O4:
		*burst = PHY_PON_GPON_BURST_PRERANGED;
		return true;
	case PON_PLOAM_STATE_O5:
		*burst = PHY_PON_GPON_BURST_RANGED;
		return true;
	default:
		return false;
	}
}

void econet_gpon_hw_state_set(struct econet_gpon *gpon,
			      enum pon_ploam_state state)
{
	enum phy_pon_gpon_burst burst;
	u32 fec = 0;

	if (state == PON_PLOAM_STATE_O5)
		fec = GPON_GBL_CFG_US_FEC_EN;

	gpon_rmw(gpon, GPON_GBL_CFG, GPON_GBL_CFG_US_FEC_EN, fec);

	if (gpon_burst_get(state, &burst))
		gpon_phy_check(gpon,
			       pon_phy_gpon_burst_set(gpon->phy, burst));

	gpon_wr(gpon, GPON_ACTIVATION_ST, gpon_state_code(state));
}

void econet_gpon_hw_tx_set(struct econet_gpon *gpon, bool on)
{
	int ret = pon_phy_tx_enable(gpon->phy, on);

	if (ret != -EOPNOTSUPP) {
		gpon_phy_check(gpon, ret);
		return;
	}

	gpon->tx_unsupported = true;
	dev_err(gpon->dev, "the PHY cannot transmit, the ONU stays in O2\n");
}

void econet_gpon_hw_onu_id_set(struct econet_gpon *gpon, u8 onu_id)
{
	gpon_wr(gpon, GPON_ONU_ID,
		GPON_ONU_ID_VALID | FIELD_PREP(GPON_ONU_ID_MASK, onu_id));
}

static void gpon_rx_delay_set(struct econet_gpon *gpon)
{
	u32 delay;

	gpon_wr(gpon, GPON_PROBE_CTRL, GPON_PROBE_CTRL_RX_DELAY);
	delay = FIELD_GET(GPON_PROBE_HIGH_RX_DELAY,
			  gpon_rr(gpon, GPON_PROBE_HIGH));
	delay /= GPON_RX_DELAY_DIVISOR;

	gpon_rmw(gpon, GPON_DBG_DLY,
		 GPON_DBG_DLY_RX_FIXED_SEL | GPON_DBG_DLY_RX_FIXED,
		 GPON_DBG_DLY_RX_FIXED_SEL |
		 FIELD_PREP(GPON_DBG_DLY_RX_FIXED, delay));
}

void econet_gpon_hw_overhead_set(struct econet_gpon *gpon,
				 const struct pon_gpon_ploam_overhead *msg)
{
	u32 delay = FIELD_PREP(GPON_PRE_ASSIGNED_DLY_TIME,
			       msg->preassigned_delay);
	struct phy_pon_gpon_overhead *overhead = &gpon->overhead;

	memset(overhead, 0, sizeof(*overhead));
	overhead->guard_bits = GPON_GUARD_BITS_EN751221;
	overhead->type1_bits = msg->type1_bits;
	overhead->type2_bits = msg->type2_bits;
	overhead->type3_pattern = msg->type3_pattern;
	memcpy(overhead->delimiter, msg->delimiter,
	       sizeof(overhead->delimiter));
	gpon_phy_check(gpon, pon_phy_gpon_overhead_set(gpon->phy, overhead));

	if (msg->use_delay)
		delay |= GPON_PRE_ASSIGNED_DLY_EN;

	gpon_wr(gpon, GPON_GUARD_BIT, GPON_GUARD_BITS_EN751221);
	gpon_wr(gpon, GPON_PRMBL_TYPE1_2,
		FIELD_PREP(GPON_PRMBL_TYPE1_BITS, msg->type1_bits) |
		FIELD_PREP(GPON_PRMBL_TYPE2_BITS, msg->type2_bits));
	gpon_rmw(gpon, GPON_PRMBL_TYPE3, GPON_PRMBL_TYPE3_EXT_EN, 0);
	gpon_wr(gpon, GPON_PRE_ASSIGNED_DLY, delay);

	gpon_rx_delay_set(gpon);
}

void econet_gpon_hw_burst_length_set(struct econet_gpon *gpon, u8 preranged,
				     u8 ranged)
{
	struct phy_pon_gpon_overhead *overhead = &gpon->overhead;

	overhead->type3_preranged = preranged;
	overhead->type3_ranged = ranged;
	overhead->extended = 1;
	gpon_phy_check(gpon, pon_phy_gpon_overhead_set(gpon->phy, overhead));

	gpon_wr(gpon, GPON_PRMBL_TYPE3,
		GPON_PRMBL_TYPE3_EXT_EN |
		FIELD_PREP(GPON_PRMBL_TYPE3_RANGED, ranged) |
		FIELD_PREP(GPON_PRMBL_TYPE3_PRERANGED, preranged));
}

static void gpon_eqd_write(struct econet_gpon *gpon)
{
	gpon_wr(gpon, GPON_EQD, gpon->byte_delay);
	gpon_phy_check(gpon,
		       pon_phy_gpon_bit_delay_set(gpon->phy, gpon->bit_delay));
}

void econet_gpon_hw_eqd_set(struct econet_gpon *gpon, u32 eqd)
{
	gpon->byte_delay = eqd & ~GPON_EQD_BIT_MASK;
	gpon->bit_delay = eqd & GPON_EQD_BIT_MASK;
	gpon_eqd_write(gpon);
}

static int gpon_eqd_step(u32 bytes, u32 sync, bool later)
{
	u32 rest = bytes & GPON_TX_SYNC_OFFSET_BYTES;
	int step = bytes - 2 * rest;
	bool wrap;

	if (later)
		wrap = sync + rest > GPON_TX_SYNC_OFFSET_BYTES;
	else
		wrap = sync < rest;

	if (wrap)
		step += GPON_EQD_SYNC_WRAP_BYTES;

	return step;
}

void econet_gpon_hw_eqd_adjust(struct econet_gpon *gpon, u32 from, u32 to)
{
	u32 bits, bytes, sync;

	if (from == to)
		return;

	sync = FIELD_GET(GPON_TX_SYNC_OFFSET_BYTES,
			 gpon_rr(gpon, GPON_TX_SYNC_OFFSET));

	if (to > from) {
		bits = to - from + gpon->bit_delay;
		bytes = bits / BITS_PER_BYTE;
		gpon->byte_delay += gpon_eqd_step(bytes, sync, true) *
				    BITS_PER_BYTE;
		gpon->bit_delay = bits % BITS_PER_BYTE;
	} else {
		bits = from - to;
		bytes = DIV_ROUND_UP(bits - min(bits, gpon->bit_delay),
				     BITS_PER_BYTE);
		gpon->byte_delay -= gpon_eqd_step(bytes, sync, false) *
				    BITS_PER_BYTE;
		gpon->bit_delay += bytes * BITS_PER_BYTE - bits;
	}

	gpon_eqd_write(gpon);
}

void econet_gpon_hw_key_load(struct econet_gpon *gpon, const u8 *key)
{
	unsigned int i, word;

	for (i = 0; i < GPON_AES_KEY_WORDS; i++) {
		word = GPON_AES_KEY_WORDS - 1 - i;
		gpon_wr(gpon, GPON_AES_SHADOW_KEY(i),
			get_unaligned_be32(key + word * sizeof(u32)));
	}

	gpon_wr(gpon, GPON_AES_CFG, 0);
}

void econet_gpon_hw_key_switch_set(struct econet_gpon *gpon, u32 superframe)
{
	gpon_wr(gpon, GPON_AES_CFG,
		FIELD_PREP(GPON_AES_CFG_SWITCH_TIME, superframe));
}

int econet_gpon_hw_omcc_set(struct econet_gpon *gpon, u16 port, bool on)
{
	u32 mask = GPON_OMCI_ID_VALID | GPON_OMCI_ID_PORT;
	u32 val = 0;

	if (on)
		val = GPON_OMCI_ID_VALID | FIELD_PREP(GPON_OMCI_ID_PORT, port);

	gpon_wr(gpon, GPON_OMCI_ID, val);
	if ((gpon_rr(gpon, GPON_OMCI_ID) & mask) != val)
		return -EIO;

	return 0;
}

static int gpon_gem_cmd(struct econet_gpon *gpon, u32 cmd)
{
	u32 sts;

	gpon_wr(gpon, GPON_GEM_PORT_CFG, cmd);
	udelay(GPON_CMD_SETTLE_US);

	return readl_poll_timeout(gpon->base + GPON_GEM_PORT_STS, sts,
				  sts & GPON_GEM_PORT_STS_DONE,
				  GPON_CMD_POLL_US, GPON_CMD_TIMEOUT_US);
}

static int gpon_gem_write(struct econet_gpon *gpon, u16 port, u32 cfg,
			  u32 want)
{
	u32 mask = GPON_GEM_PORT_STS_VALID | GPON_GEM_PORT_STS_ENCRYPT;
	u32 id = FIELD_PREP(GPON_GEM_PORT_CFG_ID, port);
	int ret;

	ret = gpon_gem_cmd(gpon, GPON_GEM_PORT_CFG_WRITE | cfg | id);
	if (ret)
		return ret;

	ret = gpon_gem_cmd(gpon, id);
	if (ret)
		return ret;

	if ((gpon_rr(gpon, GPON_GEM_PORT_STS) & mask) != want)
		return -EIO;

	return 0;
}

int econet_gpon_hw_gem_set(struct econet_gpon *gpon, u16 port, bool valid,
			   bool encrypted)
{
	unsigned int tries = GPON_CMD_TRIES;
	u32 want = 0;
	u32 cfg = 0;
	int ret;

	if (valid) {
		cfg |= GPON_GEM_PORT_CFG_VALID;
		want |= GPON_GEM_PORT_STS_VALID;
	}

	if (valid && encrypted) {
		cfg |= GPON_GEM_PORT_CFG_ENCRYPT;
		want |= GPON_GEM_PORT_STS_ENCRYPT;
	}

	do {
		ret = gpon_gem_write(gpon, port, cfg, want);
		if (!ret)
			return 0;

		usleep_range(GPON_CMD_POLL_US, 2 * GPON_CMD_POLL_US);
	} while (--tries);

	return ret;
}

static void gpon_tcont_direct_set(struct econet_gpon *gpon, unsigned int slot,
				  u16 alloc_id, bool valid)
{
	u32 mask = GPON_TCONT_EVEN_ID | GPON_TCONT_EVEN_VALID;
	u32 val = GPON_TCONT_EVEN_VALID |
		  FIELD_PREP(GPON_TCONT_EVEN_ID, alloc_id);

	if (slot & 1) {
		mask = GPON_TCONT_ODD_ID | GPON_TCONT_ODD_VALID;
		val = GPON_TCONT_ODD_VALID |
		      FIELD_PREP(GPON_TCONT_ODD_ID, alloc_id);
	}

	if (!valid)
		val = 0;

	gpon_rmw(gpon, GPON_TCONT_ID(slot / 2), mask, val);
}

int econet_gpon_hw_gem_base_set(struct econet_gpon *gpon, unsigned int block,
				u16 base)
{
	u32 sts;

	gpon_wr(gpon, GPON_GPIDX_CTRL,
		GPON_GPIDX_CTRL_WRITE |
		FIELD_PREP(GPON_GPIDX_CTRL_BLOCK, block) |
		FIELD_PREP(GPON_GPIDX_CTRL_COUNT, base));
	udelay(GPON_CMD_SETTLE_US);

	return readl_poll_timeout(gpon->base + GPON_GPIDX_STS, sts,
				  sts & GPON_GPIDX_STS_DONE,
				  GPON_CMD_POLL_US, GPON_CMD_TIMEOUT_US);
}

static int gpon_mib_take(struct econet_gpon *gpon, u16 port,
			 enum gpon_mib_type type, u64 *sum)
{
	u32 sts;
	int ret;

	gpon_wr(gpon, GPON_MIB_CTRL,
		GPON_MIB_CTRL_READ_CLEAR |
		FIELD_PREP(GPON_MIB_CTRL_TYPE, type) |
		FIELD_PREP(GPON_MIB_CTRL_PORT, port));
	udelay(GPON_CMD_SETTLE_US);

	ret = readl_poll_timeout(gpon->base + GPON_MIB_CTRL, sts,
				 sts & GPON_MIB_CTRL_DONE,
				 GPON_CMD_POLL_US, GPON_CMD_TIMEOUT_US);
	if (ret)
		return ret;

	*sum += (u64)gpon_rr(gpon, GPON_MIB_DATA_HIGH) << 32 |
		gpon_rr(gpon, GPON_MIB_DATA_LOW);

	return 0;
}

int econet_gpon_hw_gem_stats_take(struct econet_gpon *gpon, u16 port,
				  struct pon_gem_stats *stats)
{
	int ret;

	ret = gpon_mib_take(gpon, port, GPON_MIB_RX_FRAMES, &stats->rx_frames);
	if (ret)
		return ret;

	ret = gpon_mib_take(gpon, port, GPON_MIB_RX_BYTES, &stats->rx_bytes);
	if (ret)
		return ret;

	ret = gpon_mib_take(gpon, port, GPON_MIB_TX_FRAMES, &stats->tx_frames);
	if (ret)
		return ret;

	return gpon_mib_take(gpon, port, GPON_MIB_TX_BYTES, &stats->tx_bytes);
}

int econet_gpon_hw_tcont_set(struct econet_gpon *gpon, unsigned int slot,
			     u16 alloc_id, bool valid)
{
	u32 cmd, sts;

	if (slot < GPON_TCONT_DIRECT_SLOTS) {
		gpon_tcont_direct_set(gpon, slot, alloc_id, valid);
		return 0;
	}

	cmd = GPON_TCONT_CMD_EXEC |
	      FIELD_PREP(GPON_TCONT_CMD_INDEX, slot - GPON_TCONT_DIRECT_SLOTS);
	if (valid)
		cmd |= GPON_TCONT_CMD_VALID |
		       FIELD_PREP(GPON_TCONT_CMD_ID, alloc_id);

	gpon_wr(gpon, GPON_TCONT_CMD, cmd);

	return readl_poll_timeout(gpon->base + GPON_TCONT_CMD_STS, sts,
				  sts & GPON_TCONT_CMD_STS_DONE,
				  GPON_CMD_POLL_US, GPON_CMD_TIMEOUT_US);
}

int econet_gpon_hw_response_time_get(struct econet_gpon *gpon, u32 *ns)
{
	u64 bits = FIELD_GET(GPON_RSP_TIME_MASK, gpon_rr(gpon, GPON_RSP_TIME));

	bits *= GPON_RSP_TIME_UNIT_BITS;
	*ns = div_u64(bits * NSEC_PER_SEC, GPON_UPSTREAM_BIT_RATE);

	return 0;
}

static const u16 gpon_gtc_count_regs[] = {
	[ECONET_GPON_GTC_RX_FRAMES]		= GPON_RX_GTC_CNT,
	[ECONET_GPON_GTC_HEC_ONE_BIT]		= GPON_GEM_HEC_ONE_ERR_CNT,
	[ECONET_GPON_GTC_HEC_TWO_BITS]		= GPON_GEM_HEC_TWO_ERR_CNT,
	[ECONET_GPON_GTC_HEC_UNCORRECTABLE]	= GPON_GEM_HEC_UC_ERR_CNT,
};

u32 econet_gpon_hw_gtc_count_get(struct econet_gpon *gpon,
				 enum econet_gpon_gtc_id id)
{
	return gpon_rr(gpon, gpon_gtc_count_regs[id]);
}

bool econet_gpon_hw_upstream_fec_get(struct econet_gpon *gpon)
{
	return gpon_rr(gpon, GPON_DBG_MAC_SET) & GPON_DBG_MAC_SET_US_FEC;
}
