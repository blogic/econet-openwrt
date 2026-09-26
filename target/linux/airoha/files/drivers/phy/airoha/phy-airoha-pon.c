// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <kunit/static_stub.h>
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pcs/pcs.h>
#include <linux/pcs/pcs-airoha.h>
#include <linux/phy/phy.h>
#include <linux/phylink.h>
#include <linux/mfd/syscon.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <net/pon.h>

#include "phy-airoha-pon.h"

/**
 * DOC: Airoha AN7581 PON PHY
 *
 * The Airoha AN7581 PON PHY: the PON digital block, the optical module
 * controls and the PHY interrupt. The serdes belongs to the PCS driver and
 * is brought up through airoha_pcs_pon_enable().
 */

#define AIROHA_PON_PHY_DRV_NAME		"airoha-pon-phy"

/* A raw dump of the digital block, printed as absolute address and value.
 * Raw rather than a named subset: a named list cannot show a register we
 * did not know to name. That register is exactly what is being looked for.
 * Only the range known to be backed by registers, 0xa00 to 0xbcc.
 */
#define AIROHA_PON_PHY_DBG_FIRST	0xa00
#define AIROHA_PON_PHY_DBG_LAST	0xbd0

/**
 * airoha_pon_phy_read() - read a PHY register
 * @phy: the Airoha PON PHY
 * @win: the register window
 * @off: the offset within @win
 *
 * Context: Any context.
 * Return: the register value.
 */
static u32 airoha_pon_phy_read(struct airoha_pon_phy *phy,
			       enum airoha_pon_phy_win win, u32 off)
{
	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_phy_read, phy, win, off);

	return readl(phy->win[win] + off);
}

/**
 * airoha_pon_phy_write() - write a PHY register
 * @phy: the Airoha PON PHY
 * @win: the register window
 * @off: the offset within @win
 * @val: the value to write
 *
 * Context: Any context.
 */
static void airoha_pon_phy_write(struct airoha_pon_phy *phy,
				 enum airoha_pon_phy_win win, u32 off, u32 val)
{
	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_phy_write, phy, win, off, val);

	writel(val, phy->win[win] + off);
}

/**
 * airoha_pon_phy_rmw() - change the masked bits of a PHY register
 * @phy: the Airoha PON PHY
 * @win: the register window
 * @off: the offset within @win
 * @mask: the bits to change
 * @val: the new value of the bits in @mask
 *
 * Context: Any context. Takes @phy->lock.
 */
static void airoha_pon_phy_rmw(struct airoha_pon_phy *phy,
			       enum airoha_pon_phy_win win, u32 off, u32 mask,
			       u32 val)
{
	void __iomem *base = phy->win[win];
	unsigned long flags;
	u32 tmp;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_phy_rmw, phy, win, off, mask,
				   val);

	spin_lock_irqsave(&phy->lock, flags);
	tmp = readl(base + off);
	tmp = (tmp & ~mask) | (val & mask);
	writel(tmp, base + off);
	spin_unlock_irqrestore(&phy->lock, flags);
}

static int airoha_pon_phy_pma_rogue_arm(struct airoha_pon_phy *phy, bool on)
{
	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_phy_pma_rogue_arm, phy, on);

	return airoha_pcs_pon_rogue_arm(phy->pcs, on);
}

/**
 * airoha_pon_phy_rogue_arm() - arm or disarm the rogue ONU detector
 * @phy: the Airoha PON PHY
 * @on: arm when true
 *
 * The detector sits in the PMA, which the PCS driver owns; its interrupt
 * shares the PHY interrupt line. @rogue_armed is set before the PMA is
 * armed and cleared after it is disarmed, so that the interrupt handler
 * takes every report of an armed detector. A request the PCS refuses
 * leaves the detector as it was.
 *
 * Context: Any context.
 */
static void airoha_pon_phy_rogue_arm(struct airoha_pon_phy *phy, bool on)
{
	int ret;

	if (on)
		WRITE_ONCE(phy->rogue_armed, true);

	ret = airoha_pon_phy_pma_rogue_arm(phy, on);
	if (ret)
		WRITE_ONCE(phy->rogue_armed, !on);
	else if (!on)
		WRITE_ONCE(phy->rogue_armed, false);
}

/**
 * airoha_pon_phy_laser_apply() - drive the transmitter to what was asked
 * @phy: the Airoha PON PHY
 *
 * The transmitter is on when the MAC asked for it, the rogue ONU detector
 * has not fired and the system does not shut down. The detector is armed
 * again, its count and status cleared, every time the transmitter goes on,
 * as the vendor's phy_trans_power_switch() does: a reset of the PHY or of the
 * serdes between two requests may have cleared its enable. Drives the
 * transmitter disable line when the board has one.
 *
 * Context: Process context, may sleep. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_laser_apply(struct airoha_pon_phy *phy)
{
	bool on = phy->laser_on && !phy->rogue && !phy->shut_down;

	if (on)
		airoha_pon_phy_rogue_arm(phy, true);

	if (phy->tx_disable)
		gpiod_set_value_cansleep(phy->tx_disable, !on);
}

/**
 * airoha_pon_phy_laser() - turn the transmitter on or off as the MAC asks
 * @phy: the Airoha PON PHY
 * @on: transmit when true
 *
 * Records the request, so that airoha_pon_phy_laser_restore() can put it
 * back after a reset. Applies it with airoha_pon_phy_laser_apply().
 *
 * Context: Process context, may sleep. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_laser(struct airoha_pon_phy *phy, bool on)
{
	phy->laser_on = on;
	airoha_pon_phy_laser_apply(phy);
}

/**
 * airoha_pon_phy_laser_park() - turn the transmitter off for a reset
 * @phy: the Airoha PON PHY
 *
 * A reset takes the laser down whatever the activation core asked for, so
 * the two are separated. Park drives the line without touching what was
 * asked for; airoha_pon_phy_laser_restore() puts the line back to it.
 *
 * Context: Process context, may sleep.
 */
static void airoha_pon_phy_laser_park(struct airoha_pon_phy *phy)
{
	if (phy->tx_disable)
		gpiod_set_value_cansleep(phy->tx_disable, 1);
}

/**
 * airoha_pon_phy_laser_restore() - put the transmitter back after a reset
 * @phy: the Airoha PON PHY
 *
 * Drives the transmitter to what the MAC last asked for, through
 * airoha_pon_phy_laser_apply().
 *
 * Context: Process context, may sleep. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_laser_restore(struct airoha_pon_phy *phy)
{
	airoha_pon_phy_laser_apply(phy);
}

/**
 * airoha_pon_phy_rogue() - turn the transmitter off for a rogue ONU report
 * @phy: the Airoha PON PHY
 *
 * The PMA saw the transmit signal detect of the optical module asserted
 * for longer than a burst lasts: the transmitter emits outside its grants
 * and disturbs the upstream of the other ONUs of the tree (ITU-T G.9807.1
 * clause C.19.1). The interrupt handler masked the detector already.
 * Disarms it here too, takes the transmitter off and keeps it off through
 * @phy->rogue; logs the report once. The vendor driver does the same when
 * its detector is enabled. The hold ends with the next
 * airoha_pon_phy_mod_init() or the next power off of the PHY, see
 * struct airoha_pon_phy.
 *
 * Context: Process context, may sleep. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_rogue(struct airoha_pon_phy *phy)
{
	if (phy->rogue)
		return;

	WRITE_ONCE(phy->rogue, true);
	airoha_pon_phy_rogue_arm(phy, false);
	airoha_pon_phy_laser_apply(phy);

	dev_err(phy->dev,
		"rogue ONU: the transmitter emits outside its bursts, %s\n",
		phy->tx_disable ? "laser off" : "no line to stop it");
}

/**
 * airoha_pon_phy_rx_set() - enable or disable the downstream receiver
 * @phy: the Airoha PON PHY
 * @on: receive when true
 *
 * Context: Any context.
 */
static void airoha_pon_phy_rx_set(struct airoha_pon_phy *phy, bool on)
{
	airoha_pon_phy_rmw(phy, AIROHA_PON_PHY_WIN_RG1,
			   AIROHA_PON_PHY_REG_RX_SYNC_CTRL,
			   AIROHA_PON_PHY_RX_ENABLE,
			   on ? AIROHA_PON_PHY_RX_ENABLE : 0);
}

/**
 * airoha_pon_phy_los() - whether the optical module reports loss of signal
 * @phy: the Airoha PON PHY
 *
 * Reads the receive loss of signal line of the module as the PHY samples
 * it, after the active level of airoha,sfp-valid-level.
 *
 * Context: Any context.
 * Return: true while the module sees no light.
 */
static bool airoha_pon_phy_los(struct airoha_pon_phy *phy)
{
	u32 sfp = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
				      AIROHA_PON_PHY_REG_SFP_STA);

	return !!(sfp & AIROHA_PON_PHY_SFP_RX_LOS);
}

/**
 * airoha_pon_phy_plug_in() - run the serdes sequence for a fiber taken in
 * @phy: the Airoha PON PHY
 *
 * The fiber transitions alternate, so each one is refused unless the other
 * one ran last. The first plug in is the exception: it always runs. The eye
 * is set between its two halves because the vendor sweeps the receiver
 * there and keeps what it measures. The first plug in is spent when both
 * halves and the eye set succeed; a failure leaves it armed.
 * airoha_pon_phy_serdes_up() arms it again on every serdes enable.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, also when the transition is refused, or the errno of the PCS.
 */
static int airoha_pon_phy_plug_in(struct airoha_pon_phy *phy)
{
	int ret;

	if (phy->first_plug) {
		ret = airoha_pcs_pon_plug(phy->pcs,
					  AIROHA_PCS_PON_PLUG_FIRST_A);
		if (ret)
			return ret;

		ret = airoha_pcs_pon_eye_set(phy->pcs, phy->rx_gain,
					     phy->rx_peaking);
		if (ret)
			return ret;

		ret = airoha_pcs_pon_plug(phy->pcs,
					  AIROHA_PCS_PON_PLUG_FIRST_B);
		if (ret)
			return ret;

		phy->first_plug = false;
	} else {
		if (!phy->plug_in_armed)
			return 0;

		ret = airoha_pcs_pon_plug(phy->pcs, AIROHA_PCS_PON_PLUG_IN);
		if (ret)
			return ret;
	}

	phy->plug_out_armed = true;
	phy->plug_in_armed = false;

	return 0;
}

/**
 * airoha_pon_phy_plug_out() - run the serdes sequence for a fiber taken out
 * @phy: the Airoha PON PHY
 *
 * Refused unless a plug in ran last.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, also when the transition is refused, or the errno of the PCS.
 */
static int airoha_pon_phy_plug_out(struct airoha_pon_phy *phy)
{
	int ret;

	if (!phy->plug_out_armed)
		return 0;

	ret = airoha_pcs_pon_plug(phy->pcs, AIROHA_PCS_PON_PLUG_OUT);
	if (ret)
		return ret;

	phy->plug_out_armed = false;
	phy->plug_in_armed = true;

	return 0;
}

/**
 * airoha_pon_phy_rg1() - read a register of the digital block
 * @phy: the Airoha PON PHY
 * @off: the offset within the RG1 window
 *
 * Context: Any context.
 * Return: the register value.
 */
static u32 airoha_pon_phy_rg1(struct airoha_pon_phy *phy, u32 off)
{
	return airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1, off);
}

/**
 * airoha_pon_phy_fec_latches() - read the live downstream FEC counters
 * @phy: the Airoha PON PHY
 * @live: filled with what the hardware holds now
 *
 * The counters are those of the FEC PM history data ME, ITU-T G.988 clause
 * 9.2.9. What the register behind @live->seconds counts is not confirmed.
 *
 * Context: Any context.
 */
static void airoha_pon_phy_fec_latches(struct airoha_pon_phy *phy,
				       struct pon_fec_stats *live)
{
	live->corrected_bytes =
		airoha_pon_phy_rg1(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_BYTES);
	live->corrected_codewords =
		airoha_pon_phy_rg1(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_CW);
	live->uncorrectable_codewords =
		airoha_pon_phy_rg1(phy, AIROHA_PON_PHY_REG_FEC_UNCORRECTED_CW);
	live->total_codewords =
		airoha_pon_phy_rg1(phy, AIROHA_PON_PHY_REG_FEC_TOTAL_CW);
	live->seconds =
		airoha_pon_phy_rg1(phy, AIROHA_PON_PHY_REG_FEC_ERR_SECONDS);
}

/**
 * airoha_pon_phy_fec_delta() - what a FEC counter added above its base
 * @live: the value the hardware holds now
 * @base: the value of the counter that the total already holds
 *
 * A counter below @base restarted from 0 since @base was taken, so all of
 * @live is new. A counter that restarted and climbed past @base again
 * looks as if it had not restarted, so @base increments are lost. The
 * driver zeroes the base after each RST_N pulse of its own to avoid that,
 * see airoha_pon_phy_fec_base_zero().
 *
 * Context: Any context.
 * Return: the increments of the counter that the total does not hold yet.
 */
static u32 airoha_pon_phy_fec_delta(u32 live, u32 base)
{
	return live >= base ? live - base : live;
}

/**
 * airoha_pon_phy_fec_add() - add the new FEC increments to a total
 * @total: the counts to add to
 * @base: the value of each counter that @total already holds
 * @live: the live FEC counters
 *
 * The sums are 32 bits wide and wrap, as struct pon_fec_stats allows.
 *
 * Context: Any context.
 */
static void airoha_pon_phy_fec_add(struct pon_fec_stats *total,
				   const struct pon_fec_stats *base,
				   const struct pon_fec_stats *live)
{
	total->corrected_bytes +=
		airoha_pon_phy_fec_delta(live->corrected_bytes,
					 base->corrected_bytes);
	total->corrected_codewords +=
		airoha_pon_phy_fec_delta(live->corrected_codewords,
					 base->corrected_codewords);
	total->uncorrectable_codewords +=
		airoha_pon_phy_fec_delta(live->uncorrectable_codewords,
					 base->uncorrectable_codewords);
	total->total_codewords +=
		airoha_pon_phy_fec_delta(live->total_codewords,
					 base->total_codewords);
	total->seconds +=
		airoha_pon_phy_fec_delta(live->seconds, base->seconds);
}

/**
 * airoha_pon_phy_fec_base_zero() - the FEC counters restarted from 0
 * @phy: the Airoha PON PHY
 *
 * Called after the driver pulsed RST_N, which clears every FEC counter.
 * The total holds none of what the counters count from then on.
 *
 * Context: Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_fec_base_zero(struct airoha_pon_phy *phy)
{
	memset(&phy->fec_base, 0, sizeof(phy->fec_base));
}

/**
 * airoha_pon_phy_counters_reset() - clear the FEC counters
 * @phy: the Airoha PON PHY
 *
 * Pulses fec_decode_cnt_clr of PHY_PM_CNT_CLR, which clears the corrected
 * and uncorrectable codeword, the total codeword and the corrected byte
 * counters (the guide, chapter 27 PHY_PM_CNT_CLR, PDF p2652-2653). The bit
 * is RW, so it is written back to 0. The base of the four cleared counters
 * becomes 0. FEC_ERR_SECONDS has no clear and keeps its base. A caller that
 * must keep the FEC counts folds them first, see airoha_pon_phy_fec_fold().
 *
 * Context: Called with @phy->ops_lock held. Takes @phy->lock.
 */
static void airoha_pon_phy_counters_reset(struct airoha_pon_phy *phy)
{
	airoha_pon_phy_rmw(phy, AIROHA_PON_PHY_WIN_RG1,
			   AIROHA_PON_PHY_REG_PM_CNT_CLR,
			   AIROHA_PON_PHY_FEC_DECODE_CNT_CLR,
			   AIROHA_PON_PHY_FEC_DECODE_CNT_CLR);
	airoha_pon_phy_rmw(phy, AIROHA_PON_PHY_WIN_RG1,
			   AIROHA_PON_PHY_REG_PM_CNT_CLR,
			   AIROHA_PON_PHY_FEC_DECODE_CNT_CLR, 0);

	phy->fec_base.corrected_bytes = 0;
	phy->fec_base.corrected_codewords = 0;
	phy->fec_base.uncorrectable_codewords = 0;
	phy->fec_base.total_codewords = 0;
}

/**
 * airoha_pon_phy_fec_fold() - move the live FEC counters into the total
 * @phy: the Airoha PON PHY
 *
 * Adds what the live counters added above @phy->fec_base to @phy->fec,
 * takes the live counters as the new base and clears them. So the counts
 * survive a retrain, a hardware reset or a loss of the link, which clear
 * the hardware counters. A second fold adds only what the counters counted
 * since the first. This keeps the counters continuous as the
 * @pcs_get_fec_stats op of struct pon_pcs_ops requires.
 *
 * Context: Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_fec_fold(struct airoha_pon_phy *phy)
{
	struct pon_fec_stats live;

	airoha_pon_phy_fec_latches(phy, &live);
	airoha_pon_phy_fec_add(&phy->fec, &phy->fec_base, &live);
	phy->fec_base = live;
	airoha_pon_phy_counters_reset(phy);
}

/**
 * airoha_pon_phy_serdes_up() - bring the serdes up and take the fiber in
 * @phy: the Airoha PON PHY
 *
 * Arms the first plug in once the serdes is enabled, because a freshly
 * enabled serdes needs it. Then runs it. With no light the receiver is
 * trained and then parked, so that the transmitter is never left enabled
 * against a fiber nobody is listening on. The first plug in is then armed
 * again, so that the first light runs it in full through
 * airoha_pon_phy_retrain(), as the vendor's xpon_pma_mode_init() and
 * en7581_xgpon_phy_pma_reset() do. With light the receiver is left running
 * and given time to settle before the activation core looks at it. Applies
 * the transmit trim last.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, or the errno of the PCS.
 */
static int airoha_pon_phy_serdes_up(struct airoha_pon_phy *phy)
{
	int ret;

	ret = airoha_pcs_pon_enable(phy->pcs);
	if (ret)
		return ret;

	phy->first_plug = true;
	phy->plug_out_armed = true;
	phy->plug_in_armed = false;

	ret = airoha_pon_phy_plug_in(phy);
	if (ret)
		return ret;

	if (airoha_pon_phy_los(phy)) {
		usleep_range(AIROHA_PON_PHY_STEP_US,
			     2 * AIROHA_PON_PHY_STEP_US);
		ret = airoha_pon_phy_plug_out(phy);
		if (ret)
			return ret;
		phy->first_plug = true;
		usleep_range(AIROHA_PON_PHY_STEP_US,
			     2 * AIROHA_PON_PHY_STEP_US);
	} else {
		msleep(AIROHA_PON_PHY_SETTLE_MS);
	}

	return airoha_pcs_pon_trim(phy->pcs);
}

/**
 * airoha_pon_phy_retrain() - retrain the receiver against the light
 * @phy: the Airoha PON PHY
 *
 * Retrains the receiver with the digital block held in reset around it.
 * This is the serdes half only: it never touches the PON MAC, so it is safe
 * under a running activation engine. The vendor counterpart is
 * en7581_xgpon_phy_pma_reset().
 *
 * The fiber goes out first, because the transitions alternate: a plug in
 * other than the first is refused unless a plug out ran before it. While
 * the first plug in is armed, the retrain runs it in full, whether or not
 * the plug out ran. The laser is down across the whole of it and comes
 * back to what the activation core last asked for. The FEC counters are
 * folded before the reset clears them; their base restarts at 0 after it.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, or the errno of the plug in.
 */
static int airoha_pon_phy_retrain(struct airoha_pon_phy *phy)
{
	int ret;

	airoha_pon_phy_plug_out(phy);
	airoha_pon_phy_laser_park(phy);
	airoha_pon_phy_fec_fold(phy);

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_RST_N,
			     AIROHA_PON_PHY_RST_N_ASSERT);
	usleep_range(AIROHA_PON_PHY_STEP_US, 2 * AIROHA_PON_PHY_STEP_US);

	ret = airoha_pon_phy_plug_in(phy);
	usleep_range(AIROHA_PON_PHY_STEP_US, 2 * AIROHA_PON_PHY_STEP_US);

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_RST_N,
			     AIROHA_PON_PHY_RST_N_RELEASE);
	airoha_pon_phy_fec_base_zero(phy);
	usleep_range(AIROHA_PON_PHY_STEP_US, 2 * AIROHA_PON_PHY_STEP_US);

	airoha_pon_phy_rx_set(phy, true);
	airoha_pon_phy_laser_restore(phy);

	return ret;
}

/**
 * airoha_pon_phy_hw_reset() - take the PHY through its SCU reset
 * @phy: the Airoha PON PHY
 *
 * Takes the whole PHY through its system control unit reset. The serdes
 * clocks are gated first so that nothing is running when the reset lands.
 * The WAN mode is parked across it and put back afterward. The digital
 * block reset is pulsed last. The FEC counters are folded first; their
 * base restarts at 0 after the pulse. The sequence is the vendor's
 * en7581_xgpon_pon_phy_reset().
 *
 * Clears @initialized before the first SCU access. The next
 * airoha_pon_phy_mod_init() then runs in full. @reset_failed stays set
 * until the reset completes. After a failure at any step
 * airoha_pon_phy_poll() leaves the link alone. A failure after the digital
 * clock is gated still puts the WAN mode back and skips the digital block
 * reset pulse. A failure to clear TOP_RST leaves the PHY in its SCU reset.
 * Only airoha_pcs_pon_dig_clk_off() writes PON_CK_SET; whether the SCU
 * reset or airoha_pon_phy_mod_init() ungates the digital clock again is not
 * known.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, or the errno of the PCS or of the SCU access.
 */
static int airoha_pon_phy_hw_reset(struct airoha_pon_phy *phy)
{
	unsigned int wan;
	int ret, err;

	if (phy->initialized)
		airoha_pon_phy_fec_fold(phy);

	WRITE_ONCE(phy->initialized, false);
	phy->reset_failed = true;

	ret = regmap_read(phy->scu, AIROHA_PON_PHY_SCU_WAN_CONF, &wan);
	if (ret)
		return ret;

	ret = airoha_pcs_pon_dig_clk_off(phy->pcs);
	if (ret)
		return ret;

	ret = regmap_update_bits(phy->scu, AIROHA_PON_PHY_SCU_WAN_CONF,
				 AIROHA_PON_PHY_SCU_WAN_MODE,
				 FIELD_PREP(AIROHA_PON_PHY_SCU_WAN_MODE,
					    AIROHA_PON_PHY_SCU_WAN_MODE_RESET));
	if (ret)
		goto restore_wan;

	ret = airoha_pcs_pon_ana_clk_off(phy->pcs);
	if (ret)
		goto restore_wan;

	ret = regmap_set_bits(phy->scu, AIROHA_PON_PHY_SCU_RST_CFG,
			      AIROHA_PON_PHY_SCU_TOP_RST);
	if (ret)
		goto restore_wan;
	udelay(AIROHA_PON_PHY_RST_PULSE_US);
	ret = regmap_clear_bits(phy->scu, AIROHA_PON_PHY_SCU_RST_CFG,
				AIROHA_PON_PHY_SCU_TOP_RST);

restore_wan:
	err = regmap_write(phy->scu, AIROHA_PON_PHY_SCU_WAN_CONF, wan);
	ret = ret ?: err;
	if (ret)
		return ret;

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_RST_N,
			     AIROHA_PON_PHY_RST_N_ASSERT);
	udelay(AIROHA_PON_PHY_RST_PULSE_US);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_RST_N,
			     AIROHA_PON_PHY_RST_N_RELEASE);
	airoha_pon_phy_fec_base_zero(phy);

	phy->reset_failed = false;

	return 0;
}

/**
 * airoha_pon_phy_int_clear() - drop every pending PHY interrupt
 * @phy: the Airoha PON PHY
 *
 * Clears whatever the PHY latched while nobody was listening, in the
 * hardware and in @phy->irq_status.
 *
 * Context: Any context. Takes @phy->lock.
 */
static void airoha_pon_phy_int_clear(struct airoha_pon_phy *phy)
{
	u32 status = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
					 AIROHA_PON_PHY_REG_INT_STA);
	unsigned long flags;

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_STA, status);

	spin_lock_irqsave(&phy->lock, flags);
	phy->irq_status = 0;
	spin_unlock_irqrestore(&phy->lock, flags);
}

/**
 * airoha_pon_phy_optics_signals() - program how the module lines are read
 * @phy: the Airoha PON PHY
 *
 * Tells the PHY and the PMA how to read the optical module's status lines.
 * airoha,sfp-valid-level sets the active level of each line in
 * SFP_VLD_LEVEL. Its bit 0 decides whether the driver reads light or a loss
 * on the receive loss of signal line. airoha,pma-signal-cfg writes the
 * PMA's XPON_SETTING_0 and XPON_SETTING_1, the invert and deglitch
 * controls of the same lines. The values this board uses equal the reset
 * values of the two registers. A reset after this point silently undoes
 * the setting, so a level that reads back different is logged. The vendor
 * counterpart is the XGS-PON case of en7581_set_trans_setting().
 *
 * Context: Process context. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_optics_signals(struct airoha_pon_phy *phy)
{
	u32 val;

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_SFP_VLD_LEVEL,
			     phy->sfp_vld_level);

	airoha_pcs_pon_signal_cfg(phy->pcs, phy->pma_signal_cfg[0],
				  phy->pma_signal_cfg[1]);

	val = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
				  AIROHA_PON_PHY_REG_SFP_VLD_LEVEL);
	if (val != phy->sfp_vld_level)
		dev_warn(phy->dev,
			 "signal level did not stick, wrote 0x%08x read 0x%08x\n",
			 phy->sfp_vld_level, val);
}

/**
 * airoha_pon_phy_board_init() - apply the one-time board settings
 * @phy: the Airoha PON PHY
 *
 * The board settings the PHY needs once: the pins in PON mode; the register
 * bus reachable after a software reset; the transceiver power pin off the
 * LED function. The vendor counterpart is the start of
 * en7581_xgpon_phy_dev_init().
 *
 * Context: Process context. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_board_init(struct airoha_pon_phy *phy)
{
	regmap_update_bits(phy->chip_scu, AIROHA_PON_PHY_CHIP_SCU_IOMUX_CTRL_3,
			   AIROHA_PON_PHY_CHIP_SCU_GPIO_PON_MODE,
			   AIROHA_PON_PHY_CHIP_SCU_GPIO_PON_MODE);

	regmap_update_bits(phy->scu, AIROHA_PON_PHY_SCU_RST_ACC_CHK_BMAP,
			   AIROHA_PON_PHY_SCU_PBUS_CTRL_DISABLE, 0);

	regmap_update_bits(phy->scu, AIROHA_PON_PHY_SCU_SSR,
			   AIROHA_PON_PHY_SCU_LED1_MODE, 0);
}

/**
 * airoha_pon_phy_mod_init() - make the PHY ready for the activation core
 * @phy: the Airoha PON PHY
 *
 * Everything the PHY needs before the activation core may start it: the
 * board; how to read the module; the serdes; a receiver enabled on cleared
 * counters. The signal levels come first because the serdes
 * bring-up reads the loss of signal line to decide what to do with the
 * fiber. With no light the first plug in stays armed for the first light.
 * Runs once per hardware reset: it is skipped once it succeeded, because a
 * second run would enable the serdes again and run the first plug in again,
 * under a link that may be up. Only airoha_pon_phy_hw_reset() clears
 * @initialized. When the last airoha_pon_phy_hw_reset() failed, runs it
 * again first. A success ends the hold a rogue ONU report put on the
 * transmitter, as the vendor's pon_phy_mod_init() sets its transmit power
 * flag again. The vendor counterpart is pon_phy_mod_init().
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, or the errno of the hardware reset or of the serdes bring-up.
 */
static int airoha_pon_phy_mod_init(struct airoha_pon_phy *phy)
{
	int ret;

	if (phy->initialized)
		return 0;

	if (phy->reset_failed) {
		ret = airoha_pon_phy_hw_reset(phy);
		if (ret)
			return ret;
	}

	airoha_pon_phy_board_init(phy);
	airoha_pon_phy_optics_signals(phy);

	ret = airoha_pon_phy_serdes_up(phy);
	if (ret)
		return ret;

	airoha_pon_phy_rx_set(phy, true);
	airoha_pon_phy_counters_reset(phy);

	WRITE_ONCE(phy->rogue, false);
	WRITE_ONCE(phy->initialized, true);

	return 0;
}

/**
 * airoha_pon_phy_from() - the driver state of a generic PHY
 * @gphy: the generic PHY
 *
 * Return: the Airoha PON PHY behind @gphy.
 */
static struct airoha_pon_phy *airoha_pon_phy_from(struct phy *gphy)
{
	return phy_get_drvdata(gphy);
}

/**
 * airoha_pon_phy_pattern() - split a burst profile pattern into two words
 * @pattern: the eight pattern bytes, most significant first
 * @hi: set to the first four bytes as a big-endian word
 * @lo: set to the last four bytes as a big-endian word
 */
static void airoha_pon_phy_pattern(const u8 *pattern, u32 *hi, u32 *lo)
{
	*hi = get_unaligned_be32(pattern);
	*lo = get_unaligned_be32(pattern + 4);
}

/**
 * airoha_pon_phy_burst_profile_apply() - program one upstream burst profile
 * @phy: the Airoha PON PHY
 * @profile: the profile the OLT assigned
 *
 * Writes the preamble, the delimiter, the upstream FEC indication and the
 * PSBu lengths and repeat count of one profile index. See ITU-T G.9807.1
 * clause C.11.3.3.1 and Table C.11.4; clause C.10.1.2.1 defines the PSBu.
 * The PSBu fields take a delimiter of 0 to 8 bytes and a preamble of 1 to 8
 * bytes (the guide, chapter 27 PSBU_INFO1); a profile with other lengths is
 * refused before anything is written.
 *
 * Context: Called with @phy->ops_lock held.
 * Return: 0, -EINVAL when the profile index is out of range, or -ERANGE for
 * a delimiter or preamble length the PSBu fields cannot hold.
 */
static int
airoha_pon_phy_burst_profile_apply(struct airoha_pon_phy *phy,
				   const struct phy_pon_burst_profile *profile)
{
	u32 hi, lo, psbu;
	u8 index;

	index = profile->index;
	if (index >= AIROHA_PON_PHY_BURST_PROFILES)
		return -EINVAL;

	if (profile->delimiter_len > PHY_PON_BURST_PATTERN_LEN ||
	    profile->preamble_len < AIROHA_PON_PHY_PREAMBLE_LEN_MIN ||
	    profile->preamble_len > PHY_PON_BURST_PATTERN_LEN)
		return -ERANGE;

	airoha_pon_phy_pattern(profile->preamble, &hi, &lo);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_PREAMBLE_HI(index), hi);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_PREAMBLE_LO(index), lo);

	airoha_pon_phy_pattern(profile->delimiter, &hi, &lo);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_DELIMITER_HI(index), hi);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_DELIMITER_LO(index), lo);

	airoha_pon_phy_rmw(phy, AIROHA_PON_PHY_WIN_RG1,
			   AIROHA_PON_PHY_REG_TX_FEC_EN,
			   AIROHA_PON_PHY_TX_FEC_EN(index),
			   profile->fec ? AIROHA_PON_PHY_TX_FEC_EN(index) : 0);

	psbu = FIELD_PREP(AIROHA_PON_PHY_PSBU_DELIMITER_LEN,
			  profile->delimiter_len) |
	       FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_LEN,
			  profile->preamble_len) |
	       FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_REPEAT,
			  profile->preamble_repeat);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_PSBU_INFO(index), psbu);

	return 0;
}

/**
 * airoha_pon_phy_synced() - whether the receiver has downstream sync
 * @phy: the Airoha PON PHY
 *
 * The optical module sees light. The downstream synchronization state
 * machine is in the Sync or Re-Sync state of ITU-T G.9807.1 clause
 * C.10.1.1.3, which is where LODS is not declared (Table C.14.3).
 *
 * Context: Any context.
 * Return: true while both hold.
 */
static bool airoha_pon_phy_synced(struct airoha_pon_phy *phy)
{
	u32 sfp, sync;

	sfp = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
				  AIROHA_PON_PHY_REG_SFP_STA);
	if (sfp & AIROHA_PON_PHY_SFP_RX_LOS)
		return false;

	sync = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
				   AIROHA_PON_PHY_REG_RX_SYNC_ST);

	return !!(sync & AIROHA_PON_PHY_RX_IN_SYNC);
}

/**
 * airoha_pon_phy_ds_fec_apply() - select the downstream FEC decoding mode
 * @phy: the Airoha PON PHY
 * @mode: force on, force off, or follow the OLT
 *
 * Writes the FEC bits 6, 5, 4 and 1 of DBG_CTRL; phy-airoha-pon.h quotes
 * the guide text of each bit. On sets force off and clears the other three
 * bits. Off clears all four. Following the OLT sets force off, XG OC enable
 * and the OC reference, which the guide describes as "xgspon rx fec refer
 * to oc". The OC is the operation control body with its DS FEC flag, ITU-T
 * G.9807.1 clause C.10.1.1.1.3. XGS-PON takes the decoding mode from the
 * operation control body, which is what following the OLT means here. For
 * XGS-PON the OLT keeps downstream FEC on (clause C.10.1.3.1.2). Every
 * mode clears force enable, so the debug override of the FEC switch stays
 * off. On and Off clear XG OC enable, of
 * which the guide says "0: disable FEC for xgpon mode"; whether that holds
 * in XGS-PON mode is not known. That On runs the decoder and Off stops it
 * is our reading of force off, bit 4. The guide says of the OC reference
 * clear "xgspon rx fec not refer to oc,and rx fec on", so Off may leave the
 * decoder running; no board test checked what Off does.
 * Records @mode so that airoha_pon_phy_full_reset() can apply it again.
 *
 * Context: Called with @phy->ops_lock held.
 * Return: 0, or -EINVAL for an unknown @mode.
 */
static int airoha_pon_phy_ds_fec_apply(struct airoha_pon_phy *phy,
				       enum phy_pon_fec mode)
{
	u32 mask, val;

	mask = AIROHA_PON_PHY_DBG_RX_FEC_FORCE_EN |
	       AIROHA_PON_PHY_DBG_XG_OC_EN |
	       AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF |
	       AIROHA_PON_PHY_DBG_RX_FEC_OC_REF_EN;

	switch (mode) {
	case PHY_PON_FEC_ON:
		val = AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF;
		break;
	case PHY_PON_FEC_OFF:
		val = 0;
		break;
	case PHY_PON_FEC_AUTO:
		val = AIROHA_PON_PHY_DBG_XG_OC_EN |
		      AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF |
		      AIROHA_PON_PHY_DBG_RX_FEC_OC_REF_EN;
		break;
	default:
		return -EINVAL;
	}

	airoha_pon_phy_rmw(phy, AIROHA_PON_PHY_WIN_RG1,
			   AIROHA_PON_PHY_REG_DBG_CTRL, mask, val);

	phy->ds_fec = mode;

	return 0;
}

/**
 * airoha_pon_phy_full_reset() - reset a running PHY and bring it back
 * @phy: the Airoha PON PHY
 *
 * The activation core asks for this when it wants the PHY taken all the way
 * down and back. The laser is parked and the interrupt masked across the
 * reset. The reset takes the downstream FEC mode, the interrupt sources and
 * the transmitter with it. None of the three comes back on its own, so the
 * mode, the downstream FEC mode, the interrupt sources and the laser are
 * restored after it. The reset clears the interrupt edges the receiver
 * raised meanwhile, so the poll looks at the link
 * AIROHA_PON_PHY_POLL_RETRAINED_MS after a successful reset; that is below
 * AIROHA_PON_PHY_POLL_RETRAIN_MIN_MS, so the poll does not retrain on top
 * of the bring-up. Reports the loss itself once the link is gone. A
 * failed airoha_pon_phy_hw_reset() or airoha_pon_phy_mod_init() leaves the
 * PHY parked with the error logged: the laser off, the interrupt masked,
 * the link unknown and the loss reported. The vendor counterpart is the
 * PON_SET_PHY_SCU_RST case of en7581_xgpon_phy_set_api_dispatch().
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 * Return: 0, or the errno of the reset or of airoha_pon_phy_mod_init().
 */
static int airoha_pon_phy_full_reset(struct airoha_pon_phy *phy)
{
	int ret;

	airoha_pon_phy_laser_park(phy);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_EN, 0);
	phy->link = AIROHA_PON_PHY_LINK_UNKNOWN;

	ret = airoha_pon_phy_hw_reset(phy);
	if (!ret)
		ret = airoha_pon_phy_mod_init(phy);
	if (ret) {
		dev_err(phy->dev, "reset failed, PHY parked: %pe\n",
			ERR_PTR(ret));
		goto out;
	}

	airoha_pon_phy_ds_fec_apply(phy, phy->ds_fec);

	airoha_pon_phy_int_clear(phy);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_EN,
			     AIROHA_PON_PHY_INT_LINK_SET);

	airoha_pon_phy_laser_restore(phy);

	phy->poll_ms = AIROHA_PON_PHY_POLL_RETRAINED_MS;
	mod_delayed_work(system_percpu_wq, &phy->poll,
			 msecs_to_jiffies(AIROHA_PON_PHY_POLL_RETRAINED_MS));

out:
	pon_pcs_change(&phy->pon_pcs, false);
	return ret;
}

/**
 * airoha_pon_phy_op_reset() - the reset op of the generic PHY
 * @gphy: the generic PHY
 *
 * A running PHY is reset and brought back with airoha_pon_phy_full_reset().
 * A parked PHY only goes through airoha_pon_phy_hw_reset(); the mode set
 * that follows brings it up.
 *
 * Context: Process context, sleeps. Takes @phy->ops_lock.
 * Return: 0, or the errno of the reset.
 */
static int airoha_pon_phy_op_reset(struct phy *gphy)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from(gphy);
	int ret;

	mutex_lock(&phy->ops_lock);
	if (phy->running)
		ret = airoha_pon_phy_full_reset(phy);
	else
		ret = airoha_pon_phy_hw_reset(phy);
	mutex_unlock(&phy->ops_lock);

	return ret;
}

/**
 * airoha_pon_phy_op_configure() - the configure op of the generic PHY
 * @gphy: the generic PHY
 * @opts: the PON options; only the members whose set flag is up apply
 *
 * Applies the receiver enable, the downstream FEC mode, one burst profile
 * and the transmitter enable, in that order. A failed FEC mode skips the
 * burst profile; the receiver and the transmitter apply regardless.
 *
 * Context: Process context, may sleep. Takes @phy->ops_lock.
 * Return: 0, -EINVAL for an unknown FEC mode or burst profile index, or
 * -ERANGE for a burst profile length the PSBu fields cannot hold.
 */
static int airoha_pon_phy_op_configure(struct phy *gphy,
				       union phy_configure_opts *opts)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from(gphy);
	const struct phy_configure_opts_pon *pon = &opts->pon;
	int ret = 0;

	mutex_lock(&phy->ops_lock);

	if (pon->set_rx_enable)
		airoha_pon_phy_rx_set(phy, pon->rx_enable);

	if (pon->set_ds_fec)
		ret = airoha_pon_phy_ds_fec_apply(phy, pon->ds_fec);

	if (!ret && pon->set_burst_profile)
		ret = airoha_pon_phy_burst_profile_apply(phy,
							 &pon->burst_profile);

	if (pon->set_tx_enable)
		airoha_pon_phy_laser(phy, pon->tx_enable);

	mutex_unlock(&phy->ops_lock);

	return ret;
}

/**
 * airoha_pon_phy_op_power_on() - the power_on op of the generic PHY
 * @gphy: the generic PHY
 *
 * Runs the PHY. The interrupt is claimed at probe, so this only clears
 * what is pending, unmasks the sources and runs the poll at once.
 *
 * It also forgets the link the poll last saw. The no-repeat rule of the
 * poll means a link already marked ready reports nothing while it stays
 * synced. So a PHY that is stopped and started again over an unbroken
 * fiber would never report ready a second time. The consumer clears its
 * own idea of the link when it parks one; it would then wait for a report
 * that could not arrive.
 *
 * Context: Process context. Takes @phy->ops_lock.
 * Return: 0.
 */
static int airoha_pon_phy_op_power_on(struct phy *gphy)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from(gphy);

	mutex_lock(&phy->ops_lock);

	airoha_pon_phy_int_clear(phy);

	phy->link = AIROHA_PON_PHY_LINK_UNKNOWN;
	phy->poll_ms = AIROHA_PON_PHY_POLL_READY_MS;

	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_EN,
			     AIROHA_PON_PHY_INT_LINK_SET);
	WRITE_ONCE(phy->running, true);

	mutex_unlock(&phy->ops_lock);

	mod_delayed_work(system_percpu_wq, &phy->poll, 0);

	return 0;
}

/**
 * airoha_pon_phy_op_power_off() - the power_off op of the generic PHY
 * @gphy: the generic PHY
 *
 * Parks the PHY: masks the interrupt and stops the poll. The poll is
 * canceled outside the lock it takes itself. The MAC powers the PHY off
 * when the operator disables the link, so a rogue ONU hold ends here, a
 * report still pending with it: the next power on starts with the
 * transmitter under the MAC's control and the detector armed again when
 * the transmitter goes on.
 *
 * Context: Process context, sleeps. Takes @phy->ops_lock and @phy->lock.
 * Return: 0.
 */
static int airoha_pon_phy_op_power_off(struct phy *gphy)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from(gphy);
	unsigned long flags;

	mutex_lock(&phy->ops_lock);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_EN, 0);
	WRITE_ONCE(phy->running, false);
	mutex_unlock(&phy->ops_lock);

	cancel_delayed_work_sync(&phy->poll);

	mutex_lock(&phy->ops_lock);
	spin_lock_irqsave(&phy->lock, flags);
	phy->rogue_pending = false;
	spin_unlock_irqrestore(&phy->lock, flags);
	WRITE_ONCE(phy->rogue, false);
	mutex_unlock(&phy->ops_lock);

	return 0;
}

/**
 * airoha_pon_phy_op_set_mode() - the set_mode op of the generic PHY
 * @gphy: the generic PHY
 * @mode: the PHY mode, PHY_MODE_PON only
 * @submode: the PON mode, enum pon_mode
 *
 * Selects the operating mode. The PHY runs XGS-PON only, so this applies
 * the one-time board settings and brings the serdes and the receiver up
 * through airoha_pon_phy_mod_init().
 *
 * Context: Process context, sleeps. Takes @phy->ops_lock.
 * Return: 0, -EOPNOTSUPP for any mode but XGS-PON, or the errno of
 * airoha_pon_phy_mod_init().
 */
static int airoha_pon_phy_op_set_mode(struct phy *gphy, enum phy_mode mode,
				      int submode)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from(gphy);
	int ret;

	if (mode != PHY_MODE_PON || submode != PON_MODE_XGS_PON)
		return -EOPNOTSUPP;

	mutex_lock(&phy->ops_lock);
	ret = airoha_pon_phy_mod_init(phy);
	mutex_unlock(&phy->ops_lock);

	return ret;
}

/**
 * airoha_pon_phy_fec_read() - the continuous downstream FEC counters
 * @phy: the Airoha PON PHY
 * @fec: filled with the folded total plus the live increments
 *
 * Each counter wraps at 32 bits and goes back only then, as struct
 * pon_fec_stats requires. See ITU-T G.988 clause 9.2.9.
 *
 * Context: Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_fec_read(struct airoha_pon_phy *phy,
				    struct pon_fec_stats *fec)
{
	struct pon_fec_stats live;

	airoha_pon_phy_fec_latches(phy, &live);
	*fec = phy->fec;
	airoha_pon_phy_fec_add(fec, &phy->fec_base, &live);
}

/**
 * airoha_pon_phy_from_pcs() - the driver state of a PON PCS
 * @pcs: the PON PCS
 *
 * Return: the Airoha PON PHY that embeds @pcs.
 */
static struct airoha_pon_phy *airoha_pon_phy_from_pcs(struct pon_pcs *pcs)
{
	return container_of(pcs, struct airoha_pon_phy, pon_pcs);
}

/**
 * airoha_pon_phy_pcs_get_state() - the @pcs_get_state op of the PON PCS
 * @pcs: the PON PCS
 * @state: filled with the light and the downstream sync
 *
 * Reads SFP_STA and DBG_RX_SYNC_ST, as airoha_pon_phy_los() and
 * airoha_pon_phy_synced() do. Until airoha_pon_phy_mod_init() succeeded
 * since the last hardware reset the serdes is not known to be up and the
 * digital block clock may be gated, so the state reads as no light and no
 * sync, whatever the two registers hold.
 *
 * Context: Any context. Does not sleep and takes no lock.
 * Return: 0.
 */
static int airoha_pon_phy_pcs_get_state(struct pon_pcs *pcs,
					struct pon_pcs_state *state)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from_pcs(pcs);

	if (!READ_ONCE(phy->initialized)) {
		state->signal = false;
		state->sync = false;
		return 0;
	}

	state->signal = !airoha_pon_phy_los(phy);
	state->sync = airoha_pon_phy_synced(phy);

	return 0;
}

/**
 * airoha_pon_phy_pcs_get_fec_stats() - the @pcs_get_fec_stats op of the PON
 *					PCS
 * @pcs: the PON PCS
 * @fec: filled with the downstream FEC counters
 *
 * Context: Process context, sleeps. Takes @phy->ops_lock.
 * Return: 0.
 */
static int airoha_pon_phy_pcs_get_fec_stats(struct pon_pcs *pcs,
					    struct pon_fec_stats *fec)
{
	struct airoha_pon_phy *phy = airoha_pon_phy_from_pcs(pcs);

	mutex_lock(&phy->ops_lock);
	airoha_pon_phy_fec_read(phy, fec);
	mutex_unlock(&phy->ops_lock);

	return 0;
}

static const struct phy_ops airoha_pon_phy_ops = {
	.power_on	= airoha_pon_phy_op_power_on,
	.power_off	= airoha_pon_phy_op_power_off,
	.set_mode	= airoha_pon_phy_op_set_mode,
	.configure	= airoha_pon_phy_op_configure,
	.reset		= airoha_pon_phy_op_reset,
	.owner		= THIS_MODULE,
};

static const struct pon_pcs_ops airoha_pon_phy_pcs_ops = {
	.pcs_get_state		= airoha_pon_phy_pcs_get_state,
	.pcs_get_fec_stats	= airoha_pon_phy_pcs_get_fec_stats,
};

/**
 * airoha_pon_phy_regs_show() - print the debugfs register dump
 * @seq: the seq_file of the regs file
 * @unused: not used
 *
 * Prints the link state the poll last saw and whether a rogue ONU report
 * holds the transmitter off, then every register of the digital block from
 * 0xa00 to 0xbcc. Safe on a running PHY.
 *
 * Context: Process context. Takes no lock.
 * Return: 0.
 */
static int airoha_pon_phy_regs_show(struct seq_file *seq, void *unused)
{
	struct airoha_pon_phy *phy = seq->private;
	unsigned int off;

	seq_printf(seq, "# link %s, running %s, synced %s, rogue %s\n",
		   phy->link == AIROHA_PON_PHY_LINK_READY ? "ready" :
		   phy->link == AIROHA_PON_PHY_LINK_LOS ? "los" : "unknown",
		   READ_ONCE(phy->running) ? "yes" : "no",
		   airoha_pon_phy_synced(phy) ? "yes" : "no",
		   READ_ONCE(phy->rogue) ? "yes" : "no");

	for (off = AIROHA_PON_PHY_DBG_FIRST; off < AIROHA_PON_PHY_DBG_LAST;
	     off += 4)
		seq_printf(seq, "%pa 0x%08x\n",
			   &(resource_size_t){
				phy->win_phys[AIROHA_PON_PHY_WIN_RG1] + off },
			   airoha_pon_phy_rg1(phy, off));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(airoha_pon_phy_regs);

/**
 * airoha_pon_phy_link_lost() - the receiver lost the light
 * @phy: the Airoha PON PHY
 *
 * Reports the loss to the PON core first, then folds the FEC counters,
 * takes the fiber out and parks the receiver. The core latches the loss, so
 * the report cannot be lost when the level reads in sync again before the
 * core looks.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_link_lost(struct airoha_pon_phy *phy)
{
	pon_pcs_change(&phy->pon_pcs, false);
	airoha_pon_phy_fec_fold(phy);
	airoha_pon_phy_plug_out(phy);
	airoha_pon_phy_rx_set(phy, false);
	phy->link = AIROHA_PON_PHY_LINK_LOS;
}

/**
 * airoha_pon_phy_frame_lost() - the receiver lost the framing
 * @phy: the Airoha PON PHY
 * @lof: an interrupt reported loss of frame; the state goes to unknown
 *	 rather than to loss of signal
 *
 * Folds the FEC counters and reports the loss to the PON core. The light
 * is still there, so the receiver stays enabled and the fiber stays in; the
 * receiver finds the framing again on its own.
 *
 * Context: Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_frame_lost(struct airoha_pon_phy *phy, bool lof)
{
	airoha_pon_phy_fec_fold(phy);
	phy->link = lof ? AIROHA_PON_PHY_LINK_UNKNOWN : AIROHA_PON_PHY_LINK_LOS;
	pon_pcs_change(&phy->pon_pcs, false);
}

/**
 * airoha_pon_phy_link_up() - the receiver gained downstream sync
 * @phy: the Airoha PON PHY
 *
 * Context: Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_link_up(struct airoha_pon_phy *phy)
{
	phy->link = AIROHA_PON_PHY_LINK_READY;
	pon_pcs_change(&phy->pon_pcs, true);
}

/**
 * airoha_pon_phy_light_back() - retrain once for returning light
 * @phy: the Airoha PON PHY
 *
 * Waits AIROHA_PON_PHY_RETRAIN_PRE_US, retrains, waits
 * AIROHA_PON_PHY_RETRAIN_POST_US and brings the next poll forward to
 * AIROHA_PON_PHY_POLL_RETRAINED_MS, as the vendor's RX_RDY case of
 * en7581_xgpon_phy_isr() does.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_light_back(struct airoha_pon_phy *phy)
{
	usleep_range(AIROHA_PON_PHY_RETRAIN_PRE_US,
		     AIROHA_PON_PHY_RETRAIN_PRE_US + 1000);
	airoha_pon_phy_retrain(phy);
	usleep_range(AIROHA_PON_PHY_RETRAIN_POST_US,
		     AIROHA_PON_PHY_RETRAIN_POST_US + 1000);
	phy->poll_ms = AIROHA_PON_PHY_POLL_RETRAINED_MS;
}

/**
 * airoha_pon_phy_sync_found() - judge a sync interrupt
 * @phy: the Airoha PON PHY
 *
 * With no light the link is lost; with light and sync it is up; with light
 * and no sync the state goes to unknown and the poll looks again.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_sync_found(struct airoha_pon_phy *phy)
{
	if (airoha_pon_phy_los(phy))
		airoha_pon_phy_link_lost(phy);
	else if (airoha_pon_phy_synced(phy))
		airoha_pon_phy_link_up(phy);
	else
		phy->link = AIROHA_PON_PHY_LINK_UNKNOWN;
}

/**
 * airoha_pon_phy_irq_event() - run the state machine for an interrupt
 * @phy: the Airoha PON PHY
 * @status: the link interrupt sources latched since the last poll
 *
 * The cases in order, as the vendor's en7581_xgpon_phy_isr(): loss of
 * signal, returning light, sync found, then loss of frame, which may come
 * together with sync found. A loss of frame on a ready link is a loss of
 * downstream sync even when the sync is back by now, so it is reported as a
 * loss, then as a return when the level reads in sync. An interrupt never
 * retrains twice in a row; only returning light retrains.
 *
 * The poll may find a loss of signal and returning light latched together:
 * the light dropped and came back before the poll ran. The loss is handled
 * first; when the module sees light by then, the light is handled as
 * returning too. Returning light retrains only while the module sees it.
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_irq_event(struct airoha_pon_phy *phy, u32 status)
{
	bool ready = phy->link == AIROHA_PON_PHY_LINK_READY;

	if (phy->link != AIROHA_PON_PHY_LINK_LOS &&
	    (status & AIROHA_PON_PHY_INT_RX_LOS)) {
		airoha_pon_phy_link_lost(phy);
		if ((status & AIROHA_PON_PHY_INT_RX_RDY) &&
		    !airoha_pon_phy_los(phy))
			airoha_pon_phy_light_back(phy);
		return;
	}

	if (!ready && (status & AIROHA_PON_PHY_INT_RX_RDY)) {
		if (!airoha_pon_phy_los(phy))
			airoha_pon_phy_light_back(phy);
		return;
	}

	if (!ready && (status & AIROHA_PON_PHY_INT_RX_SYNC_OK)) {
		airoha_pon_phy_sync_found(phy);
		return;
	}

	if (!(status & AIROHA_PON_PHY_INT_RX_LOF))
		return;

	if (!(status & AIROHA_PON_PHY_INT_RX_SYNC_OK) ||
	    !airoha_pon_phy_synced(phy)) {
		airoha_pon_phy_frame_lost(phy, true);
		return;
	}

	pon_pcs_change(&phy->pon_pcs, false);
	airoha_pon_phy_link_up(phy);
}

/**
 * airoha_pon_phy_timer_event() - run the state machine for a timed poll
 * @phy: the Airoha PON PHY
 *
 * Four cases: a link that was up and is not any more; a receiver that sees
 * light but cannot find the framing, which will hunt forever unless the
 * serdes is retrained against it; a link that has come up; no light.
 * A poll set AIROHA_PON_PHY_POLL_RETRAIN_MIN_MS or less ahead does not
 * retrain, as in the vendor's en7581_xgpon_phy_event_poll().
 *
 * Context: Process context, sleeps. Called with @phy->ops_lock held.
 */
static void airoha_pon_phy_timer_event(struct airoha_pon_phy *phy)
{
	bool retrain = phy->poll_ms > AIROHA_PON_PHY_POLL_RETRAIN_MIN_MS;
	bool synced = airoha_pon_phy_synced(phy);
	bool los = airoha_pon_phy_los(phy);

	if (phy->link == AIROHA_PON_PHY_LINK_READY) {
		phy->poll_ms = AIROHA_PON_PHY_POLL_READY_MS;
		if (!synced)
			airoha_pon_phy_frame_lost(phy, false);
		return;
	}

	if (!los && !synced) {
		if (retrain)
			airoha_pon_phy_retrain(phy);
		phy->poll_ms = AIROHA_PON_PHY_POLL_SEARCH_MS;
		return;
	}

	phy->poll_ms = AIROHA_PON_PHY_POLL_READY_MS;

	if (synced)
		airoha_pon_phy_link_up(phy);
	else if (phy->link == AIROHA_PON_PHY_LINK_UNKNOWN)
		airoha_pon_phy_link_lost(phy);
}

/**
 * airoha_pon_phy_poll() - the link state machine
 * @work: the @poll member of struct airoha_pon_phy
 *
 * Handles a rogue ONU report first, whether the PHY runs or not. Then runs
 * the interrupt case when the interrupt latched link sources, else the
 * timed case, then re-arms itself after @poll_ms while the PHY runs.
 * While airoha_pon_phy_mod_init() has not succeeded since the last hardware
 * reset, the serdes is not known to be up: the poll drops the latched
 * sources, runs neither case and only re-arms. It runs from a work item
 * and not from the interrupt, because a retrain sleeps for milliseconds.
 *
 * Context: Process context, sleeps. Takes @phy->ops_lock and @phy->lock.
 */
static void airoha_pon_phy_poll(struct work_struct *work)
{
	struct airoha_pon_phy *phy = container_of(to_delayed_work(work),
						  struct airoha_pon_phy, poll);
	unsigned long flags;
	bool rogue;
	u32 status;

	mutex_lock(&phy->ops_lock);

	spin_lock_irqsave(&phy->lock, flags);
	status = phy->irq_status;
	phy->irq_status = 0;
	rogue = phy->rogue_pending;
	phy->rogue_pending = false;
	spin_unlock_irqrestore(&phy->lock, flags);

	if (rogue)
		airoha_pon_phy_rogue(phy);

	if (!phy->running)
		goto out;

	if (!phy->initialized)
		goto rearm;

	if (status)
		airoha_pon_phy_irq_event(phy, status);
	else
		airoha_pon_phy_timer_event(phy);

rearm:
	if (phy->running)
		schedule_delayed_work(&phy->poll,
				      msecs_to_jiffies(phy->poll_ms));
out:
	mutex_unlock(&phy->ops_lock);
}

/**
 * airoha_pon_phy_isr() - the PHY interrupt handler
 * @irq: the interrupt number
 * @data: the Airoha PON PHY
 *
 * The PHY interrupt does not run the state machine itself. It acknowledges
 * the source and, for a source that tells about the link, keeps the status
 * for the poll and runs the poll at once, so that everything which touches
 * the link happens in one place and may sleep. The rogue ONU detector of
 * the PMA shares the line: while it is armed its report is acknowledged
 * here and the detector masked, as the vendor's en7581_xgpon_phy_isr()
 * does, so that a transmitter that keeps emitting raises no interrupt
 * until the poll has handled the report. The report goes to the poll the
 * same way as the link sources.
 *
 * Context: Hard interrupt. Takes @phy->lock.
 * Return: IRQ_NONE when no source was pending, else IRQ_HANDLED.
 */
static irqreturn_t airoha_pon_phy_isr(int irq, void *data)
{
	struct airoha_pon_phy *phy = data;
	unsigned long flags;
	bool rogue;
	u32 status;

	status = airoha_pon_phy_read(phy, AIROHA_PON_PHY_WIN_RG1,
				     AIROHA_PON_PHY_REG_INT_STA);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_STA, status);

	rogue = READ_ONCE(phy->rogue_armed) &&
		airoha_pcs_pon_rogue_ack(phy->pcs) > 0;

	if (!status && !rogue)
		return IRQ_NONE;

	if (rogue) {
		airoha_pon_phy_rogue_arm(phy, false);

		spin_lock_irqsave(&phy->lock, flags);
		phy->rogue_pending = true;
		spin_unlock_irqrestore(&phy->lock, flags);

		mod_delayed_work(system_percpu_wq, &phy->poll, 0);
	}

	if (!READ_ONCE(phy->running))
		return IRQ_HANDLED;

	if (!(status & AIROHA_PON_PHY_INT_LINK_SET))
		return IRQ_HANDLED;

	spin_lock_irqsave(&phy->lock, flags);
	phy->irq_status |= status;
	spin_unlock_irqrestore(&phy->lock, flags);

	mod_delayed_work(system_percpu_wq, &phy->poll, 0);

	return IRQ_HANDLED;
}

/**
 * airoha_pon_phy_probe() - bind the PON PHY
 * @pdev: the platform device
 *
 * Maps the digital block. Takes the PCS, the module lines, the syscons and
 * the board properties. Claims the interrupt. Registers the generic PHY,
 * its PON PCS and the PHY provider. Puts the regs file in the debugfs
 * directory the PHY core made for the generic PHY. The PHY stays parked
 * until the MAC sets the mode and powers it on.
 *
 * The serdes is the PCS driver's; the PHY only asks it to bring the PON
 * up. The PMA drives burst enable, not this driver. The line is claimed so
 * that it is held at the level the module expects and nothing else can
 * take it. The receive disable line gates the supply of the optical front
 * end. The board brings it up in the right state before Linux runs, so it
 * is not claimed: a claimed line gets driven, which powers the receiver
 * down and looks exactly like a fiber with no light on it.
 *
 * The board carries a soldered module, so its signal levels are fixed per
 * board rather than read from the module. The same holds for the receive
 * front end operating point. The vendor sweeps the eye on the first plug in
 * and keeps the best pair; the sweep reads the eye back, so it belongs with
 * whoever identifies the module. Until then the board states the pair its
 * soldered module converges on.
 *
 * Context: Process context, sleeps.
 * Return: 0, -ENOMEM, -ERANGE for an airoha,sfp-valid-level, airoha,rx-gain
 * or airoha,rx-peaking out of range, or the errno of the resource, PCS
 * (-EPROBE_DEFER included), GPIO, syscon, property, interrupt, PHY or PON
 * PCS registration that failed.
 */
static int airoha_pon_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct airoha_pon_phy *phy;
	struct phy *gphy;
	unsigned int i;
	u32 val;
	int ret;

	phy = devm_kzalloc(dev, sizeof(*phy), GFP_KERNEL);
	if (!phy)
		return -ENOMEM;

	phy->dev = dev;
	spin_lock_init(&phy->lock);
	mutex_init(&phy->ops_lock);
	INIT_DELAYED_WORK(&phy->poll, airoha_pon_phy_poll);

	for (i = 0; i < AIROHA_PON_PHY_WIN_NUMS; i++) {
		struct resource *res;

		phy->win[i] = devm_platform_get_and_ioremap_resource(pdev, i,
								     &res);
		if (IS_ERR(phy->win[i]))
			return dev_err_probe(dev, PTR_ERR(phy->win[i]),
					     "no register window %u\n", i);
		phy->win_phys[i] = res->start;
	}

	phy->pcs = fwnode_pcs_get(dev_fwnode(dev), 0);
	if (IS_ERR(phy->pcs))
		return dev_err_probe(dev, PTR_ERR(phy->pcs),
				     "no PON serdes PCS\n");

	phy->tx_disable = devm_gpiod_get_optional(dev, "tx-disable",
						  GPIOD_OUT_HIGH);
	if (IS_ERR(phy->tx_disable))
		return dev_err_probe(dev, PTR_ERR(phy->tx_disable),
				     "bad tx-disable gpio\n");
	if (!phy->tx_disable)
		dev_warn(dev,
			 "no tx-disable line, the transmitter cannot be turned off\n");

	phy->tx_burst_enable = devm_gpiod_get_optional(dev, "tx-burst-enable",
						       GPIOD_OUT_HIGH);
	if (IS_ERR(phy->tx_burst_enable))
		return dev_err_probe(dev, PTR_ERR(phy->tx_burst_enable),
				     "bad tx-burst-enable gpio\n");

	phy->scu = syscon_regmap_lookup_by_phandle(dev->of_node, "airoha,scu");
	if (IS_ERR(phy->scu))
		return dev_err_probe(dev, PTR_ERR(phy->scu),
				     "no airoha,scu syscon\n");

	phy->chip_scu = syscon_regmap_lookup_by_phandle(dev->of_node,
							"airoha,chip-scu");
	if (IS_ERR(phy->chip_scu))
		return dev_err_probe(dev, PTR_ERR(phy->chip_scu),
				     "no airoha,chip-scu syscon\n");

	ret = of_property_read_u32(dev->of_node, "airoha,sfp-valid-level",
				   &phy->sfp_vld_level);
	if (ret)
		return dev_err_probe(dev, ret,
				     "no airoha,sfp-valid-level\n");
	if (phy->sfp_vld_level > AIROHA_PON_PHY_SFP_VLD_LEVEL_MAX)
		return dev_err_probe(dev, -ERANGE,
				     "airoha,sfp-valid-level is 0x%x\n",
				     phy->sfp_vld_level);

	ret = of_property_read_u32_array(dev->of_node, "airoha,pma-signal-cfg",
					 phy->pma_signal_cfg,
					 ARRAY_SIZE(phy->pma_signal_cfg));
	if (ret)
		return dev_err_probe(dev, ret,
				     "no airoha,pma-signal-cfg\n");

	ret = of_property_read_u32(dev->of_node, "airoha,rx-gain", &val);
	if (ret)
		return dev_err_probe(dev, ret, "no airoha,rx-gain\n");
	if (val > AIROHA_PON_PHY_RX_GAIN_MAX)
		return dev_err_probe(dev, -ERANGE, "airoha,rx-gain is %u\n",
				     val);
	phy->rx_gain = val;

	ret = of_property_read_u32(dev->of_node, "airoha,rx-peaking", &val);
	if (ret)
		return dev_err_probe(dev, ret, "no airoha,rx-peaking\n");
	if (val > AIROHA_PON_PHY_RX_PEAKING_MAX)
		return dev_err_probe(dev, -ERANGE, "airoha,rx-peaking is %u\n",
				     val);
	phy->rx_peaking = val;

	phy->irq = platform_get_irq(pdev, 0);
	if (phy->irq < 0)
		return phy->irq;

	ret = devm_request_irq(dev, phy->irq, airoha_pon_phy_isr, 0,
			       dev_name(dev), phy);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot take the PHY interrupt\n");

	platform_set_drvdata(pdev, phy);

	gphy = devm_phy_create(dev, NULL, &airoha_pon_phy_ops);
	if (IS_ERR(gphy))
		return dev_err_probe(dev, PTR_ERR(gphy),
				     "cannot create the PHY\n");

	phy_set_drvdata(gphy, phy);

	phy->pon_pcs.ops = &airoha_pon_phy_pcs_ops;
	ret = pon_pcs_register(&phy->pon_pcs, gphy);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot register the PON PCS\n");

	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(provider))
		return dev_err_probe(dev, PTR_ERR(provider),
				     "cannot register the PHY provider\n");

	debugfs_create_file("regs", 0444, gphy->debugfs, phy,
			    &airoha_pon_phy_regs_fops);

	dev_dbg(dev, "Airoha PON PHY ready\n");
	return 0;
}

/**
 * airoha_pon_phy_remove() - unbind the PON PHY
 * @pdev: the platform device
 *
 * Stops the PHY and disarms the rogue ONU detector, which shares the line.
 * Releases the interrupt before it stops the poll and turns the transmitter
 * off. devres releases the rest; the PHY core removes the debugfs
 * directory of the PHY with it.
 *
 * Context: Process context, sleeps.
 */
static void airoha_pon_phy_remove(struct platform_device *pdev)
{
	struct airoha_pon_phy *phy = platform_get_drvdata(pdev);

	mutex_lock(&phy->ops_lock);
	WRITE_ONCE(phy->running, false);
	airoha_pon_phy_write(phy, AIROHA_PON_PHY_WIN_RG1,
			     AIROHA_PON_PHY_REG_INT_EN, 0);
	airoha_pon_phy_rogue_arm(phy, false);
	mutex_unlock(&phy->ops_lock);

	devm_free_irq(&pdev->dev, phy->irq, phy);
	cancel_delayed_work_sync(&phy->poll);
	airoha_pon_phy_laser_park(phy);
}

static void airoha_pon_phy_laser_shutdown(struct airoha_pon_phy *phy)
{
	mutex_lock(&phy->ops_lock);
	phy->shut_down = true;
	airoha_pon_phy_laser_apply(phy);
	mutex_unlock(&phy->ops_lock);
}

static void airoha_pon_phy_shutdown(struct platform_device *pdev)
{
	airoha_pon_phy_laser_shutdown(platform_get_drvdata(pdev));
}

static const struct of_device_id airoha_pon_phy_of_match[] = {
	{ .compatible = "airoha,an7581-pon-phy" },
	{ }
};
MODULE_DEVICE_TABLE(of, airoha_pon_phy_of_match);

static struct platform_driver airoha_pon_phy_driver = {
	.probe		= airoha_pon_phy_probe,
	.remove		= airoha_pon_phy_remove,
	.shutdown	= airoha_pon_phy_shutdown,
	.driver		= {
		.name		= AIROHA_PON_PHY_DRV_NAME,
		.of_match_table	= airoha_pon_phy_of_match,
	},
};
module_platform_driver(airoha_pon_phy_driver);

MODULE_DESCRIPTION("Airoha AN7581 PON PHY driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("AIROHA_PCS");

#if IS_ENABLED(CONFIG_PHY_AIROHA_PON_KUNIT_TEST)
#include "phy-airoha-pon-test.c"
#endif
