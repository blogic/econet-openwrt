// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * The plain registers of the PON MAC: the identity; the interface stops and
 * the software reset; the upstream burst profiles; the equalization delay
 * and the transmit resynchronization; the capability bits.
 *
 * The few helpers here that can fail do so only by timing out on a register
 * the hardware never acknowledges, which means the MAC is wedged. The
 * activation state machine and the teardown paths call them for effect and
 * do not test the result: there is no recovery to attempt at that point.
 * The OLT deactivates an ONU that has stopped answering; a reset is what
 * follows either way. A caller that can act on a failure does test it.
 */

#include <kunit/static_stub.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/unaligned.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

/**
 * struct tc_latch - where one counter latch of the TC layer lives
 * @reg: the register offset
 * @mask: the field of the latch within the register
 */
struct tc_latch {
	u16 reg;
	u32 mask;
};

static const struct tc_latch tc_latches[AIROHA_PON_TC_LATCHES] = {
	[AIROHA_PON_TC_HLEND_HEC_1] = { PON_REG_CNT_RX_HLEND_HEC,
					PON_CNT_HEC_1ERR },
	[AIROHA_PON_TC_HLEND_HEC_2] = { PON_REG_CNT_RX_HLEND_HEC,
					PON_CNT_HEC_2ERR },
	[AIROHA_PON_TC_HLEND_HEC_3] = { PON_REG_CNT_RX_HLEND_HEC,
					PON_CNT_HEC_3ERR },
	[AIROHA_PON_TC_ALLOC_HEC_1] = { PON_REG_CNT_RX_ALLOC_HEC,
					PON_CNT_HEC_1ERR },
	[AIROHA_PON_TC_ALLOC_HEC_2] = { PON_REG_CNT_RX_ALLOC_HEC,
					PON_CNT_HEC_2ERR },
	[AIROHA_PON_TC_ALLOC_HEC_3] = { PON_REG_CNT_RX_ALLOC_HEC,
					PON_CNT_HEC_3ERR },
	[AIROHA_PON_TC_HDR_HEC_1] = { PON_REG_CNT_RX_HDR_HEC,
				      PON_CNT_HEC_1ERR },
	[AIROHA_PON_TC_HDR_HEC_2] = { PON_REG_CNT_RX_HDR_HEC,
				      PON_CNT_HEC_2ERR },
	[AIROHA_PON_TC_HDR_HEC_3] = { PON_REG_CNT_RX_HDR_HEC,
				      PON_CNT_HEC_3ERR },
	[AIROHA_PON_TC_SFC_HEC] = { PON_REG_CNT_RX_PHY_HEC,
				    PON_CNT_PHY_HEC_SFC },
	[AIROHA_PON_TC_PON_ID_HEC] = { PON_REG_CNT_RX_PHY_HEC,
				       PON_CNT_PHY_HEC_PON_ID },
	[AIROHA_PON_TC_PLOAM_MIC] = { PON_REG_CNT_RX_MIC_ERR,
				      PON_CNT_MIC_ERR_PLOAM },
	[AIROHA_PON_TC_OMCI_MIC] = { PON_REG_CNT_RX_MIC_ERR,
				     PON_CNT_MIC_ERR_OMCI },
	[AIROHA_PON_TC_ETH_FCS] = { PON_REG_CNT_RX_ETH_FCS_ERR,
				    PON_CNT_WHOLE },
	[AIROHA_PON_TC_KEY_ERR] = { PON_REG_CNT_RX_KEY_ERR, PON_CNT_WHOLE },
	[AIROHA_PON_TC_LOST_WORDS] = { PON_REG_CNT_RX_LOST_WORDS,
				       PON_CNT_WHOLE },
	[AIROHA_PON_TC_INVALID_PROF] = { PON_REG_CNT_INVALID_PROF_GRANT,
					 PON_CNT_WHOLE },
	[AIROHA_PON_TC_RX_PLOAMD] = { PON_REG_CNT_RX_PLOAMD, PON_CNT_WHOLE },
	[AIROHA_PON_TC_TX_PLOAMU] = { PON_REG_CNT_TX_PLOAMU, PON_CNT_WHOLE },
	[AIROHA_PON_TC_TX_XGEM] = { PON_REG_CNT_TX_XGEM, PON_CNT_WHOLE },
	[AIROHA_PON_TC_RX_BYTES] = { PON_REG_CNT_RX_NON_IDLE_BYTES,
				     PON_CNT_WHOLE },
	[AIROHA_PON_TC_TX_BYTES] = { PON_REG_CNT_TX_NON_IDLE_BYTES,
				     PON_CNT_WHOLE },
	[AIROHA_PON_TC_TX_NLF_XGEM] = { PON_REG_CNT_TX_NLF_XGEM,
					PON_CNT_WHOLE },
	[AIROHA_PON_TC_TX_ACK_PLOAMU] = { PON_REG_CNT_TX_ACK_PLOAMU,
					  PON_CNT_WHOLE },
};

/**
 * airoha_pon_rmw() - change the masked bits of a MAC register
 * @pon: the PON MAC
 * @reg: the register offset
 * @mask: the bits to change
 * @val: the new value of the bits in @mask
 *
 * Context: Any context. The caller serializes the register.
 */
void airoha_pon_rmw(struct airoha_pon *pon, u32 reg, u32 mask, u32 val)
{
	u32 tmp = readl(pon->base + reg);

	writel((tmp & ~mask) | (val & mask), pon->base + reg);
}

/**
 * airoha_pon_serial_set() - set the ONU serial number
 * @pon: the PON MAC
 * @sn: eight bytes, a four-byte vendor id then a four-byte vendor-specific
 *      serial
 *
 * See ITU-T G.9807.1 clauses C.11.2.6.1 and C.11.2.6.2.
 */
void airoha_pon_serial_set(struct airoha_pon *pon, const u8 *sn)
{
	writel(get_unaligned_be32(sn), pon->base + PON_REG_VENDOR_ID);
	writel(get_unaligned_be32(sn + 4), pon->base + PON_REG_VS_SN);
}

/**
 * airoha_pon_reg_id_set() - set the 36-byte registration id
 * @pon: the PON MAC
 * @reg_id: the registration id bytes
 *
 * Nine words, the highest-numbered bytes first, each word packed most
 * significant byte first. See ITU-T G.9807.1 Table C.11.25.
 */
void airoha_pon_reg_id_set(struct airoha_pon *pon, const u8 *reg_id)
{
	unsigned int word;

	for (word = 0; word < PON_RGS_ID_WORDS; word++)
		writel(get_unaligned_be32(&reg_id[PON_PLOAM_REG_ID_LEN -
						  sizeof(u32) * (word + 1)]),
		       pon->base + PON_REG_RGS_ID_BASE + sizeof(u32) * word);
}

/**
 * airoha_pon_onu_id_set() - set the ONU-id assigned by the OLT
 * @pon: the PON MAC
 * @onu_id: the ONU-id
 * @valid: whether the ONU-id is valid
 *
 * The field is 10 bits wide. See ITU-T G.9807.1 clause C.6.1.5.6.
 */
void airoha_pon_onu_id_set(struct airoha_pon *pon, u16 onu_id, bool valid)
{
	airoha_pon_rmw(pon, PON_REG_ONU_ID, PON_ONU_ID_VALID | PON_ONU_ID_ID,
		       FIELD_PREP(PON_ONU_ID_ID, onu_id) |
		       (valid ? PON_ONU_ID_VALID : 0));
}

/**
 * airoha_pon_tag_set() - set the eight-byte PON tag
 * @pon: the PON MAC
 * @tag: the PON tag bytes
 *
 * The MAC takes the PON-TAG into the session key derivation. See ITU-T
 * G.9807.1 Table C.11.4 and formula C.15-3 of clause C.15.3.3.
 */
void airoha_pon_tag_set(struct airoha_pon *pon, const u8 *tag)
{
	writel(get_unaligned_be32(tag + 4), pon->base + PON_REG_PON_TAG_0);
	writel(get_unaligned_be32(tag), pon->base + PON_REG_PON_TAG_1);
}

/**
 * airoha_pon_act_state_set() - mirror the activation state to the MAC
 * @pon: the PON MAC
 * @state: the new activation state, an enum airoha_pon_state value
 *
 * See ITU-T G.9807.1 Table C.12.1.
 */
void airoha_pon_act_state_set(struct airoha_pon *pon, u8 state)
{
	airoha_pon_rmw(pon, PON_REG_ACTIVATION_ST, PON_ACT_ST,
		       FIELD_PREP(PON_ACT_ST, state));
}

/**
 * airoha_pon_mac_held() - whether the MAC software reset is held
 * @pon: the PON MAC
 *
 * A held MAC completes no table command and no interface stop, so the
 * callers that would wait for one ask first.
 *
 * Return: true while the reset is held.
 */
bool airoha_pon_mac_held(struct airoha_pon *pon)
{
	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_mac_held, pon);

	return !(readl(pon->base + PON_REG_SW_RST) & PON_SW_RST_MAC_N);
}

/**
 * airoha_pon_if_enable() - start or stop MAC interfaces
 * @pon: the PON MAC
 * @sel: the interfaces, a mask of AIROHA_PON_IF_* bits
 * @on: start when true, stop when false
 *
 * A stop waits for the selected interfaces to report done, unless the MAC
 * is held in reset, where nothing runs that could report it.
 *
 * Context: Process context. A stop may sleep.
 * Return: 0, or -ETIMEDOUT when a stop does not complete.
 */
int airoha_pon_if_enable(struct airoha_pon *pon, u32 sel, bool on)
{
	u32 bits = 0, done = 0;
	u32 val;
	int ret;

	if (sel & AIROHA_PON_IF_MBI_RX) {
		bits |= PON_STOP_MBI_RX;
		done |= PON_STOP_MBI_RX_DONE;
	}
	if (sel & AIROHA_PON_IF_MBI_TX) {
		bits |= PON_STOP_MBI_TX;
		done |= PON_STOP_MBI_TX_DONE;
	}
	if (sel & AIROHA_PON_IF_MPI_RX) {
		bits |= PON_STOP_MPI_RX;
		done |= PON_STOP_MPI_RX_DONE;
	}
	if (sel & AIROHA_PON_IF_MPI_TX) {
		bits |= PON_STOP_MPI_TX;
		done |= PON_STOP_MPI_TX_DONE;
	}

	airoha_pon_rmw(pon, PON_REG_MBI_MPI_STOP, bits, on ? 0 : bits);

	if (on || airoha_pon_mac_held(pon))
		return 0;

	ret = readl_poll_timeout(pon->base + PON_REG_MBI_MPI_STOP, val,
				 (val & done) == done,
				 AIROHA_PON_IF_STOP_POLL_US,
				 AIROHA_PON_IF_STOP_TIMEOUT_US);
	if (ret)
		dev_warn_ratelimited(pon->dev,
				     "interface stop 0x%x did not complete, status 0x%08x\n",
				     sel, val);

	return ret;
}

/**
 * airoha_pon_mac_reset() - hold or release the MAC software reset
 * @pon: the PON MAC
 * @hold: hold the reset when true, release it when false
 *
 * The counter latches are folded before and taken as the new baseline after,
 * because the reset can clear them. A held MAC takes no table command, so
 * the GEM port counters are folded before the hold and the GEM port table
 * gets the changes of the hold after the release, see
 * airoha_pon_gem_tables_hold() and airoha_pon_gem_tables_restore().
 *
 * Context: At probe or remove, or with the net/pon instance lock held, which
 * serializes the counter totals and the GEM port tables.
 */
void airoha_pon_mac_reset(struct airoha_pon *pon, bool hold)
{
	bool held = airoha_pon_mac_held(pon);

	if (hold && !held)
		airoha_pon_gem_tables_hold(pon);

	airoha_pon_tc_fold(pon);
	airoha_pon_rmw(pon, PON_REG_SW_RST, PON_SW_RST_MAC_N,
		       hold ? 0 : PON_SW_RST_MAC_N);
	airoha_pon_tc_rebase(pon);

	if (!hold && held)
		airoha_pon_gem_tables_restore(pon);
}

/**
 * tc_latch_width() - the largest value of one counter latch
 * @latch: an enum airoha_pon_tc_latch value
 *
 * Return: the field mask of the latch, shifted down to bit 0.
 */
static u32 tc_latch_width(unsigned int latch)
{
	u32 mask = tc_latches[latch].mask;

	return mask >> __ffs(mask);
}

/**
 * tc_latch_read() - read one counter latch
 * @pon: the PON MAC
 * @latch: an enum airoha_pon_tc_latch value
 *
 * Return: the value of the latch.
 */
static u32 tc_latch_read(struct airoha_pon *pon, unsigned int latch)
{
	const struct tc_latch *entry = &tc_latches[latch];

	return (readl(pon->base + entry->reg) & entry->mask) >>
	       __ffs(entry->mask);
}

/**
 * airoha_pon_tc_fold() - add what the counter latches gained to the totals
 * @pon: the PON MAC
 *
 * A latch is 8, 16 or 32 bits wide. The fold takes the gain modulo the width
 * of the latch, which assumes that a full latch wraps; the AN7581 register
 * guide does not say whether it wraps or saturates. Runs before every
 * operation that can clear the latches, on every read of the counters and
 * from a timer every AIROHA_PON_TC_FOLD_MS. A latch that gains more than its
 * width holds between two folds loses the excess.
 *
 * On a bad link the 8-bit HEC latches of RX_HLEND_HEC_CNT, RX_ALLOC_HEC_CNT
 * and RX_HDR_HEC_CNT can fill between two folds. The downstream carries one
 * HLend per 125 us frame; up to 2047 allocation structures per frame (ITU-T
 * G.9807.1 clause C.8.1.1.1); an XGEM header as often as every 8 bytes
 * (clause C.9.1.4). The last two latches can fill within microseconds. The
 * HEC totals are therefore a lower bound.
 *
 * Context: At probe or remove, or with the net/pon instance lock held, which
 * serializes the counter totals.
 */
void airoha_pon_tc_fold(struct airoha_pon *pon)
{
	struct airoha_pon_tc *tc = &pon->tc;
	unsigned int i;

	for (i = 0; i < AIROHA_PON_TC_LATCHES; i++) {
		u32 now = tc_latch_read(pon, i);

		WRITE_ONCE(tc->total[i], tc->total[i] +
			   ((now - tc->last[i]) & tc_latch_width(i)));
		tc->last[i] = now;
	}
}

/**
 * airoha_pon_tc_fcs_errors() - the Ethernet frames received with a wrong FCS
 * @pon: the PON MAC
 *
 * The total of the last fold, at most AIROHA_PON_TC_FOLD_MS old while the
 * link is enabled. The count is one for the whole MAC, over all GEM ports.
 *
 * Context: Any context; takes no lock.
 * Return: the count.
 */
u64 airoha_pon_tc_fcs_errors(struct airoha_pon *pon)
{
	return READ_ONCE(pon->tc.total[AIROHA_PON_TC_ETH_FCS]);
}

/**
 * airoha_pon_tc_rebase() - take the counter latches as the new baseline
 * @pon: the PON MAC
 *
 * Runs after every operation that can clear the latches, so that the next
 * fold adds what they gained since and nothing else.
 *
 * Context: At probe or remove, or with the net/pon instance lock held.
 */
void airoha_pon_tc_rebase(struct airoha_pon *pon)
{
	unsigned int i;

	for (i = 0; i < AIROHA_PON_TC_LATCHES; i++)
		pon->tc.last[i] = tc_latch_read(pon, i);
}

/**
 * tc_hec_total() - add up the one, two and three error totals of one HEC
 * @tc: the counters of the TC layer
 * @first: the one error latch of the HEC, an enum airoha_pon_tc_latch value
 *
 * Return: the sum of the three totals.
 */
static u64 tc_hec_total(const struct airoha_pon_tc *tc, unsigned int first)
{
	return tc->total[first] + tc->total[first + 1] + tc->total[first + 2];
}

/**
 * airoha_pon_tc_stats() - read the counters of the TC layer
 * @pon: the PON MAC
 * @stats: the members this MAC keeps are set, the others are left alone
 *
 * The PSBd HEC count adds the superframe counter and operation control
 * structures, the XGTC HEC count the HLend and the allocation structures.
 * See ITU-T G.988 clauses 9.2.15, 9.2.16 and 9.2.17.
 *
 * Context: With the net/pon instance lock held.
 */
void airoha_pon_tc_stats(struct airoha_pon *pon, struct pon_tc_stats *stats)
{
	struct pon_ploam_ds_stats *ds = &stats->ploam_ds;
	struct pon_ploam_us_stats *us = &stats->ploam_us;
	struct pon_xgtc_stats *xgtc = &stats->xgtc;
	const struct airoha_pon_tc *tc = &pon->tc;
	u64 hlend, alloc, hdr;

	airoha_pon_tc_fold(pon);

	hlend = tc_hec_total(tc, AIROHA_PON_TC_HLEND_HEC_1);
	alloc = tc_hec_total(tc, AIROHA_PON_TC_ALLOC_HEC_1);
	hdr = tc_hec_total(tc, AIROHA_PON_TC_HDR_HEC_1);

	xgtc->psbd_hec_errors = tc->total[AIROHA_PON_TC_SFC_HEC] +
				tc->total[AIROHA_PON_TC_PON_ID_HEC];
	xgtc->xgtc_hec_errors = hlend + alloc;
	xgtc->xgem_hec_errors = hdr;
	xgtc->unknown_profiles = tc->total[AIROHA_PON_TC_INVALID_PROF];
	xgtc->tx_xgem_frames = tc->total[AIROHA_PON_TC_TX_XGEM];
	xgtc->tx_xgem_fragments = tc->total[AIROHA_PON_TC_TX_NLF_XGEM];
	xgtc->xgem_hec_lost_words = tc->total[AIROHA_PON_TC_LOST_WORDS];
	xgtc->xgem_key_errors = tc->total[AIROHA_PON_TC_KEY_ERR];
	xgtc->tx_xgem_bytes = tc->total[AIROHA_PON_TC_TX_BYTES];
	xgtc->rx_xgem_bytes = tc->total[AIROHA_PON_TC_RX_BYTES];

	ds->ploam_mic_errors = tc->total[AIROHA_PON_TC_PLOAM_MIC];
	ds->omci_mic_errors = tc->total[AIROHA_PON_TC_OMCI_MIC];
	ds->rx_ploam = tc->total[AIROHA_PON_TC_RX_PLOAMD];
	ds->rx_burst_profile = tc->rx_msg[PON_PLOAM_DOWN_BURST_PROFILE];
	ds->rx_ranging_time = tc->rx_msg[PON_PLOAM_DOWN_RANGING_TIME];
	ds->rx_deactivate_onu_id = tc->rx_msg[PON_PLOAM_DOWN_DEACTIVATE];
	ds->rx_disable_serial_number = tc->rx_msg[PON_PLOAM_DOWN_DISABLE_SN];
	ds->rx_request_registration = tc->rx_msg[PON_PLOAM_DOWN_REQUEST_REG];
	ds->rx_assign_alloc_id = tc->rx_msg[PON_PLOAM_DOWN_ASSIGN_ALLOC_ID];
	ds->rx_key_control = tc->rx_msg[PON_PLOAM_DOWN_KEY_CONTROL];
	ds->rx_sleep_allow = tc->rx_msg[PON_PLOAM_DOWN_SLEEP_ALLOW];
	ds->rx_assign_onu_id = tc->rx_msg[PON_PLOAM_DOWN_ASSIGN_ONU_ID];

	us->tx_ploam = tc->total[AIROHA_PON_TC_TX_PLOAMU];
	us->tx_serial_number_onu = tc->tx_msg[PON_PLOAM_UP_SERIAL_NUMBER];
	us->tx_registration = tc->tx_msg[PON_PLOAM_UP_REGISTRATION];
	us->tx_key_report = tc->tx_msg[PON_PLOAM_UP_KEY_REPORT];
	us->tx_acknowledge = tc->total[AIROHA_PON_TC_TX_ACK_PLOAMU];
}

/**
 * airoha_pon_tx_late_resync_set() - resynchronize on a late transmit start
 * @pon: the PON MAC
 * @enable: let the hardware resynchronize itself when a burst starts late
 */
void airoha_pon_tx_late_resync_set(struct airoha_pon *pon, bool enable)
{
	airoha_pon_rmw(pon, PON_REG_DBG_RESYNC, PON_RESYNC_TX_LATE_START_EN,
		       enable ? PON_RESYNC_TX_LATE_START_EN : 0);
}

/**
 * airoha_pon_resync() - start a transmit resynchronization
 * @pon: the PON MAC
 *
 * Starts the resync and waits for transmit sync ready.
 *
 * Context: Any context. Busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT when transmit sync does not become ready.
 */
int airoha_pon_resync(struct airoha_pon *pon)
{
	u32 start = PON_RESYNC_EN | PON_RESYNC_START;
	u32 val;
	int ret;

	airoha_pon_rmw(pon, PON_REG_DBG_RESYNC, start, start);

	ret = readl_poll_timeout_atomic(pon->base + PON_REG_DBG_RESYNC, val,
					val & PON_RESYNC_TX_SYNC_RDY,
					AIROHA_PON_POLL_US,
					AIROHA_PON_POLL_TIMEOUT_US);
	if (ret)
		dev_warn_ratelimited(pon->dev,
				     "transmit resync did not complete\n");

	return ret;
}

/**
 * airoha_pon_tx_sync_ready() - poll for transmit sync ready
 * @pon: the PON MAC
 *
 * Context: Any context. Busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: true when transmit sync is ready within the poll window.
 */
bool airoha_pon_tx_sync_ready(struct airoha_pon *pon)
{
	u32 val;

	return !readl_poll_timeout_atomic(pon->base + PON_REG_DBG_RESYNC, val,
					  val & PON_RESYNC_TX_SYNC_RDY,
					  AIROHA_PON_POLL_US,
					  AIROHA_PON_POLL_TIMEOUT_US);
}

/**
 * airoha_pon_us_profile_set() - validate one upstream burst profile
 * @pon: the PON MAC
 * @index: the profile index, 0 to 3
 * @psbu_len: the PSBu length for the profile
 * @version: the profile version
 *
 * Marks the profile valid and records its version and the length of its
 * upstream physical synchronization block. See ITU-T G.9807.1 clause
 * C.10.1.2.1 and Table C.11.4.
 *
 * Return: 0, or -EINVAL for an index above 3.
 */
int airoha_pon_us_profile_set(struct airoha_pon *pon, u8 index, u32 psbu_len,
			      u8 version)
{
	u32 off;

	if (index >= PON_US_PROFILES)
		return -EINVAL;

	airoha_pon_rmw(pon, PON_REG_US_PROF_VLD,
		       PON_US_PROF_VALID(index) |
		       PON_US_PROF_VERSION(index, 0xf),
		       PON_US_PROF_VALID(index) |
		       PON_US_PROF_VERSION(index, version));

	off = index >= 2 ? PON_REG_US_PSBU_LEN_2_3 : PON_REG_US_PSBU_LEN_0_1;
	airoha_pon_rmw(pon, off, PON_US_PSBU_LEN_MASK(index),
		       PON_US_PSBU_LEN(index, psbu_len));

	return 0;
}

/**
 * airoha_pon_us_profiles_invalidate() - clear all upstream burst profiles
 * @pon: the PON MAC
 *
 * Clears the four valid bits; the versions and the lengths stay.
 */
void airoha_pon_us_profiles_invalidate(struct airoha_pon *pon)
{
	airoha_pon_rmw(pon, PON_REG_US_PROF_VLD, PON_US_PROF_VLD_ALL, 0);
}

/**
 * airoha_pon_us_profiles_get() - read the upstream burst profile register
 * @pon: the PON MAC
 *
 * Return: the raw register value.
 */
u32 airoha_pon_us_profiles_get(struct airoha_pon *pon)
{
	return readl(pon->base + PON_REG_US_PROF_VLD);
}

/**
 * airoha_pon_us_profiles_set() - write the upstream burst profile register
 * @pon: the PON MAC
 * @val: the raw register value to restore
 */
void airoha_pon_us_profiles_set(struct airoha_pon *pon, u32 val)
{
	writel(val, pon->base + PON_REG_US_PROF_VLD);
}

/**
 * airoha_pon_response_time_set() - set the ONU upstream response time
 * @pon: the PON MAC
 * @tresp: the T_resp value in the MAC's time units
 *
 * Read/modify/write of the T_resp field; the rest of RSP_TIME is left as the
 * hardware brought it up. See ITU-T G.9807.1 clause C.13.1.1.
 */
void airoha_pon_response_time_set(struct airoha_pon *pon, u16 tresp)
{
	airoha_pon_rmw(pon, PON_REG_RSP_TIME, PON_RSP_TIME_TRESP,
		       FIELD_PREP(PON_RSP_TIME_TRESP, tresp));
}

/**
 * airoha_pon_response_time_get() - read the ONU upstream response time
 * @pon: the PON MAC
 *
 * Return: the T_resp field.
 */
u32 airoha_pon_response_time_get(struct airoha_pon *pon)
{
	return FIELD_GET(PON_RSP_TIME_TRESP,
			 readl(pon->base + PON_REG_RSP_TIME));
}

/**
 * airoha_pon_eqd_set() - set the equalization delay
 * @pon: the PON MAC
 * @eqd: the equalization delay; the whole register holds the value
 *
 * See ITU-T G.9807.1 clause C.13.1.5 and Table C.11.7.
 */
void airoha_pon_eqd_set(struct airoha_pon *pon, u32 eqd)
{
	writel(eqd, pon->base + PON_REG_EQD);
}

/**
 * airoha_pon_eqd_get() - read the equalization delay
 * @pon: the PON MAC
 *
 * Return: the current equalization delay register value.
 */
u32 airoha_pon_eqd_get(struct airoha_pon *pon)
{
	return readl(pon->base + PON_REG_EQD);
}

/**
 * airoha_pon_idle_gem_threshold_set() - set the idle GEM generation threshold
 * @pon: the PON MAC
 * @thld: the threshold value
 *
 * Read/modify/write of the idle_gem_thld field; the idle GEM size and the
 * header/data control bit are left as they are.
 */
void airoha_pon_idle_gem_threshold_set(struct airoha_pon *pon, u16 thld)
{
	airoha_pon_rmw(pon, PON_REG_IDLE_GEM_CTRL, PON_IDLE_GEM_THLD,
		       FIELD_PREP(PON_IDLE_GEM_THLD, thld));
}

/**
 * airoha_pon_ploam_mic_drop_set() - drop downstream PLOAM with a bad MIC
 * @pon: the PON MAC
 * @enable: drop when true, deliver when false
 *
 * See ITU-T G.9807.1 clause C.11.2.5.
 */
void airoha_pon_ploam_mic_drop_set(struct airoha_pon *pon, bool enable)
{
	airoha_pon_rmw(pon, PON_REG_EPDROP_EN, PON_EPDROP_EN_DROP,
		       enable ? PON_EPDROP_EN_DROP : 0);
}

/**
 * airoha_pon_dying_gasp_set() - configure the dying gasp transmitter
 * @pon: the PON MAC
 * @hw: hardware-triggered when true; false sends the messages now
 * @num: the number of dying gasp messages to send
 *
 * See ITU-T G.9807.1 clause C.8.1.2.1.2 for the dying gasp indication.
 */
void airoha_pon_dying_gasp_set(struct airoha_pon *pon, bool hw, u32 num)
{
	airoha_pon_rmw(pon, PON_REG_US_DYING_GASP, PON_DG_NUM | PON_DG_HW_EN,
		       FIELD_PREP(PON_DG_NUM, num) | (hw ? PON_DG_HW_EN : 0));

	if (!hw)
		airoha_pon_rmw(pon, PON_REG_US_DYING_GASP, PON_DG_SW_TRIG,
			       PON_DG_SW_TRIG);
}

/**
 * airoha_pon_ds_fec_mode_set() - set the downstream FEC handling mode
 * @pon: the PON MAC
 * @mode: follow the OLT, or force the decoder off or on
 *
 * See ITU-T G.9807.1 clause C.10.1.3.1.2.
 *
 * Return: 0, or -EINVAL for an unknown mode.
 */
int airoha_pon_ds_fec_mode_set(struct airoha_pon *pon, enum phy_pon_fec mode)
{
	u32 field;

	switch (mode) {
	case PHY_PON_FEC_AUTO:
		field = PON_CAP1_DS_FEC_AS_SPEC;
		break;
	case PHY_PON_FEC_OFF:
		field = PON_CAP1_DS_FEC_FORCE_OFF;
		break;
	case PHY_PON_FEC_ON:
		field = PON_CAP1_DS_FEC_FORCE_ON;
		break;
	default:
		return -EINVAL;
	}

	airoha_pon_rmw(pon, PON_REG_CAP1, PON_CAP1_DS_FEC_MODE,
		       FIELD_PREP(PON_CAP1_DS_FEC_MODE, field));

	return 0;
}

/**
 * airoha_pon_omci_mic_hw_set() - select hardware or software OMCI MIC
 * @pon: the PON MAC
 * @downstream: the downstream direction when true, upstream when false
 * @hw: hardware calculation when true
 *
 * See ITU-T G.9807.1 clause C.15.7.2.
 */
void airoha_pon_omci_mic_hw_set(struct airoha_pon *pon, bool downstream,
				bool hw)
{
	u32 bit = downstream ? PON_CAP_DS_OMCI_MIC_HW : PON_CAP_US_OMCI_MIC_HW;

	airoha_pon_rmw(pon, PON_REG_CAP, bit, hw ? bit : 0);
}

/**
 * airoha_pon_ploam_filter_set() - filter repeated downstream PLOAM messages
 * @pon: the PON MAC
 * @msg: filter repeated non-profile messages when true
 * @prof: filter repeated profile messages when true
 */
void airoha_pon_ploam_filter_set(struct airoha_pon *pon, bool msg, bool prof)
{
	airoha_pon_rmw(pon, PON_REG_CAP,
		       PON_CAP_PLOAM_MSG_FLT | PON_CAP_PLOAM_PROF_FLT,
		       (msg ? PON_CAP_PLOAM_MSG_FLT : 0) |
		       (prof ? PON_CAP_PLOAM_PROF_FLT : 0));
}

/**
 * airoha_pon_o52_idle_only_set() - restrict the O5.2 upstream to idle frames
 * @pon: the PON MAC
 * @enable: restrict when true
 */
void airoha_pon_o52_idle_only_set(struct airoha_pon *pon, bool enable)
{
	airoha_pon_rmw(pon, PON_REG_CAP, PON_CAP_O52_IDLE_ONLY,
		       enable ? PON_CAP_O52_IDLE_ONLY : 0);
}
