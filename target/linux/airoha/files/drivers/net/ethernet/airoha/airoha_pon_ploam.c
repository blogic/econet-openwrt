// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Airoha AN7581 XG(S)-PON PLOAM engine.
 * The ITU-T G.9807.1 Annex C PLOAM message layer (clause C.11) and ONU
 * activation state machine (clause C.12). The engine owns the PON MAC
 * interrupt, the PLOAM FIFOs, the ONU identity and the protocol decisions;
 * the PHY is reached through the generic PHY framework and through its PON
 * PCS in net/pon.
 */

#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/phy/phy.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <net/pon.h>
#include <net/pon/phy.h>
#include <net/pon/ploam_msg.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

#define PLOAM_DOWN_WORDS		AIROHA_PON_PLOAM_DOWN_WORDS
#define PLOAM_DOWN_MIC_STATUS		(PLOAM_DOWN_WORDS - 1)
#define PLOAM_UP_WORDS			11
#define PLOAM_RX_BUDGET			16

#define PLOAM_EQD_DIFF_LIMIT		255
#define PLOAM_EQD_MAX			(U32_MAX >> 2)

#define PLOAM_SN_SENT_RESET_LIMIT	20
#define PLOAM_TO2_MS			100

#define PON_INT_ENABLE_SET		(PON_INT_PLOAMD_RECV | \
					 PON_INT_SN_SENT | \
					 PON_INT_REG_SENT | \
					 PON_INT_BWM_CHK_ERR | \
					 PON_INT_FIFO_ERR | \
					 PON_INT_TX_ERR | \
					 PON_INT_RX_ERR)
#define PON_INT_ERR_THROTTLED		(PON_INT_BWM_CHK_ERR | \
					 PON_INT_FIFO_ERR | PON_INT_RX_ERR)

#define PON_ERR_INT_RATE_LIMIT		100000

#define PON_CFG_DS_FEC_MODE		PHY_PON_FEC_AUTO
#define PON_CFG_DS_OMCI_MIC_HW		true
#define PON_CFG_US_OMCI_MIC_HW		true
#define PON_CFG_DYING_GASP_HW		true
#define PON_CFG_DYING_GASP_NUM		255
#define PON_CFG_PLOAM_MIC_DROP		false
#define PON_CFG_TX_LATE_RESYNC		false
#define PON_CFG_IDLE_GEM_THRESHOLD	0x34

#define PLOAM_UP_PREFIX_LEN	4
#define PLOAM_UP_KEY_INDEX	3

#define PLOAM_MIB_TYPE_ETHERNET		1

static const char * const ploam_exit_names[AIROHA_PON_EXIT_COUNT] = {
	[AIROHA_PON_EXIT_LODS]		= "LODS",
	[AIROHA_PON_EXIT_DEACTIVATE]	= "Deactivate_ONU-ID",
	[AIROHA_PON_EXIT_ONU_ID]	= "Assign_ONU-ID with another ONU-ID",
	[AIROHA_PON_EXIT_DISABLE_SN]	= "Disable_Serial_Number",
	[AIROHA_PON_EXIT_ENABLE_SN]	= "Disable_Serial_Number enable",
	[AIROHA_PON_EXIT_TO2]		= "TO2 expiry",
	[AIROHA_PON_EXIT_LINK_OFF]	= "link disabled",
	[AIROHA_PON_EXIT_LINK_ON]	= "link restarted",
	[AIROHA_PON_EXIT_EMERGENCY]	= "emergency stop set",
};

/**
 * enum ploam_entry - how the ONU enters O5
 * @PLOAM_ENTRY_RANGED: Ranging_Time in O4, the end of an activation
 * @PLOAM_ENTRY_RESUMED: the downstream sync came back in O6 within TO2
 * @PLOAM_ENTRY_COUNT: the number of ways
 *
 * The transitions to O5 of ITU-T G.9807.1 Table C.12.4.
 */
enum ploam_entry {
	PLOAM_ENTRY_RANGED,
	PLOAM_ENTRY_RESUMED,
	PLOAM_ENTRY_COUNT,
};

static const char * const ploam_entry_names[PLOAM_ENTRY_COUNT] = {
	[PLOAM_ENTRY_RANGED]	= "after ranging",
	[PLOAM_ENTRY_RESUMED]	= "resumed from O6",
};

#define PLOAM_DEST_DIRECTED		BIT(0)
#define PLOAM_DEST_BCAST		BIT(1)
#define PLOAM_DEST_PROFILE_BCAST	BIT(2)

#define PLOAM_STATE(name)		BIT(AIROHA_PON_STATE_##name)
#define PLOAM_STATES_ACTIVATING		(PLOAM_STATE(O2_3) | PLOAM_STATE(O4) | \
					 PLOAM_STATE(O5))
#define PLOAM_STATES_ALL		(PLOAM_STATE(O1) | \
					 PLOAM_STATES_ACTIVATING | \
					 PLOAM_STATE(O6) | PLOAM_STATE(O7))

/**
 * struct ploam_rx_rule - when the ONU processes one downstream message type
 * @msg_id: the message type identifier
 * @states: the activation states it is processed in, PLOAM_STATE() bits
 * @dests: the destinations it is processed for, PLOAM_DEST_* bits
 * @handle: the handler, or NULL for a type the ONU knows and ignores
 *
 * The state and destination columns of ITU-T G.9807.1 Table C.12.4 and the
 * addressing of Table C.11.2 and clause C.11.2.1, as data. The handlers keep
 * only the semantics of their message.
 */
struct ploam_rx_rule {
	u8 msg_id;
	u8 states;
	u8 dests;
	void (*handle)(struct airoha_pon *pon,
		       const struct pon_ploam_down *down);
};

static void ploam_link_ready(struct airoha_pon *pon);
static void ploam_state_change(struct airoha_pon *pon, u8 new_state);
static void ploam_err_int_restore(struct airoha_pon *pon);
static void ploam_link_loss(struct airoha_pon *pon);
static void ploam_eqd_refresh(struct airoha_pon *pon);

/**
 * airoha_pon_ploam_link_clear() - forget the sync the activation core last saw
 * @pon: the PON MAC
 *
 * The next PHY ready event then runs in full, which is what parking and
 * restarting the link needs.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_ploam_link_clear(struct airoha_pon *pon)
{
	pon->ploam.phy_link_ready = false;
}

/**
 * airoha_pon_ploam_sync_check() - read the downstream synchronization
 * @pon: the PON MAC
 *
 * Reads the level of the PON PCS through net/pon, which sets the alarm LODS
 * from what it reads: raised without synchronization, cleared with it.
 * ITU-T G.9807.1 clause C.14.2.2 and Table C.14.3.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 * Return: true while the PHY is synchronized to the downstream.
 */
bool airoha_pon_ploam_sync_check(struct airoha_pon *pon)
{
	return pon_dev_pcs_sync(pon->pdev);
}

/**
 * ploam_irq_queue() - queue the deferred half of the MAC interrupt
 * @pon: the PON MAC
 *
 * The interrupt is taken before net/pon registration and released after it,
 * so a report can fall in a window where there is no device to take it. The
 * report is dropped then.
 *
 * Context: Any context, hard interrupt included.
 */
static void ploam_irq_queue(struct airoha_pon *pon)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (pdev)
		pon_work_queue(pdev, &pon->ploam.irq_work);
}

/**
 * ploam_phy_ready() - feed a downstream synchronization to the state machine
 * @pon: the PON MAC
 *
 * The DSYNC input of the activation state machine, run once per edge: a
 * report while the sync is already known does nothing. ITU-T G.9807.1
 * Table C.12.3 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_phy_ready(struct airoha_pon *pon)
{
	if (pon->ploam.phy_link_ready)
		return;

	pon->ploam.phy_link_ready = true;
	ploam_link_ready(pon);
}

/**
 * ploam_phy_loss() - feed a loss of downstream sync to the state machine
 * @pon: the PON MAC
 *
 * The LODS input of the activation state machine, run once per edge: a
 * report while no sync is known does nothing. ITU-T G.9807.1 Table C.12.3
 * and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_phy_loss(struct airoha_pon *pon)
{
	if (!pon->ploam.phy_link_ready)
		return;

	ploam_link_loss(pon);
}

/**
 * airoha_pon_ploam_pcs_link() - feed a change of the PHY link to the engine
 * @pon: the PON MAC
 * @up: the PHY gained downstream sync when true, lost it when false
 *
 * net/pon calls this on a change only. It passes a loss on even when the
 * sync is back by the time it reads the level, so a short LODS still takes
 * O5 to O6 (ITU-T G.9807.1 Table C.12.4) before the DSYNC that follows.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
void airoha_pon_ploam_pcs_link(struct airoha_pon *pon, bool up)
{
	if (up)
		ploam_phy_ready(pon);
	else
		ploam_phy_loss(pon);
}

/**
 * ploam_dest_is_bcast() - test for the broadcast destination
 * @dest: the ONU-ID field of a downstream message
 *
 * Only 0x3ff counts. ITU-T G.9807.1 clause C.11.2.1.
 *
 * Return: true when @dest addresses every ONU.
 */
static bool ploam_dest_is_bcast(u16 dest)
{
	return pon_ploam_onu_id_is_broadcast(dest);
}

/**
 * ploam_sn_is_ours_or_any() - test the serial number of a broadcast reboot
 * @pon: the PON MAC
 * @sn: the Vendor_ID and VSSN fields of the message
 *
 * A broadcast Reboot_ONU addresses one ONU by its serial number, or every
 * ONU with the fields set to 0x00. ITU-T G.9807.1 Table C.11.23A.
 *
 * Return: true when @sn is all zero or equals the serial number of the ONU.
 */
static bool ploam_sn_is_ours_or_any(struct airoha_pon *pon, const u8 *sn)
{
	static const u8 any[PON_PLOAM_SN_LEN];

	return !memcmp(sn, any, PON_PLOAM_SN_LEN) ||
	       !memcmp(sn, pon->onu.sn, PON_PLOAM_SN_LEN);
}

/**
 * ploam_up_build() - lay out an upstream message in the Airoha wrapper
 * @buf: PLOAM_UP_WORDS words of zeroed space
 * @key_index: the PLOAM integrity key index the MAC signs the message with
 * @msg: the message
 *
 * An upstream message is 11 words (PLOAM_UP_WORDS). The Airoha wrapper is a
 * four byte prefix whose last byte selects the PLOAM integrity key. The
 * standard body the codec lays out follows it, ITU-T G.9807.1 Table C.11.1.
 *
 * Return: the number of body bytes written, or the negative errno of
 * pon_ploam_up_build().
 */
static int ploam_up_build(u8 *buf, u8 key_index, const struct pon_ploam_up *msg)
{
	buf[PLOAM_UP_KEY_INDEX] = key_index & 1;

	return pon_ploam_up_build(buf + PLOAM_UP_PREFIX_LEN,
				  PLOAM_UP_WORDS * sizeof(__be32) -
				  PLOAM_UP_PREFIX_LEN, msg);
}

/**
 * ploam_up_emit() - lay out one upstream message, send it and count it
 * @pon: the PON MAC
 * @key_index: the PLOAM integrity key index the MAC signs the message with
 * @msg: the message; its type identifier is the index of the counter
 *
 * A message the codec refuses is not sent. A message the upstream FIFO has
 * no room for is not sent either; it counts as unsent and is logged.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_up_emit(struct airoha_pon *pon, u8 key_index,
			  const struct pon_ploam_up *msg)
{
	__be32 buf[PLOAM_UP_WORDS] = {};

	if (ploam_up_build((u8 *)buf, key_index, msg) < 0)
		return;

	if (airoha_pon_ploam_send(pon, buf, PLOAM_UP_WORDS)) {
		pon->ploam.tx_unsent++;
		dev_warn_ratelimited(pon->dev,
				     "PLOAM message type %u not sent, FIFO full, %llu unsent\n",
				     msg->msg_id, pon->ploam.tx_unsent);
		return;
	}

	pon->tc.tx_msg[msg->msg_id]++;
}

/**
 * ploam_send_registration() - send a Registration message
 * @pon: the PON MAC
 * @seq_no: the sequence number of the Request_Registration to echo
 *
 * The MAC switches the PLOAM integrity key to index 0 when it detects a
 * registration message, so the message carries key index 0. The
 * Serial_Number_ONU response has no builder: the MAC answers a serial number
 * grant itself, from the identity registers. ITU-T G.9807.1 clause
 * C.11.3.4.2 and Table C.11.25.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_send_registration(struct airoha_pon *pon, u8 seq_no)
{
	struct pon_ploam_up up = {
		.onu_id = pon->onu.onu_id,
		.msg_id = PON_PLOAM_UP_REGISTRATION,
		.seq_no = seq_no,
	};

	memcpy(up.registration.reg_id, pon->onu.reg_id,
	       PON_PLOAM_REG_ID_LEN);

	ploam_up_emit(pon, 0, &up);
}

/**
 * airoha_pon_ploam_send_key_report() - send a Key_Report message
 * @pon: the PON MAC
 * @seq_no: the downstream sequence number to echo, or 0
 * @type: new key or existing key
 * @index: the reported key index
 * @num: the key fragment number
 * @key: the key fragment
 * @len: the fragment length, at most 32 bytes
 *
 * A fragment longer than PON_PLOAM_KEY_FRAGMENT_LEN is not sent. ITU-T
 * G.9807.1 clause C.11.3.4.3 and Table C.11.26.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
void airoha_pon_ploam_send_key_report(struct airoha_pon *pon, u8 seq_no,
				      u8 type, u8 index, u8 num, const u8 *key,
				      u8 len)
{
	struct pon_ploam_up up = {
		.onu_id = pon->onu.onu_id,
		.msg_id = PON_PLOAM_UP_KEY_REPORT,
		.seq_no = seq_no,
	};

	if (len > PON_PLOAM_KEY_FRAGMENT_LEN)
		return;

	up.key_report.type = type;
	up.key_report.index = index;
	up.key_report.num = num;
	up.key_report.len = len;
	memcpy(up.key_report.key, key, len);

	ploam_up_emit(pon, airoha_pon_security_ploam_ik_idx_get(pon), &up);
}

/**
 * ploam_send_ack() - send an Acknowledgment message
 * @pon: the PON MAC
 * @seq_no: the sequence number of the downstream message acknowledged
 * @code: the completion code, enum pon_ploam_ack
 *
 * ITU-T G.9807.1 clause C.11.3.4.4 and Table C.11.27.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_send_ack(struct airoha_pon *pon, u8 seq_no, u8 code)
{
	struct pon_ploam_up up = {
		.onu_id = pon->onu.onu_id,
		.msg_id = PON_PLOAM_UP_ACKNOWLEDGE,
		.seq_no = seq_no,
		.ack.code = code,
	};

	ploam_up_emit(pon, airoha_pon_security_ploam_ik_idx_get(pon), &up);
}

/**
 * airoha_pon_reset_ctrl() - hold or release the whole PON MAC
 * @pon: the PON MAC
 * @hold: stop the MBI and MPI interfaces and hold the MAC reset when true;
 *        release the reset and restart the interfaces when false
 *
 * Runs at probe, at remove, or in the context net/pon lends the driver,
 * which serializes it against every other MAC reset.
 *
 * Context: Process context. May sleep.
 * Return: 0, or -ETIMEDOUT when an interface stop does not complete.
 */
int airoha_pon_reset_ctrl(struct airoha_pon *pon, bool hold)
{
	int ret, err;

	if (!hold) {
		airoha_pon_mac_reset(pon, false);
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX |
				     AIROHA_PON_IF_MBI_RX, true);
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX |
				     AIROHA_PON_IF_MPI_RX, true);
		return 0;
	}

	ret = airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX |
				   AIROHA_PON_IF_MBI_RX, false);
	err = airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX |
				   AIROHA_PON_IF_MPI_RX, false);
	if (!ret)
		ret = err;
	airoha_pon_mac_reset(pon, true);

	return ret;
}

/**
 * airoha_pon_mac_init() - apply the MAC settings the activation core owns
 * @pon: the PON MAC
 *
 * Runs after every MAC reset release: the receiver, the downstream FEC mode,
 * the identity, the OMCI MIC engines, dying gasp, the PLOAM MIC drop policy,
 * the late-start resync, the data keys, the upstream AES sequence mode, the
 * idle GEM threshold and the MIB counter type.
 *
 * Every setting is a fixed value for an XGS-PON ONU. The OMCI MIC and the
 * dying gasp are done in hardware; the MAC delivers a PLOAM message that
 * failed its MIC check and ploam_rx_one() drops it; the late-resync
 * workaround is off; downstream FEC follows what the OLT signals. Upstream
 * AES counts in the 128-bit mode, which increments the whole counter block
 * (ITU-T G.9807.1 clause C.15.4.1). The GEM MIB counts Ethernet frames, not
 * GEM frames.
 *
 * Context: Probe, or with the net/pon instance lock held.
 */
void airoha_pon_mac_init(struct airoha_pon *pon)
{
	pon_phy_rx_enable(pon->phy, true);
	airoha_pon_ds_fec_mode_set(pon, PON_CFG_DS_FEC_MODE);
	airoha_pon_serial_set(pon, pon->onu.sn);
	airoha_pon_reg_id_set(pon, pon->onu.reg_id);
	airoha_pon_omci_mic_hw_set(pon, true, PON_CFG_DS_OMCI_MIC_HW);
	airoha_pon_omci_mic_hw_set(pon, false, PON_CFG_US_OMCI_MIC_HW);
	airoha_pon_dying_gasp_set(pon, PON_CFG_DYING_GASP_HW,
				  PON_CFG_DYING_GASP_NUM);
	airoha_pon_ploam_mic_drop_set(pon, PON_CFG_PLOAM_MIC_DROP);
	airoha_pon_tx_late_resync_set(pon, PON_CFG_TX_LATE_RESYNC);
	airoha_pon_security_data_keys_invalidate(pon);
	airoha_pon_us_aes_seq_14b_set(pon, false);
	airoha_pon_idle_gem_threshold_set(pon, PON_CFG_IDLE_GEM_THRESHOLD);
	airoha_pon_mib_counter_type_set(pon, PLOAM_MIB_TYPE_ETHERNET);
}

/**
 * ploam_mac_enable() - release the MAC reset and initialize the MAC
 * @pon: the PON MAC
 *
 * Runs in O1, where airoha_pon_ploam_deactivate() held the MAC reset, before an
 * activation starts.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_mac_enable(struct airoha_pon *pon)
{
	airoha_pon_reset_ctrl(pon, false);
	airoha_pon_mac_init(pon);
	pon_phy_ds_fec_set(pon->phy, PON_CFG_DS_FEC_MODE);
}

/**
 * ploam_timer_start() - arm one of the engine's delayed work items
 * @pon: the PON MAC
 * @dwork: the item
 * @ms: the delay, in milliseconds
 *
 * An item that is already armed is re-armed. Without a net/pon device
 * nothing is armed.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_timer_start(struct airoha_pon *pon,
			      struct pon_delayed_work *dwork, u32 ms)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (pdev)
		pon_delayed_work_queue(pdev, dwork, msecs_to_jiffies(ms));
}

/**
 * airoha_pon_ploam_timers_stop() - stop both activation timers and the fold
 *				    of the counters
 * @pon: the PON MAC
 *
 * Stops TO1 and TO2 (ITU-T G.9807.1 Table C.12.2) and the periodic fold of
 * the counters.
 *
 * Context: The disable path of the MAC, with the net/pon instance lock held.
 */
void airoha_pon_ploam_timers_stop(struct airoha_pon *pon)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (!pdev)
		return;

	pon_delayed_work_cancel(pdev, &pon->ploam.to1);
	pon_delayed_work_cancel(pdev, &pon->ploam.to2);
	pon_delayed_work_cancel(pdev, &pon->tc.fold);
}

/**
 * ploam_tc_fold_work() - fold the counters and re-arm the fold
 * @pdev: PON device structure
 * @work: the fold item
 *
 * Context: The instance's context, with @pdev->lock held.
 */
static void ploam_tc_fold_work(struct pon_dev *pdev, struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;

	if (!pon->ploam.link_enabled)
		return;

	airoha_pon_tc_fold(pon);
	ploam_timer_start(pon, &pon->tc.fold, AIROHA_PON_TC_FOLD_MS);
}

/**
 * airoha_pon_ploam_tc_fold_start() - start the periodic fold of the counters
 * @pon: the PON MAC
 *
 * The fold runs again by itself while the link is enabled.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_ploam_tc_fold_start(struct airoha_pon *pon)
{
	ploam_timer_start(pon, &pon->tc.fold, AIROHA_PON_TC_FOLD_MS);
}

/**
 * ploam_timer_stop() - stop one of the engine's delayed work items
 * @pon: the PON MAC
 * @dwork: the item
 *
 * Stops the timer and takes an item that already fired off the queue, so
 * it does not run. Without a net/pon device nothing is armed.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_timer_stop(struct airoha_pon *pon,
			     struct pon_delayed_work *dwork)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (!pdev)
		return;

	pon_delayed_work_cancel(pdev, dwork);
}

/**
 * ploam_onu_id_discard() - discard the ONU-ID and what depends on it
 * @pon: the PON MAC
 *
 * Forgets the ONU-ID and the OMCC port, releases every Alloc-ID, the
 * default one included, removes the OMCC GEM port and takes every other
 * unicast GEM port off its channel until its Alloc-ID is assigned again.
 * The multicast GEM ports keep their channel. The ONU-ID register of the
 * MAC is left to the caller. ITU-T G.9807.1 Table C.12.5.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 */
static void ploam_onu_id_discard(struct airoha_pon *pon)
{
	pon->onu.onu_id = PON_PLOAM_ONU_ID_UNASSIGNED;
	pon->onu.omcc = PON_PLOAM_ONU_ID_UNASSIGNED;

	airoha_pon_tcont_del_all(pon);
	airoha_pon_gem_unbind_all(pon);
}

/**
 * ploam_to1_timeout() - the TO1 ranging timer expired
 * @pdev: PON device structure
 * @work: the TO1 item
 *
 * An ONU still in O4 discards the ONU-ID, the default Alloc-ID and the
 * default XGEM Port-ID. It clears the ONU-ID in the MAC and returns to O2-3
 * with the burst profiles kept. ITU-T G.9807.1 Table C.12.1 (O4),
 * Table C.12.2, Table C.12.4 (Discard II) and Table C.12.5.
 *
 * Context: The instance's context, with @pdev->lock held. May sleep.
 */
static void ploam_to1_timeout(struct pon_dev *pdev, struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;

	if (pon->onu.state != AIROHA_PON_STATE_O4)
		return;

	ploam_onu_id_discard(pon);
	airoha_pon_onu_id_set(pon, PON_PLOAM_ONU_ID_UNASSIGNED, false);
	ploam_state_change(pon, AIROHA_PON_STATE_O2_3);
}

/**
 * ploam_to2_timeout() - the TO2 LODS timer expired
 * @pdev: PON device structure
 * @work: the TO2 item
 *
 * An ONU still in O6 deactivates to O1 through airoha_pon_ploam_deactivate(),
 * which ends the type-B wait. ITU-T G.9807.1 Table C.12.2 and
 * Table C.12.4.
 *
 * Context: The instance's context, with @pdev->lock held. May sleep.
 */
static void ploam_to2_timeout(struct pon_dev *pdev, struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;

	if (pon->onu.state != AIROHA_PON_STATE_O6)
		return;

	airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_TO2);
}

/**
 * ploam_o5_exit_log() - log why the ONU leaves O5
 * @pon: the PON MAC
 * @cause: the cause, enum airoha_pon_exit
 *
 * One line, only when the ONU is in O5, before the line of net/pon for the
 * edge. The netlink state notification reports the new state.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_o5_exit_log(struct airoha_pon *pon,
			      enum airoha_pon_exit cause)
{
	if (pon->onu.state != AIROHA_PON_STATE_O5)
		return;

	dev_info(pon->dev, "leaving O5: %s\n", ploam_exit_names[cause]);
}

/**
 * ploam_o5_entry_log() - log how the ONU entered O5
 * @pon: the PON MAC
 * @how: the way in, enum ploam_entry
 *
 * One line, after the line of net/pon for the edge.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_o5_entry_log(struct airoha_pon *pon, enum ploam_entry how)
{
	dev_info(pon->dev, "entering O5: %s\n", ploam_entry_names[how]);
}

/**
 * ploam_state_entry() - run the entry actions of an activation state
 * @pon: the PON MAC
 * @new_state: the state entered, enum airoha_pon_state
 *
 * O1 switches the transmitter off and O2-3 on, ITU-T G.9807.1 Table C.12.1.
 * O4 starts TO1 and restores the throttled error interrupts. O6 switches the
 * transmitter off, refreshes the equalization delay, starts TO2, stops the
 * data key exchange, saves the key indices for the type-B resume and holds
 * the MAC reset. O7 stops the downstream data path to the frame engine, as
 * an ONU in the Emergency Stop state forwards no downstream data. TO1 and TO2
 * are Table C.12.2.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 */
static void ploam_state_entry(struct airoha_pon *pon, u8 new_state)
{
	struct airoha_pon_ploam *pp = &pon->ploam;

	switch (new_state) {
	case AIROHA_PON_STATE_O1:
		pon_phy_tx_enable(pon->phy, false);
		break;
	case AIROHA_PON_STATE_O2_3:
		pon_phy_tx_enable(pon->phy, true);
		break;
	case AIROHA_PON_STATE_O4:
		ploam_timer_start(pon, &pp->to1, PON_PLOAM_TO1_MS);
		ploam_err_int_restore(pon);
		break;
	case AIROHA_PON_STATE_O6:
		pon_phy_tx_enable(pon->phy, false);
		ploam_eqd_refresh(pon);
		ploam_timer_start(pon, &pp->to2, PLOAM_TO2_MS);
		airoha_pon_security_stop(pon);
		pon->onu.saved_ploam_kidx =
			airoha_pon_key_index_get(pon, false);
		pon->onu.saved_omci_kidx = airoha_pon_key_index_get(pon, true);
		airoha_pon_mac_reset(pon, true);
		break;
	case AIROHA_PON_STATE_O7:
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_RX, false);
		break;
	default:
		break;
	}
}

/**
 * ploam_state_change() - enter an activation state
 * @pon: the PON MAC
 * @new_state: the state to enter, enum airoha_pon_state
 *
 * Mirrors the state to the MAC, stops TO1 when the ONU leaves O4, resets the
 * count of unanswered serial number responses on every state but O2-3 and
 * O6, runs the per-state entry actions and reports a changed state to
 * net/pon, which owns the carrier. The states are ITU-T G.9807.1
 * Table C.12.1; TO1 stops on every exit from O4 in Table C.12.4.
 *
 * Context: Called with the net/pon instance lock held, from the deferred
 * half of the MAC interrupt or from a netlink handler. May sleep.
 */
static void ploam_state_change(struct airoha_pon *pon, u8 new_state)
{
	struct airoha_pon_ploam *pp = &pon->ploam;
	bool same;
	u8 old;

	old = pon->onu.state;
	same = old == new_state;

	airoha_pon_act_state_set(pon, new_state);
	WRITE_ONCE(pon->onu.state, new_state);

	if (old == AIROHA_PON_STATE_O4 && !same)
		ploam_timer_stop(pon, &pp->to1);

	if (new_state != AIROHA_PON_STATE_O2_3 &&
	    new_state != AIROHA_PON_STATE_O6)
		pp->sn_sent_count = 0;

	ploam_state_entry(pon, new_state);

	if (!same)
		airoha_pon_ploam_notify(pon, new_state);
}

/**
 * ploam_type_b_resume() - resume operation after an intermittent LODS
 * @pon: the PON MAC
 *
 * The working channel came back inside TO2: stop TO2; restore the key
 * indices, the equalization delay and the transmitter; go back to O5
 * without a new activation. ITU-T G.9807.1 Table C.12.1 (O6) and
 * Table C.12.4, the DSYNC event in O6.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_type_b_resume(struct airoha_pon *pon)
{
	ploam_timer_stop(pon, &pon->ploam.to2);
	airoha_pon_mac_reset(pon, false);
	airoha_pon_key_index_set(pon, false, pon->onu.saved_ploam_kidx);
	airoha_pon_key_index_set(pon, true, pon->onu.saved_omci_kidx);
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_RX, true);
	ploam_eqd_refresh(pon);

	ploam_state_change(pon, AIROHA_PON_STATE_O5);
	ploam_o5_entry_log(pon, PLOAM_ENTRY_RESUMED);

	if (!airoha_pon_tx_sync_ready(pon))
		dev_err(pon->dev, "tx sync not ready on the type-B resume\n");

	ploam_eqd_refresh(pon);
	airoha_pon_resync(pon);

	pon_phy_tx_enable(pon->phy, true);
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX, true);
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX, true);
	airoha_pon_us_profiles_set(pon, pon->ploam.saved_us_profiles);
}

/**
 * ploam_link_ready() - act on the downstream sync the PHY reports
 * @pon: the PON MAC
 *
 * Resumes a type-B protection switch from O6, starts an activation from O1,
 * or releases the MAC again after an emergency stop in O7 with the
 * transmitter kept off and the downstream data path kept stopped. From O1
 * the driver goes to O2-3 at once: the O1 substates of ITU-T G.9807.1
 * Table C.12.1 are not modeled. DSYNC is Table C.12.3; the transitions are
 * Table C.12.4.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 */
static void ploam_link_ready(struct airoha_pon *pon)
{
	u8 state = pon->onu.state;

	if (state == AIROHA_PON_STATE_O6) {
		ploam_type_b_resume(pon);
	} else if (state == AIROHA_PON_STATE_O1) {
		ploam_mac_enable(pon);
		airoha_pon_counter_clear(pon, true);
		airoha_pon_counter_clear(pon, false);
		ploam_state_change(pon, AIROHA_PON_STATE_O2_3);
	} else if (state == AIROHA_PON_STATE_O7) {
		pon_phy_tx_enable(pon->phy, false);
		airoha_pon_mac_reset(pon, false);
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX |
				     AIROHA_PON_IF_MPI_TX |
				     AIROHA_PON_IF_MPI_RX, true);
	} else {
		dev_dbg(pon->dev, "phy ready in state O%u\n", state);
	}

	WRITE_ONCE(pon->onu.link_status, AIROHA_PON_LINK_UP);
}

/**
 * ploam_link_loss() - act on a loss of downstream sync
 * @pon: the PON MAC
 *
 * From O5 this is a type-B loss: the upstream profiles and the transmit
 * interfaces are parked and the state becomes O6, which switches the
 * transmitter off and arms TO2. From O2-3 and O4 the ONU deactivates to O1.
 * ITU-T G.9807.1 Table C.12.3 (LODS) and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_link_loss(struct airoha_pon *pon)
{
	u8 state = pon->onu.state;

	WRITE_ONCE(pon->onu.link_status, AIROHA_PON_LINK_OFF);
	pon->ploam.phy_link_ready = false;

	if (state == AIROHA_PON_STATE_O2_3 || state == AIROHA_PON_STATE_O4) {
		airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_LODS);
	} else if (state == AIROHA_PON_STATE_O5) {
		ploam_o5_exit_log(pon, AIROHA_PON_EXIT_LODS);
		pon->ploam.saved_us_profiles = airoha_pon_us_profiles_get(pon);
		airoha_pon_us_profiles_invalidate(pon);
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX, false);
		airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX |
				     AIROHA_PON_IF_MPI_RX, false);
		ploam_state_change(pon, AIROHA_PON_STATE_O6);
	} else {
		dev_dbg(pon->dev, "phy loss in state O%u\n", state);
	}
}

static void ploam_eqd_discard(struct airoha_pon *pon)
{
	pon->onu.eqd_olt_absolute = 0;
	ploam_eqd_refresh(pon);
}

/**
 * airoha_pon_ploam_deactivate() - deactivate the ONU
 * @pon: the PON MAC
 * @cause: why, enum airoha_pon_exit; logged when the ONU leaves O5
 *
 * The transmitter goes off first. An ONU in O6 then ends the type-B wait:
 * TO2 stops and the MAC reset the O6 entry held is released, as a held MAC
 * completes no table command. Then the ONU-ID, the Alloc-IDs, the burst
 * profiles, the equalization delay and the security state are discarded, the
 * OMCC port is removed and every other unicast GEM port loses its channel
 * (ploam_onu_id_discard()). An ONU under emergency stop goes to O7; the MAC
 * reset and the ONU-ID register stay as they are. Every other ONU goes to
 * O1, clears the ONU-ID in the MAC, holds the MAC reset and, on an enabled
 * link that is in sync, starts the next activation at once. ITU-T G.9807.1
 * Table C.12.1 (O1 and O7), Table C.12.4 and Table C.12.5.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 */
void airoha_pon_ploam_deactivate(struct airoha_pon *pon,
				 enum airoha_pon_exit cause)
{
	ploam_o5_exit_log(pon, cause);

	pon_phy_tx_enable(pon->phy, false);

	if (pon->onu.state == AIROHA_PON_STATE_O6) {
		ploam_timer_stop(pon, &pon->ploam.to2);
		airoha_pon_mac_reset(pon, false);
	}

	ploam_onu_id_discard(pon);
	airoha_pon_us_profiles_invalidate(pon);
	ploam_eqd_discard(pon);
	airoha_pon_security_reset(pon);

	if (pon->onu.emergency) {
		ploam_state_change(pon, AIROHA_PON_STATE_O7);
		return;
	}

	ploam_state_change(pon, AIROHA_PON_STATE_O1);
	airoha_pon_onu_id_set(pon, PON_PLOAM_ONU_ID_UNASSIGNED, false);
	airoha_pon_reset_ctrl(pon, true);

	if (!pon->ploam.link_enabled)
		return;

	pon->ploam.phy_link_ready = airoha_pon_ploam_sync_check(pon);
	if (pon->ploam.phy_link_ready)
		ploam_link_ready(pon);
}

/**
 * airoha_pon_ploam_emergency_set() - enter or leave the emergency stop state
 * @pon: the PON MAC
 * @on: enter O7 when true, leave it for O1 when false
 *
 * For a link that is not enabled: net/pon refuses the change on an enabled
 * link. The O7 state persists over reboot and power cycle, ITU-T G.9807.1
 * Table C.12.1, so userspace restores it through this call.
 *
 * Context: Called with the net/pon instance lock held. May sleep.
 */
void airoha_pon_ploam_emergency_set(struct airoha_pon *pon, bool on)
{
	if (pon->onu.emergency == on)
		return;

	pon->onu.emergency = on;
	airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_EMERGENCY);
}

/**
 * ploam_eqd_next() - the equalization delay a Ranging_Time asks for
 * @cur: the delay in use, in bit periods at 2.48832 Gbit/s
 * @rt: the Ranging_Time content
 * @next: filled with the new delay, in the same unit
 *
 * An absolute delay replaces @cur; a relative one adds to it or subtracts
 * from it. PLOAM_EQD_MAX is the largest delay the MAC register holds once
 * multiplied by four. ITU-T G.9807.1 Table C.11.7.
 *
 * Return: 0, or -ERANGE for a delay below 0 or above PLOAM_EQD_MAX.
 */
static int ploam_eqd_next(u32 cur, const struct pon_ploam_ranging_time *rt,
			  u32 *next)
{
	u64 eqd = rt->eqd;

	if (!rt->absolute && !rt->positive && rt->eqd > cur)
		return -ERANGE;

	if (!rt->absolute)
		eqd = rt->positive ? (u64)cur + rt->eqd : cur - rt->eqd;

	if (eqd > PLOAM_EQD_MAX)
		return -ERANGE;

	*next = eqd;

	return 0;
}

/**
 * ploam_eqd_refresh() - write the OLT equalization delay to the MAC
 * @pon: the PON MAC
 *
 * The OLT gives the delay in bit periods of the 2.48832 Gbit/s nominal
 * rate (ITU-T G.9807.1 Table C.11.7). The MAC register takes it multiplied
 * by four. The value becomes the base of later in-service
 * adjustments.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_eqd_refresh(struct airoha_pon *pon)
{
	u32 abs = pon->onu.eqd_olt_absolute;

	airoha_pon_eqd_set(pon, abs << 2);
	pon->onu.eqd_olt_init = abs;
}

/**
 * ploam_resync_complete() - resynchronize the transmitter to a new delay
 * @pon: the PON MAC
 *
 * Holds MPI-TX, saves and clears the upstream burst profile valid bits,
 * stops MBI-TX, reprograms the equalization delay from the OLT value,
 * resyncs, restarts MPI-TX and MBI-TX and restores the profile valid bits.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 * Return: 0, -ETIMEDOUT when the resync did not complete, or -EIO when
 * transmit sync did not become ready.
 */
static int ploam_resync_complete(struct airoha_pon *pon)
{
	u32 saved;
	int ret;

	airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX, false);
	saved = airoha_pon_us_profiles_get(pon);
	airoha_pon_us_profiles_invalidate(pon);
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX, false);

	ploam_eqd_refresh(pon);
	ret = airoha_pon_resync(pon);

	airoha_pon_if_enable(pon, AIROHA_PON_IF_MPI_TX, true);
	if (!airoha_pon_tx_sync_ready(pon)) {
		dev_err_ratelimited(pon->dev, "tx sync not ready after resync\n");
		if (!ret)
			ret = -EIO;
	}
	airoha_pon_if_enable(pon, AIROHA_PON_IF_MBI_TX, true);
	airoha_pon_us_profiles_set(pon, saved);

	return ret;
}

/**
 * ploam_eqd_apply() - apply an in-service equalization delay change
 * @pon: the PON MAC
 *
 * A change of more than PLOAM_EQD_DIFF_LIMIT MAC bit periods from the last
 * refreshed value takes a full transmitter resync. A smaller change moves
 * the MAC register by the difference and leaves the base value as it was;
 * a delay equal to the base value lowers the register by one. ITU-T
 * G.9807.1 clause C.13.1.6.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 * Return: 0, or the negative errno of ploam_resync_complete().
 */
static int ploam_eqd_apply(struct airoha_pon *pon)
{
	u32 abs = pon->onu.eqd_olt_absolute;
	u32 init = pon->onu.eqd_olt_init;
	u32 diff, cur;

	diff = abs > init ? abs - init : init - abs;
	diff <<= 2;

	if (diff > PLOAM_EQD_DIFF_LIMIT)
		return ploam_resync_complete(pon);

	cur = airoha_pon_eqd_get(pon);
	if (abs > init)
		cur += diff;
	else if (abs == init)
		cur -= cur ? 1 : 0;
	else
		cur = cur > diff ? cur - diff : 0;
	airoha_pon_eqd_set(pon, cur);

	return 0;
}

/**
 * ploam_recv_refused() - refuse a message the ONU cannot take
 * @pon: the PON MAC
 * @down: the message header
 *
 * Negatively acknowledged with a parameter error. Called only for a message
 * directed at this ONU in O5: from ploam_rx_one() for a message whose
 * content the codec refused, when ploam_rx_unknown passes it, from
 * ploam_recv_profile() for a profile of another upstream line rate and from
 * ploam_recv_ranging_time() for a delay the MAC cannot hold. A
 * broadcast one is ignored. ITU-T G.9807.1 clause C.11.1.3 and
 * Table C.11.2.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_refused(struct airoha_pon *pon,
			       const struct pon_ploam_down *down)
{
	ploam_send_ack(pon, down->seq_no, PON_PLOAM_ACK_PARAM_ERR);
}

/**
 * ploam_profile_acked() - whether a Burst_Profile takes an Acknowledgment
 * @state: the activation state, enum airoha_pon_state
 * @dest: the ONU-ID field of the message
 *
 * A directed Burst_Profile in O5 is acknowledged, ITU-T G.9807.1
 * Table C.11.2; a broadcast one (0x3ff or 0x3fe) is not.
 *
 * Return: true when the profile is acknowledged.
 */
static bool ploam_profile_acked(u8 state, u16 dest)
{
	return state == AIROHA_PON_STATE_O5 &&
	       !pon_ploam_profile_is_broadcast(dest);
}

/**
 * ploam_recv_profile() - handle a Burst_Profile message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Processed in O2-3, O4 and O5. O2-3 takes only the broadcast profiles; a
 * directed profile must carry the ONU-ID. Only 9.95328 Gbit/s upstream
 * profiles apply; a directed profile of another line rate in O5 is refused
 * with a parameter error. The profile goes to the MAC and the PHY; its
 * PON-TAG goes to the MAC. A PON-TAG that differs from the one of the last
 * completed derivation starts the derivation of the shared keys; in O2-3 so
 * does a serial number or a Registration_ID that changed since then, or an
 * OMCI authentication whose keys took slots of the two groups. A
 * directed profile is acknowledged in O5 (ploam_profile_acked()).
 * ITU-T G.9807.1 clause C.11.3.3.1, Table C.11.4, clause C.15.3.3,
 * Table C.11.2, clause C.11.1.3 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_profile(struct airoha_pon *pon,
			       const struct pon_ploam_down *down)
{
	const struct pon_ploam_burst_profile *bp = &down->burst_profile;
	struct phy_pon_burst_profile profile;
	u8 state = pon->onu.state;
	u16 dest = down->onu_id;
	int repeat;
	u32 len;

	if (bp->line_rate != PON_PLOAM_LINE_RATE_XGSPON) {
		if (ploam_profile_acked(state, dest))
			ploam_recv_refused(pon, down);
		return;
	}
	repeat = bp->preamble_repeat & PON_PLOAM_PREAMBLE_MASK_XGSPON;

	len = (bp->preamble_len * repeat) + bp->delimiter_len;

	airoha_pon_us_profile_set(pon, bp->index, len, bp->version);
	airoha_pon_tag_set(pon, bp->pon_tag);
	memcpy(pon->onu.pon_tag, bp->pon_tag, PON_PLOAM_PON_TAG_LEN);

	if ((state == AIROHA_PON_STATE_O2_3 && pon->security.keys_stale) ||
	    memcmp(bp->pon_tag, pon->security.pon_tag, PON_PLOAM_PON_TAG_LEN))
		airoha_pon_security_keys_derive(pon);

	profile.index = bp->index;
	profile.fec = bp->fec;
	profile.delimiter_len = bp->delimiter_len;
	memcpy(profile.delimiter, bp->delimiter, PHY_PON_BURST_PATTERN_LEN);
	profile.preamble_len = bp->preamble_len;
	profile.preamble_repeat = repeat;
	memcpy(profile.preamble, bp->preamble, PHY_PON_BURST_PATTERN_LEN);
	pon_phy_burst_profile_set(pon->phy, &profile);

	if (ploam_profile_acked(state, dest))
		ploam_send_ack(pon, down->seq_no, PON_PLOAM_ACK_OK);
}

/**
 * ploam_recv_assign_onu_id() - handle an Assign_ONU-ID message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Processed only when broadcast to the serial number of the ONU. In O2-3
 * the ONU takes an assignable ONU-ID: the MAC gets it and O4 first, as it
 * needs both to answer the ranging grant; the default Alloc-ID and the OMCC
 * port, which are needed from O5, follow. The default Alloc-ID is reported to
 * net/pon as a tcont-alloc event. In O4 and O5 the same ONU-ID is
 * ignored; a different one deactivates the ONU through
 * airoha_pon_ploam_deactivate(), which discards the configuration, goes to O1
 * and, on an enabled link in sync, restarts the activation. No
 * acknowledgment. ITU-T G.9807.1 clause C.11.3.3.2, Table C.11.6,
 * Table C.6.4 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv_assign_onu_id(struct airoha_pon *pon,
				     const struct pon_ploam_down *down)
{
	u16 id = down->assign_onu_id.onu_id;
	struct pon_event ev = {
		.type = PON_EVENT_TYPE_TCONT_ALLOC,
		.alloc_id = id,
	};
	u8 state = pon->onu.state;

	if (memcmp(pon->onu.sn, down->assign_onu_id.sn, PON_PLOAM_SN_LEN))
		return;

	if (state == AIROHA_PON_STATE_O2_3) {
		if (!pon_ploam_onu_id_is_assignable(id))
			return;

		pon->onu.onu_id = id;
		pon->onu.omcc = id;
		airoha_pon_onu_id_set(pon, id, true);
		ploam_state_change(pon, AIROHA_PON_STATE_O4);
		airoha_pon_onu_assigned(pon, id);
		airoha_pon_event(pon, &ev);
		return;
	}

	if (pon->onu.onu_id == id)
		return;

	airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_ONU_ID);
}

/**
 * ploam_recv_ranging_time() - handle a Ranging_Time message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * In O4 a directed absolute delay is the EqD assignment: the delay is set,
 * the ONU enters O5, waits for transmit sync and acknowledges. In O5 a
 * directed absolute delay, or a directed or broadcast relative one, adjusts
 * the delay in service; a directed message is acknowledged, with a
 * processing error when the transmitter resync the change takes fails. A
 * delay below 0 or above what the MAC register holds changes nothing: in O4
 * the message is ignored, in O5 a directed one is refused with a parameter
 * error. Every other case is ignored. ITU-T G.9807.1 clause C.11.3.3.3,
 * Table C.11.7, Table C.11.2, clause C.11.1.3, Table C.11.27, Table C.12.4
 * and clause C.13.1.6.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv_ranging_time(struct airoha_pon *pon,
				    const struct pon_ploam_down *down)
{
	const struct pon_ploam_ranging_time *rt = &down->ranging_time;
	enum pon_ploam_ack code = PON_PLOAM_ACK_OK;
	bool directed = down->onu_id == pon->onu.onu_id;
	u8 state = pon->onu.state;
	u32 eqd;

	if (rt->absolute && !directed)
		return;

	if (state == AIROHA_PON_STATE_O4 && !rt->absolute)
		return;

	if (ploam_eqd_next(pon->onu.eqd_olt_absolute, rt, &eqd)) {
		if (state == AIROHA_PON_STATE_O5 && directed)
			ploam_recv_refused(pon, down);
		return;
	}

	pon->onu.eqd_olt_absolute = eqd;

	if (state == AIROHA_PON_STATE_O4) {
		ploam_eqd_refresh(pon);

		ploam_state_change(pon, AIROHA_PON_STATE_O5);
		ploam_o5_entry_log(pon, PLOAM_ENTRY_RANGED);

		if (!airoha_pon_tx_sync_ready(pon))
			dev_err(pon->dev, "tx sync not ready on the EqD assignment\n");
		ploam_send_ack(pon, down->seq_no, PON_PLOAM_ACK_OK);
		return;
	}

	if (ploam_eqd_apply(pon))
		code = PON_PLOAM_ACK_PROCESS_ERR;

	if (directed)
		ploam_send_ack(pon, down->seq_no, code);
}

/**
 * ploam_recv_deactivate() - handle a Deactivate_ONU-ID message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Directed or broadcast. In O2-3, O4 and O5 the ONU discards its
 * configuration and goes to O1; in O2-3 the ONU-ID is still unassigned, so
 * only the broadcast matches. No acknowledgment. ITU-T G.9807.1 clause
 * C.11.3.3.4, Table C.11.8 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv_deactivate(struct airoha_pon *pon,
				  const struct pon_ploam_down *down)
{
	airoha_pon_ploam_deactivate(pon, AIROHA_PON_EXIT_DEACTIVATE);
}

/**
 * ploam_recv_disable_sn() - handle a Disable_Serial_Number message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Broadcast only. In O7 the enable option for all ONUs or for the serial
 * number of the ONU leaves the emergency stop through a deactivation to O1,
 * with the transmitter off until the next activation reaches O2-3. In O2-3,
 * O4 and O5 the disable option for all ONUs or for the serial number of the
 * ONU switches the transmitter off first, then discards the security state
 * and enters O7. No acknowledgment. ITU-T G.9807.1 clause C.11.3.3.5,
 * Table C.11.9, Table C.12.1 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv_disable_sn(struct airoha_pon *pon,
				  const struct pon_ploam_down *down)
{
	bool mine = !memcmp(pon->onu.sn, down->disable_sn.sn, PON_PLOAM_SN_LEN);
	u8 mode = down->disable_sn.mode;
	u8 state = pon->onu.state;

	if (state == AIROHA_PON_STATE_O7) {
		if (mode == PON_PLOAM_DISABLE_ALLOW_ALL ||
		    (mode == PON_PLOAM_DISABLE_ALLOW_ONE && mine)) {
			pon->onu.emergency = 0;
			airoha_pon_ploam_deactivate(pon,
						    AIROHA_PON_EXIT_ENABLE_SN);
		}
		return;
	}

	if (mode == PON_PLOAM_DISABLE_DENY_ALL ||
	    (mode == PON_PLOAM_DISABLE_DENY_ONE && mine)) {
		ploam_o5_exit_log(pon, AIROHA_PON_EXIT_DISABLE_SN);
		pon_phy_tx_enable(pon->phy, false);
		airoha_pon_security_reset(pon);
		ploam_state_change(pon, AIROHA_PON_STATE_O7);
		pon->onu.emergency = 1;
	}
}

/**
 * ploam_recv_request_reg() - handle a Request_Registration message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Processed only when directed to the ONU-ID and only in O5. After an OMCI
 * authentication the security layer switches the PLOAM_IK and the KEK
 * first; without a secure mutual association no key switches, the ONU uses
 * the keys of its Registration_ID from O4 on. Then the ONU answers with a
 * Registration message. ITU-T G.9807.1 clause C.11.3.3.6, Table C.11.10,
 * Table C.12.4 and clause C.15.8.2.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_request_reg(struct airoha_pon *pon,
				   const struct pon_ploam_down *down)
{
	airoha_pon_security_registration(pon);
	ploam_send_registration(pon, down->seq_no);
}

/**
 * ploam_alloc_assign() - bind an assigned Alloc-ID to a T-CONT
 * @pon: the PON MAC
 * @alloc: the Alloc-ID
 *
 * An Alloc-ID that is already bound is left as it is. A new binding is
 * reported to net/pon as a tcont-alloc event. ITU-T G.9807.1 Table C.11.11.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Return: 0, or the negative errno of airoha_pon_tcont_add().
 */
static int ploam_alloc_assign(struct airoha_pon *pon, u16 alloc)
{
	struct pon_event ev = {
		.type = PON_EVENT_TYPE_TCONT_ALLOC,
		.alloc_id = alloc,
	};
	int ret;

	if (airoha_pon_alloc_exists(pon, alloc))
		return 0;

	ret = airoha_pon_tcont_add(pon, alloc);
	if (ret)
		return ret;

	airoha_pon_event(pon, &ev);
	return 0;
}

/**
 * ploam_alloc_release() - release a deallocated Alloc-ID
 * @pon: the PON MAC
 * @alloc: the Alloc-ID
 *
 * An Alloc-ID that is not bound is ignored. A released binding is reported
 * to net/pon as a tcont-dealloc event. ITU-T G.9807.1 Table C.11.11.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_alloc_release(struct airoha_pon *pon, u16 alloc)
{
	struct pon_event ev = {
		.type = PON_EVENT_TYPE_TCONT_DEALLOC,
		.alloc_id = alloc,
	};

	if (!airoha_pon_alloc_exists(pon, alloc))
		return;

	airoha_pon_tcont_del(pon, alloc);
	airoha_pon_event(pon, &ev);
}

/**
 * ploam_alloc_id_apply() - carry out an Assign_Alloc-ID message
 * @pon: the PON MAC
 * @alloc: the Alloc-ID of the message
 * @type: the Alloc-ID type of the message
 *
 * A reserved type is a parameter error. The default Alloc-ID, which equals
 * the ONU-ID, is left as it is: an assignment of it is accepted, a
 * deallocation of it is a parameter error. Any other Alloc-ID outside the
 * assignable range is a parameter error. An assignable Alloc-ID is assigned
 * or deallocated as @type says. ITU-T G.9807.1 clause C.6.1.5.7,
 * Table C.11.11 and Table C.6.5.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Return: the completion code of the acknowledgment, PON_PLOAM_ACK_OK,
 * PON_PLOAM_ACK_PARAM_ERR, or PON_PLOAM_ACK_PROCESS_ERR when the T-CONT
 * cannot be bound.
 */
static enum pon_ploam_ack ploam_alloc_id_apply(struct airoha_pon *pon,
					       u16 alloc, u8 type)
{
	if (type != PON_PLOAM_ALLOC_ASSIGN &&
	    type != PON_PLOAM_ALLOC_DEALLOCATE)
		return PON_PLOAM_ACK_PARAM_ERR;
	if (alloc == pon->onu.onu_id)
		return type == PON_PLOAM_ALLOC_DEALLOCATE ?
		       PON_PLOAM_ACK_PARAM_ERR : PON_PLOAM_ACK_OK;
	if (!pon_ploam_alloc_is_assignable(alloc))
		return PON_PLOAM_ACK_PARAM_ERR;

	if (type == PON_PLOAM_ALLOC_DEALLOCATE) {
		ploam_alloc_release(pon, alloc);
		return PON_PLOAM_ACK_OK;
	}

	if (ploam_alloc_assign(pon, alloc))
		return PON_PLOAM_ACK_PROCESS_ERR;

	return PON_PLOAM_ACK_OK;
}

/**
 * ploam_recv_assign_alloc_id() - handle an Assign_Alloc-ID message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Processed only when directed to the ONU-ID and only in O5. The message is
 * carried out by ploam_alloc_id_apply() and always acknowledged, with the
 * completion code it returns. ITU-T G.9807.1 clause C.11.3.3.7,
 * Table C.11.11, Table C.6.5, clause C.11.1.3 and Table C.12.4.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_assign_alloc_id(struct airoha_pon *pon,
				       const struct pon_ploam_down *down)
{
	enum pon_ploam_ack code;

	code = ploam_alloc_id_apply(pon, down->assign_alloc_id.alloc_id,
				    down->assign_alloc_id.type);
	ploam_send_ack(pon, down->seq_no, code);
}

/**
 * ploam_key_control_ack() - the completion code for a Key_Control left
 *	without a Key_Report
 * @err: the negative errno of airoha_pon_security_key_request()
 *
 * ITU-T G.9807.1 clause C.11.1.3 and Table C.11.27.
 *
 * Return: PON_PLOAM_ACK_PARAM_ERR for -ENOKEY, a Confirm that names no key
 * the ONU can confirm; PON_PLOAM_ACK_PROCESS_ERR for every other error.
 */
static enum pon_ploam_ack ploam_key_control_ack(int err)
{
	if (err == -ENOKEY)
		return PON_PLOAM_ACK_PARAM_ERR;

	return PON_PLOAM_ACK_PROCESS_ERR;
}

/**
 * ploam_recv_key_control() - handle a Key_Control message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Processed only in O5, directed or broadcast. A key length other than
 * the 16 bytes of AES-128, or a key index other than the first or the
 * second key of a pair, is refused with a parameter error, broadcast or
 * directed. Otherwise the security layer generates or confirms the key and
 * answers with Key_Report messages. A request it cannot answer that way is
 * acknowledged instead: a Confirm that names no key the ONU can confirm with
 * a parameter error, a failed key creation or key hash with a processing
 * error. ITU-T G.9807.1 clause C.11.3.3.8, Table C.11.12, clause C.11.1.3,
 * Table C.12.4 and clause C.15.5.3.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv_key_control(struct airoha_pon *pon,
				   const struct pon_ploam_down *down)
{
	int ret;

	if (down->key_control.key_length != PON_PLOAM_KEY_LEN_AES128 ||
	    (down->key_control.key_index != PON_PLOAM_KEY_INDEX_FIRST &&
	     down->key_control.key_index != PON_PLOAM_KEY_INDEX_SECOND)) {
		ploam_send_ack(pon, down->seq_no, PON_PLOAM_ACK_PARAM_ERR);
		return;
	}

	ret = airoha_pon_security_key_request(pon, down->key_control.key_index,
					      down->key_control.control,
					      down->seq_no);
	if (ret)
		ploam_send_ack(pon, down->seq_no, ploam_key_control_ack(ret));
}

static bool ploam_reboot_valid(const struct pon_ploam_reboot *rb)
{
	if (rb->depth > PON_PLOAM_REBOOT_DEPTH_MAX ||
	    rb->state > PON_PLOAM_REBOOT_STATE_INACTIVE_ONLY)
		return false;

	if (rb->depth && rb->image > PON_PLOAM_REBOOT_IMAGE_MAX)
		return false;

	return (rb->flags & PON_PLOAM_REBOOT_CALLS_MASK) !=
	       PON_PLOAM_REBOOT_CALLS_MASK;
}

/**
 * ploam_recv_reboot() - handle a Reboot_ONU message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Directed to the ONU-ID, or broadcast to the serial number of the ONU or to
 * every ONU. The message is ignored for a reserved depth, state or call flag
 * value, and for a reserved image value unless the depth is 0, where the
 * image field does not apply. It is also ignored for the "O1 or O2-3 only"
 * state option in any other state. Depth 0 is reported to net/pon as a MIB
 * reset request, every other depth as a reboot request. Both carry the
 * condition on calls in progress of octet 16. No acknowledgment. ITU-T
 * G.9807.1 clause C.11.3.3.19, Table C.11.23A and Table C.11.2.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_reboot(struct airoha_pon *pon,
			      const struct pon_ploam_down *down)
{
	const struct pon_ploam_reboot *rb = &down->reboot;
	u8 state = pon->onu.state;
	u16 dest = down->onu_id;
	struct pon_event ev = {
		.type = PON_EVENT_TYPE_REBOOT_REQ,
		.reboot.depth = rb->depth,
		.reboot.image = rb->image,
		.reboot.calls = rb->flags & PON_PLOAM_REBOOT_CALLS_MASK,
	};

	if (ploam_dest_is_bcast(dest) && !ploam_sn_is_ours_or_any(pon, rb->sn))
		return;

	if (!ploam_reboot_valid(rb))
		return;

	if (rb->state == PON_PLOAM_REBOOT_STATE_INACTIVE_ONLY &&
	    state != AIROHA_PON_STATE_O1 && state != AIROHA_PON_STATE_O2_3)
		return;

	if (!rb->depth)
		ev.type = PON_EVENT_TYPE_MIB_RESET_REQ;

	airoha_pon_event(pon, &ev);
}

/**
 * ploam_recv_unknown() - refuse a message type the ONU does not know
 * @pon: the PON MAC
 * @down: the message header
 *
 * Negatively acknowledged as an unknown message type. ploam_rx_unknown
 * passes only a message directed at this ONU in O5; a broadcast one is
 * ignored. ITU-T G.9807.1 clause C.11.2.2 and clause C.11.1.3.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_recv_unknown(struct airoha_pon *pon,
			       const struct pon_ploam_down *down)
{
	ploam_send_ack(pon, down->seq_no, PON_PLOAM_ACK_UNKNOWN_TYPE);
}

static const struct ploam_rx_rule ploam_rx_rules[] = {
	{ PON_PLOAM_DOWN_BURST_PROFILE, PLOAM_STATES_ACTIVATING,
	  PLOAM_DEST_DIRECTED | PLOAM_DEST_BCAST | PLOAM_DEST_PROFILE_BCAST,
	  ploam_recv_profile },
	{ PON_PLOAM_DOWN_ASSIGN_ONU_ID, PLOAM_STATES_ACTIVATING,
	  PLOAM_DEST_BCAST, ploam_recv_assign_onu_id },
	{ PON_PLOAM_DOWN_RANGING_TIME, PLOAM_STATE(O4) | PLOAM_STATE(O5),
	  PLOAM_DEST_DIRECTED | PLOAM_DEST_BCAST, ploam_recv_ranging_time },
	{ PON_PLOAM_DOWN_DEACTIVATE, PLOAM_STATES_ACTIVATING,
	  PLOAM_DEST_DIRECTED | PLOAM_DEST_BCAST, ploam_recv_deactivate },
	{ PON_PLOAM_DOWN_DISABLE_SN, PLOAM_STATES_ACTIVATING | PLOAM_STATE(O7),
	  PLOAM_DEST_BCAST, ploam_recv_disable_sn },
	{ PON_PLOAM_DOWN_REQUEST_REG, PLOAM_STATE(O5),
	  PLOAM_DEST_DIRECTED, ploam_recv_request_reg },
	{ PON_PLOAM_DOWN_ASSIGN_ALLOC_ID, PLOAM_STATE(O5),
	  PLOAM_DEST_DIRECTED, ploam_recv_assign_alloc_id },
	{ PON_PLOAM_DOWN_KEY_CONTROL, PLOAM_STATE(O5),
	  PLOAM_DEST_DIRECTED | PLOAM_DEST_BCAST, ploam_recv_key_control },
	{ PON_PLOAM_DOWN_SLEEP_ALLOW, 0, 0, NULL },
	{ PON_PLOAM_DOWN_REBOOT_ONU, PLOAM_STATES_ALL,
	  PLOAM_DEST_DIRECTED | PLOAM_DEST_BCAST, ploam_recv_reboot },
};

static const struct ploam_rx_rule ploam_rx_unknown = {
	.states = PLOAM_STATE(O5),
	.dests = PLOAM_DEST_DIRECTED,
	.handle = ploam_recv_unknown,
};

/**
 * ploam_dest_class() - classify the destination of a downstream message
 * @dest: the ONU-ID field of the message
 * @onu_id: the ONU-ID of the ONU, or PON_PLOAM_ONU_ID_UNASSIGNED
 *
 * The broadcast ONU-ID goes before the ONU's own, as an unassigned ONU-ID
 * equals it. ITU-T G.9807.1 clause C.11.2.1 and Table C.6.4.
 *
 * Return: PLOAM_DEST_BCAST, PLOAM_DEST_PROFILE_BCAST, PLOAM_DEST_DIRECTED,
 * or 0 for a message addressed to another ONU.
 */
static u8 ploam_dest_class(u16 dest, u16 onu_id)
{
	if (pon_ploam_onu_id_is_broadcast(dest))
		return PLOAM_DEST_BCAST;
	if (pon_ploam_profile_is_broadcast(dest))
		return PLOAM_DEST_PROFILE_BCAST;
	if (dest == onu_id)
		return PLOAM_DEST_DIRECTED;
	return 0;
}

/**
 * ploam_rx_rule_find() - find the rule of a downstream message type
 * @msg_id: the message type identifier
 *
 * Return: the rule, or ploam_rx_unknown for a type the ONU does not know.
 */
static const struct ploam_rx_rule *ploam_rx_rule_find(u8 msg_id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ploam_rx_rules); i++)
		if (ploam_rx_rules[i].msg_id == msg_id)
			return &ploam_rx_rules[i];

	return &ploam_rx_unknown;
}

/**
 * ploam_rx_accepts() - test a message against a rule
 * @rule: the rule of the message type
 * @state: the activation state, enum airoha_pon_state
 * @dest: the ONU-ID field of the message
 * @onu_id: the ONU-ID of the ONU, or PON_PLOAM_ONU_ID_UNASSIGNED
 *
 * Return: true when the ONU processes the message in @state.
 */
static bool ploam_rx_accepts(const struct ploam_rx_rule *rule, u8 state,
			     u16 dest, u16 onu_id)
{
	return rule->handle && (rule->states & BIT(state)) &&
	       (rule->dests & ploam_dest_class(dest, onu_id));
}

/**
 * ploam_rx_count() - count a received downstream message
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Counts the known message types that are directed at the ONU-ID or
 * broadcast. A Disable_Serial_Number counts only when it carries the serial
 * number of the ONU.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_rx_count(struct airoha_pon *pon,
			   const struct pon_ploam_down *down)
{
	if (down->msg_id >= AIROHA_PON_PLOAM_DOWN_IDS)
		return;

	if (down->onu_id != pon->onu.onu_id &&
	    !pon_ploam_profile_is_broadcast(down->onu_id))
		return;

	if (down->msg_id == PON_PLOAM_DOWN_DISABLE_SN &&
	    memcmp(pon->onu.sn, down->disable_sn.sn, PON_PLOAM_SN_LEN))
		return;

	pon->tc.rx_msg[down->msg_id]++;
}

/**
 * ploam_parse() - parse one downstream message
 * @msg: PLOAM_DOWN_WORDS words, in wire byte order
 * @down: filled in with the parsed message
 *
 * A downstream message is 13 words (PLOAM_DOWN_WORDS). The codec reads the
 * header for every message and the content for the ones it knows. A message
 * type it does not decode, such as the NG-PON2 set, still reaches the
 * dispatch with its header, so that ploam_recv_unknown() can answer it. So
 * does a message whose content the codec refused, for ploam_recv_refused().
 *
 * Return: 0 when @down holds the whole message, -EOPNOTSUPP when it holds
 * the header of a type the codec does not decode, -EINVAL when it holds the
 * header of a message whose content the codec refused.
 */
static int ploam_parse(const __be32 *msg, struct pon_ploam_down *down)
{
	return pon_ploam_down_parse(msg, PLOAM_DOWN_WORDS * sizeof(*msg), down);
}

/**
 * ploam_recv() - dispatch one downstream message to its handler
 * @pon: the PON MAC
 * @down: the parsed message
 *
 * Calls the handler of the message type when ploam_rx_rules (or
 * ploam_rx_unknown) accepts the state and the destination. Sleep_Allow is
 * ignored: ONU power management is not enabled, ITU-T G.9807.1
 * Table C.11.2. The message types are Table C.11.2.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_recv(struct airoha_pon *pon,
		       const struct pon_ploam_down *down)
{
	const struct ploam_rx_rule *rule = ploam_rx_rule_find(down->msg_id);

	if (ploam_rx_accepts(rule, pon->onu.state, down->onu_id,
			     pon->onu.onu_id))
		rule->handle(pon, down);
}

/**
 * ploam_rx_one() - count and handle one downstream message
 * @pon: the PON MAC
 * @msg: the raw message, PLOAM_DOWN_WORDS words
 *
 * A message that failed its MIC check is dropped before it is counted or
 * handled, ITU-T G.9807.1 clause C.11.2.5. The MAC appends the check result
 * to the 12 message words (PLOAMd_RDATA bit 0, 1 for a good MIC) and counts
 * the failure in RX_MIC_ERR_CNT (AIROHA_PON_TC_PLOAM_MIC). A message whose
 * content the codec refused is counted and refused with a parameter error,
 * ITU-T G.9807.1 clause C.11.1.3. Every other message is counted and
 * handled; a conforming OLT never sends the same message twice in a row, as
 * its sequence number changes with every message (clause C.11.2.3).
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_rx_one(struct airoha_pon *pon, const __be32 *msg)
{
	struct pon_ploam_down down;
	int ret;

	if (!(be32_to_cpu(msg[PLOAM_DOWN_MIC_STATUS]) & PON_PLOAMD_MIC_OK)) {
		dev_dbg(pon->dev, "PLOAM %08x dropped, MIC check failed\n",
			be32_to_cpu(msg[0]));
		return;
	}

	ret = ploam_parse(msg, &down);
	if (ret && ret != -EOPNOTSUPP && ret != -EINVAL)
		return;

	ploam_rx_count(pon, &down);

	if (ret != -EINVAL)
		ploam_recv(pon, &down);
	else if (ploam_rx_accepts(&ploam_rx_unknown, pon->onu.state,
				  down.onu_id, pon->onu.onu_id))
		ploam_recv_refused(pon, &down);
}

/**
 * ploam_rx_drain() - read and handle every message in the receive FIFO
 * @pon: the PON MAC
 *
 * A FIFO that holds less than one message is left as it is: the message is
 * still being written. The receive interrupt it raises when complete runs
 * the drain again.
 *
 * One run handles at most PLOAM_RX_BUDGET messages, more than the FIFO
 * holds. A FIFO that still holds a message then sets the receive status in
 * the latch again and queues the interrupt item, so that the instance lock
 * is released in between and the other items and the netlink requests run.
 *
 * An overrun of the FIFO, where the MAC dropped at least one message, is
 * counted and logged before the FIFO is read.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_rx_drain(struct airoha_pon *pon)
{
	struct airoha_pon_ploam *pp = &pon->ploam;
	__be32 msg[PLOAM_DOWN_WORDS];
	unsigned int budget;
	unsigned long flags;
	int depth;

	if (airoha_pon_ploam_recv_overrun(pon)) {
		pp->rx_overruns++;
		dev_warn_ratelimited(pon->dev,
				     "PLOAM receive FIFO overrun %llu, messages lost\n",
				     pp->rx_overruns);
	}

	for (budget = PLOAM_RX_BUDGET; budget; budget--) {
		depth = airoha_pon_ploam_recv(pon, msg, PLOAM_DOWN_WORDS);
		if (depth <= 0)
			return;
		ploam_rx_one(pon, msg);
		if (depth <= PLOAM_DOWN_WORDS)
			return;
	}

	spin_lock_irqsave(&pp->irq_lock, flags);
	pp->irq_status |= PON_INT_PLOAMD_RECV;
	spin_unlock_irqrestore(&pp->irq_lock, flags);
	ploam_irq_queue(pon);
}

/**
 * ploam_err_int_throttle() - mask the error interrupts under a storm
 * @pon: the PON MAC
 * @count: the error interrupts taken since the last call
 *
 * Counts the error interrupts over a window of one second; a call after the
 * window ended starts a new one with its own count. Once the count of a
 * window reaches PON_ERR_INT_RATE_LIMIT, the throttled sources are masked
 * until the next O4 entry.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
static void ploam_err_int_throttle(struct airoha_pon *pon, u32 count)
{
	struct airoha_pon_ploam *pp = &pon->ploam;

	if (!pp->err_int_window ||
	    time_after(jiffies, pp->err_int_window + HZ)) {
		pp->err_int_window = jiffies;
		pp->err_int_count = 0;
	}

	pp->err_int_count += count;
	if (pp->err_int_count < PON_ERR_INT_RATE_LIMIT)
		return;

	pp->err_int_window = 0;
	pp->err_int_count = 0;
	airoha_pon_int_enable_set(pon, airoha_pon_int_enable_get(pon) &
				  ~PON_INT_ERR_THROTTLED);
	pp->err_int_throttled = true;
}

/**
 * ploam_error_group() - handle the error interrupt group
 * @pon: the PON MAC
 * @status: the interrupt status taken
 * @tx: the transmit error detail status
 * @count: the error interrupts taken since the last call
 *
 * A late start of an upstream burst takes a full transmitter resync.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_error_group(struct airoha_pon *pon, u32 status, u32 tx,
			      u32 count)
{
	if ((status & PON_INT_TX_ERR) && (tx & PON_TX_ERR_LATE_START))
		ploam_resync_complete(pon);

	ploam_err_int_throttle(pon, count);
}

/**
 * ploam_err_int_restore() - re-enable the throttled error interrupts
 * @pon: the PON MAC
 *
 * Context: Called with the net/pon instance lock held.
 */
static void ploam_err_int_restore(struct airoha_pon *pon)
{
	struct airoha_pon_ploam *pp = &pon->ploam;

	if (!pp->err_int_throttled)
		return;

	airoha_pon_int_enable_set(pon, airoha_pon_int_enable_get(pon) |
				  PON_INT_ERR_THROTTLED);
	pp->err_int_throttled = false;
}

/**
 * ploam_sn_sent() - count the Serial_Number_ONU responses the MAC sent
 * @pon: the PON MAC
 * @count: the responses sent since the last call
 *
 * The MAC answers a serial number grant in O2-3 itself, ITU-T G.9807.1
 * Table C.12.4. Once more than PLOAM_SN_SENT_RESET_LIMIT responses go
 * unanswered, the burst profiles are discarded, as the PHY reset clears its
 * copy, and the MAC and the PHY are reset. The count restarts on O1, O4,
 * O5 and O7, so a response the OLT answered with an ONU-ID ends it. This
 * recovery follows the vendor driver; the Recommendation defines no such
 * rule.
 *
 * Context: The instance's context, with the net/pon instance lock held. May
 * sleep.
 */
static void ploam_sn_sent(struct airoha_pon *pon, u32 count)
{
	struct airoha_pon_ploam *pp = &pon->ploam;
	int unanswered;
	int ret;

	pon->tc.tx_msg[PON_PLOAM_UP_SERIAL_NUMBER] += count;

	pp->sn_sent_count += count;
	if (pp->sn_sent_count <= PLOAM_SN_SENT_RESET_LIMIT)
		return;

	unanswered = pp->sn_sent_count;
	pp->sn_sent_count = 0;
	airoha_pon_us_profiles_invalidate(pon);
	airoha_pon_reset_ctrl(pon, true);
	ret = phy_reset(pon->phy);
	airoha_pon_reset_ctrl(pon, false);
	if (ret)
		dev_err(pon->dev,
			"%d serial number responses unanswered, PON reset failed: %pe\n",
			unanswered, ERR_PTR(ret));
	else
		dev_warn(pon->dev,
			 "%d serial number responses unanswered, PON reset\n",
			 unanswered);
}

/**
 * ploam_isr() - the PON MAC interrupt
 * @irq: the interrupt number
 * @arg: the PON MAC
 *
 * The line is level triggered, so the enabled status is read and cleared
 * here, together with the error detail status. The work is deferred to the
 * instance's context.
 *
 * Context: Hard interrupt. Takes the latch lock.
 * Return: IRQ_HANDLED.
 */
static irqreturn_t ploam_isr(int irq, void *arg)
{
	struct airoha_pon *pon = arg;
	struct airoha_pon_ploam *pp = &pon->ploam;
	u32 status, enable, tx = 0;
	unsigned long flags;

	enable = airoha_pon_int_enable_get(pon);
	status = airoha_pon_int_status_ack(pon, enable);

	if (status & PON_INT_GROUP_ERROR)
		tx = airoha_pon_err_status_ack(pon);

	spin_lock_irqsave(&pp->irq_lock, flags);
	pp->irq_status |= status;
	pp->irq_tx |= tx;
	if (status & PON_INT_SN_SENT)
		pp->irq_sn_sent++;
	if (status & PON_INT_REG_SENT)
		pp->irq_reg_sent++;
	if (status & PON_INT_GROUP_ERROR)
		pp->irq_err++;
	spin_unlock_irqrestore(&pp->irq_lock, flags);

	ploam_irq_queue(pon);

	return IRQ_HANDLED;
}

/**
 * ploam_irq_work() - the deferred half of the MAC interrupt
 * @pdev: PON device structure
 * @work: the interrupt item
 *
 * Drains the latch the interrupt fills, then acts on it in order: the
 * Registration messages the MAC sent in O4, which only count; the PLOAM
 * FIFO; the serial number responses; the error group.
 * The FIFO goes before the serial number responses, so that an
 * Assign_ONU-ID that arrived together with the response that reaches
 * PLOAM_SN_SENT_RESET_LIMIT is not lost to the reset.
 *
 * Context: The instance's context, with @pdev->lock held. Takes the latch
 * lock. May sleep.
 */
static void ploam_irq_work(struct pon_dev *pdev, struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;
	struct airoha_pon_ploam *pp = &pon->ploam;
	u32 status, tx, sn_sent, reg_sent, err;
	unsigned long flags;

	spin_lock_irqsave(&pp->irq_lock, flags);
	status = pp->irq_status;
	tx = pp->irq_tx;
	pp->irq_status = 0;
	pp->irq_tx = 0;
	sn_sent = pp->irq_sn_sent;
	pp->irq_sn_sent = 0;
	reg_sent = pp->irq_reg_sent;
	pp->irq_reg_sent = 0;
	err = pp->irq_err;
	pp->irq_err = 0;
	spin_unlock_irqrestore(&pp->irq_lock, flags);

	pon->tc.tx_msg[PON_PLOAM_UP_REGISTRATION] += reg_sent;
	if (status & PON_INT_PLOAMD_RECV)
		ploam_rx_drain(pon);

	if (sn_sent)
		ploam_sn_sent(pon, sn_sent);

	if (status & PON_INT_GROUP_ERROR)
		ploam_error_group(pon, status, tx, err);
}

/**
 * ploam_state_report_work() - report the current activation state again
 * @pdev: PON device structure
 * @work: the state report item
 *
 * Context: The instance's context, with @pdev->lock held.
 */
static void ploam_state_report_work(struct pon_dev *pdev,
				    struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;

	airoha_pon_ploam_notify(pon, pon->onu.state);
}

/**
 * airoha_pon_identity_serial_set() - set the ONU serial number
 * @pon: the PON MAC
 * @sn: eight bytes, a four-byte vendor id then a four-byte serial
 *
 * Keeps the copy the activation core matches against Assign_ONU-ID,
 * Disable_Serial_Number and Reboot_ONU. Programs the same value into the
 * MAC, which answers a serial number grant from it. The driver carries
 * no serial of its own, so the upstream link stays down until userspace
 * calls this. ITU-T G.9807.1 clause C.11.2.6.1 and clause C.11.2.6.2.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_identity_serial_set(struct airoha_pon *pon, const u8 *sn)
{
	memcpy(pon->onu.sn, sn, PON_PLOAM_SN_LEN);
	pon->security.keys_stale = true;
	airoha_pon_serial_set(pon, sn);
}

/**
 * airoha_pon_identity_reg_id_set() - set the ONU registration id
 * @pon: the PON MAC
 * @reg_id: thirty-six bytes, zero padded
 *
 * Keeps the copy the Registration message carries and programs the same
 * value into the MAC. ITU-T G.9807.1 Table C.11.25.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_identity_reg_id_set(struct airoha_pon *pon, const u8 *reg_id)
{
	memcpy(pon->onu.reg_id, reg_id, PON_PLOAM_REG_ID_LEN);
	pon->security.keys_stale = true;
	airoha_pon_reg_id_set(pon, pon->onu.reg_id);
}

/**
 * airoha_pon_ploam_init() - set the activation engine up once
 * @pon: the PON MAC
 *
 * The identity defaults hold until userspace delivers the real ones through
 * dev-set. The activation state starts as O1, as the ONU enters O1 when it
 * powers up (ITU-T G.9807.1 Table C.12.1) and ACTIVATION_ST resets to 1.
 *
 * Context: Probe, before the net/pon device exists.
 */
void airoha_pon_ploam_init(struct airoha_pon *pon)
{
	struct airoha_pon_onu *onu = &pon->onu;

	spin_lock_init(&pon->ploam.irq_lock);
	pon_work_init(&pon->ploam.state_report, ploam_state_report_work);

	onu->state = AIROHA_PON_STATE_O1;
	onu->onu_id = PON_PLOAM_ONU_ID_UNASSIGNED;
	onu->omcc = PON_PLOAM_ONU_ID_UNASSIGNED;
}

/**
 * airoha_pon_ploam_register() - start the activation core and take the ISR
 * @pon: the PON MAC
 *
 * The line is level triggered and the handler clears the sources it takes.
 * The interrupt is only live while the core runs.
 *
 * Context: Probe. May sleep.
 * Return: 0, -ENXIO without an interrupt, or the negative errno of
 * request_irq().
 */
int airoha_pon_ploam_register(struct airoha_pon *pon)
{
	struct airoha_pon_ploam *pp = &pon->ploam;
	int ret;

	if (pon->irq <= 0)
		return -ENXIO;

	pon_work_init(&pp->irq_work, ploam_irq_work);
	pon_delayed_work_init(&pp->to1, ploam_to1_timeout);
	pon_delayed_work_init(&pp->to2, ploam_to2_timeout);
	pon_delayed_work_init(&pon->tc.fold, ploam_tc_fold_work);

	ret = request_irq(pon->irq, ploam_isr, 0, "airoha-pon", pon);
	if (!ret)
		return 0;

	pon_delayed_work_shutdown(&pp->to1);
	pon_delayed_work_shutdown(&pp->to2);
	pon_delayed_work_shutdown(&pon->tc.fold);
	return ret;
}

/**
 * airoha_pon_ploam_int_init() - unmask the interrupt sources the engine uses
 * @pon: the PON MAC
 *
 * Runs after the MAC settings are applied and after the net/pon device is
 * registered, so that no source can fire into a MAC that is still being
 * configured or into a device that does not exist yet. Every other source
 * stays masked.
 *
 * Context: Probe.
 */
void airoha_pon_ploam_int_init(struct airoha_pon *pon)
{
	airoha_pon_int_status_clear(pon, U32_MAX);
	airoha_pon_int_enable_set(pon, PON_INT_ENABLE_SET);
}

/**
 * airoha_pon_ploam_unregister() - release the ISR and stop the timers
 * @pon: the PON MAC
 *
 * Only the timers are stopped here. The instance lock is not held on this
 * path, so the queued items are not canceled individually;
 * pon_dev_unregister() dropped whatever was on the list. Nothing was queued
 * since.
 *
 * Context: Probe failure or remove, after net/pon unregistration. May sleep.
 */
void airoha_pon_ploam_unregister(struct airoha_pon *pon)
{
	struct airoha_pon_ploam *pp = &pon->ploam;

	airoha_pon_int_status_clear(pon, U32_MAX);
	airoha_pon_int_enable_set(pon, 0);
	free_irq(pon->irq, pon);

	pon_delayed_work_shutdown(&pp->to1);
	pon_delayed_work_shutdown(&pp->to2);
	pon_delayed_work_shutdown(&pon->tc.fold);
}

#if IS_ENABLED(CONFIG_NET_AIROHA_PON_KUNIT_TEST)
#include "airoha_pon_ploam_test.c"
#endif
