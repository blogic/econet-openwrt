// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 John Crispin <john@phrozen.org> */

#include <kunit/static_stub.h>
#include <kunit/test.h>

#define T_FEC_FIRST		1000000
#define T_FEC_SECOND		300000
#define T_FEC_MORE		500000

/**
 * struct t_phy - a PHY on a register file in memory
 * @phy: the Airoha PON PHY
 * @regs: the digital block, one word per register
 * @retrains: the RST_N asserts, one per retrain or reset of the digital block
 */
struct t_phy {
	struct airoha_pon_phy phy;
	u32 regs[AIROHA_PON_PHY_DBG_LAST / sizeof(u32)];
	unsigned int retrains;
};

/**
 * t_phy_of() - the test PHY around a PHY
 * @phy: the Airoha PON PHY of the test
 *
 * Return: the test PHY.
 */
static struct t_phy *t_phy_of(struct airoha_pon_phy *phy)
{
	return container_of(phy, struct t_phy, phy);
}

/**
 * t_phy_reg() - a register of the digital block in memory
 * @phy: the Airoha PON PHY of the test
 * @off: the offset within the RG1 window
 *
 * Return: the register.
 */
static u32 *t_phy_reg(struct airoha_pon_phy *phy, u32 off)
{
	return &t_phy_of(phy)->regs[off / sizeof(u32)];
}

/**
 * t_fec_expected() - the FEC counters that follow from one count
 * @count: the total codewords
 *
 * Each counter gets its own share of @count, so that a mix-up of two
 * counters shows.
 *
 * Return: the five counters.
 */
static struct pon_fec_stats t_fec_expected(u32 count)
{
	return (struct pon_fec_stats){
		.corrected_bytes = count / 2,
		.corrected_codewords = count / 10,
		.uncorrectable_codewords = count / 100,
		.total_codewords = count,
		.seconds = count / 100000,
	};
}

/**
 * t_fec_live_set() - set the live FEC counters of the hardware
 * @phy: the Airoha PON PHY of the test
 * @count: the total codewords, see t_fec_expected()
 */
static void t_fec_live_set(struct airoha_pon_phy *phy, u32 count)
{
	struct pon_fec_stats live = t_fec_expected(count);

	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_BYTES) =
		live.corrected_bytes;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_CW) =
		live.corrected_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_UNCORRECTED_CW) =
		live.uncorrectable_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_TOTAL_CW) = live.total_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_ERR_SECONDS) = live.seconds;
}

/**
 * t_fec_live_add() - let the hardware count on
 * @phy: the Airoha PON PHY of the test
 * @count: the total codewords to add, see t_fec_expected()
 */
static void t_fec_live_add(struct airoha_pon_phy *phy, u32 count)
{
	struct pon_fec_stats more = t_fec_expected(count);

	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_BYTES) +=
		more.corrected_bytes;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_CW) +=
		more.corrected_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_UNCORRECTED_CW) +=
		more.uncorrectable_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_TOTAL_CW) +=
		more.total_codewords;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_ERR_SECONDS) += more.seconds;
}

/**
 * t_fec_decode_cnt_clear() - clear the counters as fec_decode_cnt_clr does
 * @phy: the Airoha PON PHY of the test
 *
 * FEC_ERR_SECONDS has no clear and keeps its value.
 */
static void t_fec_decode_cnt_clear(struct airoha_pon_phy *phy)
{
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_BYTES) = 0;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_CORRECTED_CW) = 0;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_UNCORRECTED_CW) = 0;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_FEC_TOTAL_CW) = 0;
}

/**
 * t_phy_read() - the stub of airoha_pon_phy_read()
 * @phy: the Airoha PON PHY of the test
 * @win: the register window, RG1
 * @off: the offset within @win
 *
 * Return: the register value in memory.
 */
static u32 t_phy_read(struct airoha_pon_phy *phy,
		      enum airoha_pon_phy_win win, u32 off)
{
	return *t_phy_reg(phy, off);
}

/**
 * t_phy_rmw() - the stub of airoha_pon_phy_rmw()
 * @phy: the Airoha PON PHY of the test
 * @win: the register window, RG1
 * @off: the offset within @win
 * @mask: the bits to change
 * @val: the new value of the bits in @mask
 *
 * Setting fec_decode_cnt_clr of PHY_PM_CNT_CLR clears the FEC counters
 * other than FEC_ERR_SECONDS, as on the board.
 */
static void t_phy_rmw(struct airoha_pon_phy *phy,
		      enum airoha_pon_phy_win win, u32 off, u32 mask, u32 val)
{
	u32 *reg = t_phy_reg(phy, off);

	*reg = (*reg & ~mask) | (val & mask);

	if (off == AIROHA_PON_PHY_REG_PM_CNT_CLR &&
	    (*reg & AIROHA_PON_PHY_FEC_DECODE_CNT_CLR))
		t_fec_decode_cnt_clear(phy);
}

/**
 * t_phy_write() - the stub of airoha_pon_phy_write()
 * @phy: the Airoha PON PHY of the test
 * @win: the register window, RG1
 * @off: the offset within @win
 * @val: the value to write
 *
 * An RST_N assert clears every FEC counter, as a retrain does on the
 * board. It counts in @retrains.
 */
static void t_phy_write(struct airoha_pon_phy *phy,
			enum airoha_pon_phy_win win, u32 off, u32 val)
{
	*t_phy_reg(phy, off) = val;

	if (off == AIROHA_PON_PHY_REG_RST_N &&
	    val == AIROHA_PON_PHY_RST_N_ASSERT) {
		t_fec_live_set(phy, 0);
		t_phy_of(phy)->retrains++;
	}
}

static int t_phy_pma_rogue_arm(struct airoha_pon_phy *phy, bool on)
{
	return 0;
}

/**
 * t_light_set() - let the optical module see light or none
 * @phy: the Airoha PON PHY of the test
 * @light: the module sees light
 */
static void t_light_set(struct airoha_pon_phy *phy, bool light)
{
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_SFP_STA) =
		light ? 0 : AIROHA_PON_PHY_SFP_RX_LOS;
}

/**
 * t_phy_init() - give each test case a PHY on a register file in memory
 * @test: the test case
 *
 * Return: 0, or -ENOMEM.
 */
static int t_phy_init(struct kunit *test)
{
	struct t_phy *tphy;

	tphy = kunit_kzalloc(test, sizeof(*tphy), GFP_KERNEL);
	if (!tphy)
		return -ENOMEM;

	spin_lock_init(&tphy->phy.lock);
	mutex_init(&tphy->phy.ops_lock);
	INIT_DELAYED_WORK(&tphy->phy.poll, airoha_pon_phy_poll);
	kunit_activate_static_stub(test, airoha_pon_phy_read, t_phy_read);
	kunit_activate_static_stub(test, airoha_pon_phy_rmw, t_phy_rmw);
	kunit_activate_static_stub(test, airoha_pon_phy_write, t_phy_write);
	kunit_activate_static_stub(test, airoha_pon_phy_pma_rogue_arm,
				   t_phy_pma_rogue_arm);
	test->priv = &tphy->phy;

	return 0;
}

/**
 * t_fec_expect() - check the FEC counters the driver reports
 * @test: the test case
 * @count: the total codewords the driver must report, see t_fec_expected()
 */
static void t_fec_expect(struct kunit *test, u32 count)
{
	struct pon_fec_stats want = t_fec_expected(count);
	struct pon_fec_stats got;

	airoha_pon_phy_fec_read(test->priv, &got);

	KUNIT_EXPECT_EQ(test, got.corrected_bytes, want.corrected_bytes);
	KUNIT_EXPECT_EQ(test, got.corrected_codewords,
			want.corrected_codewords);
	KUNIT_EXPECT_EQ(test, got.uncorrectable_codewords,
			want.uncorrectable_codewords);
	KUNIT_EXPECT_EQ(test, got.total_codewords, want.total_codewords);
	KUNIT_EXPECT_EQ(test, got.seconds, want.seconds);
}

/**
 * airoha_pon_phy_fec_fold_twice_test() - fold twice with nothing counted
 * @test: the test case
 *
 * A second fold with nothing counted since the first must add nothing,
 * also for FEC_ERR_SECONDS, which the clear does not reach.
 */
static void airoha_pon_phy_fec_fold_twice_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	t_fec_live_set(phy, T_FEC_FIRST);
	airoha_pon_phy_fec_fold(phy);
	airoha_pon_phy_fec_fold(phy);

	t_fec_expect(test, T_FEC_FIRST);
}

/**
 * airoha_pon_phy_fec_fold_count_on_test() - count on after a fold
 * @test: the test case
 *
 * The counters count on after a fold. The folds and the read must report
 * what the hardware counted, once.
 */
static void airoha_pon_phy_fec_fold_count_on_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	t_fec_live_set(phy, T_FEC_FIRST);
	airoha_pon_phy_fec_fold(phy);
	t_fec_live_add(phy, T_FEC_MORE);

	t_fec_expect(test, T_FEC_FIRST + T_FEC_MORE);

	airoha_pon_phy_fec_fold(phy);

	t_fec_expect(test, T_FEC_FIRST + T_FEC_MORE);
}

/**
 * airoha_pon_phy_fec_hw_clear_test() - the hardware clears between folds
 * @test: the test case
 *
 * The hardware clears every counter after a fold, without the driver. The
 * counts before the clear and after it must both be kept, in the folds
 * and in the read.
 */
static void airoha_pon_phy_fec_hw_clear_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	t_fec_live_set(phy, T_FEC_FIRST);
	airoha_pon_phy_fec_fold(phy);
	t_fec_live_set(phy, T_FEC_SECOND);

	t_fec_expect(test, T_FEC_FIRST + T_FEC_SECOND);

	airoha_pon_phy_fec_fold(phy);

	t_fec_expect(test, T_FEC_FIRST + T_FEC_SECOND);
}

/**
 * airoha_pon_phy_fec_retrain_test() - count past the old base after RST_N
 * @test: the test case
 *
 * The RST_N pulse of a retrain clears every counter, FEC_ERR_SECONDS too.
 * The counts after it rise above the counts of the fold and must all be
 * kept.
 */
static void airoha_pon_phy_fec_retrain_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	t_fec_live_set(phy, T_FEC_FIRST);
	airoha_pon_phy_retrain(phy);
	t_fec_live_set(phy, T_FEC_FIRST + T_FEC_MORE);

	t_fec_expect(test, 2 * T_FEC_FIRST + T_FEC_MORE);
}

/**
 * airoha_pon_phy_los_rdy_light_test() - loss and return latched together
 * @test: the test case
 *
 * A ready link whose light dropped and came back before the poll ran: the
 * poll gets the loss of signal and the returning light in one status. The
 * light is back, so the receiver is retrained once and the next poll comes
 * AIROHA_PON_PHY_POLL_RETRAINED_MS later.
 */
static void airoha_pon_phy_los_rdy_light_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	phy->link = AIROHA_PON_PHY_LINK_READY;
	phy->poll_ms = AIROHA_PON_PHY_POLL_READY_MS;
	t_light_set(phy, true);

	airoha_pon_phy_irq_event(phy, AIROHA_PON_PHY_INT_RX_LOS |
				      AIROHA_PON_PHY_INT_RX_RDY);

	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 1);
	KUNIT_EXPECT_EQ(test, phy->poll_ms, AIROHA_PON_PHY_POLL_RETRAINED_MS);
}

/**
 * airoha_pon_phy_los_rdy_dark_test() - return latched with no light
 * @test: the test case
 *
 * A link already lost gets returning light and a loss of signal in one
 * status; the module sees no light now. Nothing is retrained in the dark.
 */
static void airoha_pon_phy_los_rdy_dark_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	phy->link = AIROHA_PON_PHY_LINK_LOS;
	phy->poll_ms = AIROHA_PON_PHY_POLL_READY_MS;
	t_light_set(phy, false);

	airoha_pon_phy_irq_event(phy, AIROHA_PON_PHY_INT_RX_RDY |
				      AIROHA_PON_PHY_INT_RX_LOS);

	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 0);
	KUNIT_EXPECT_EQ(test, phy->poll_ms, AIROHA_PON_PHY_POLL_READY_MS);
}

/**
 * airoha_pon_phy_state_uninitialized_test() - no sync before the bring-up
 * @test: the test case
 *
 * The two registers read light and sync. The PCS state follows them once
 * the bring-up succeeded. Before it, the state reads no light and no sync.
 */
static void airoha_pon_phy_state_uninitialized_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;
	struct pon_pcs_state state;

	t_light_set(phy, true);
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_RX_SYNC_ST) =
		AIROHA_PON_PHY_RX_IN_SYNC;

	phy->initialized = true;
	airoha_pon_phy_pcs_get_state(&phy->pon_pcs, &state);
	KUNIT_EXPECT_TRUE(test, state.signal);
	KUNIT_EXPECT_TRUE(test, state.sync);

	phy->initialized = false;
	airoha_pon_phy_pcs_get_state(&phy->pon_pcs, &state);
	KUNIT_EXPECT_FALSE(test, state.signal);
	KUNIT_EXPECT_FALSE(test, state.sync);
}

/**
 * t_profile() - a burst profile for the profile cases
 * @index: the profile index
 * @delimiter_len: the delimiter length
 * @preamble_len: the preamble length
 *
 * Return: the profile, with upstream FEC on, three preamble repeats and two
 * distinct patterns.
 */
static struct phy_pon_burst_profile t_profile(u8 index, u8 delimiter_len,
					      u8 preamble_len)
{
	return (struct phy_pon_burst_profile){
		.index = index,
		.fec = 1,
		.delimiter_len = delimiter_len,
		.delimiter = { 0xb5, 0x98, 0x3f, 0x6a, 0x01, 0x02, 0x03, 0x04 },
		.preamble_len = preamble_len,
		.preamble_repeat = 3,
		.preamble = { 0xaa, 0xbb, 0xcc, 0xdd, 0x11, 0x22, 0x33, 0x44 },
	};
}

/**
 * airoha_pon_phy_burst_profile_test() - one profile in the registers
 * @test: the test case
 *
 * The patterns go in as two big-endian words each, the lengths and the
 * repeat count share one word, the FEC bit of the profile is bit 8 times
 * the index. An index past the four profiles is refused.
 */
static void airoha_pon_phy_burst_profile_test(struct kunit *test)
{
	struct phy_pon_burst_profile profile = t_profile(2, 8, 4);
	struct airoha_pon_phy *phy = test->priv;
	u32 psbu;

	KUNIT_EXPECT_EQ(test,
			airoha_pon_phy_burst_profile_apply(phy, &profile), 0);

	KUNIT_EXPECT_EQ(test,
			*t_phy_reg(phy, AIROHA_PON_PHY_REG_PREAMBLE_HI(2)),
			0xaabbccdd);
	KUNIT_EXPECT_EQ(test,
			*t_phy_reg(phy, AIROHA_PON_PHY_REG_PREAMBLE_LO(2)),
			0x11223344);
	KUNIT_EXPECT_EQ(test,
			*t_phy_reg(phy, AIROHA_PON_PHY_REG_DELIMITER_HI(2)),
			0xb5983f6a);
	KUNIT_EXPECT_EQ(test,
			*t_phy_reg(phy, AIROHA_PON_PHY_REG_DELIMITER_LO(2)),
			0x01020304);
	KUNIT_EXPECT_EQ(test, *t_phy_reg(phy, AIROHA_PON_PHY_REG_TX_FEC_EN),
			AIROHA_PON_PHY_TX_FEC_EN(2));

	psbu = FIELD_PREP(AIROHA_PON_PHY_PSBU_DELIMITER_LEN, 8) |
	       FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_LEN, 4) |
	       FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_REPEAT, 3);
	KUNIT_EXPECT_EQ(test, *t_phy_reg(phy, AIROHA_PON_PHY_REG_PSBU_INFO(2)),
			psbu);

	profile.index = AIROHA_PON_PHY_BURST_PROFILES;
	KUNIT_EXPECT_EQ(test,
			airoha_pon_phy_burst_profile_apply(phy, &profile),
			-EINVAL);
}

/**
 * airoha_pon_phy_burst_profile_range_test() - lengths the PSBu cannot hold
 * @test: the test case
 *
 * A delimiter above 8 bytes and a preamble of 0 or above 8 bytes are
 * refused and leave the profile registers untouched; the bounds themselves
 * are taken.
 */
static void airoha_pon_phy_burst_profile_range_test(struct kunit *test)
{
	struct phy_pon_burst_profile long_pre = t_profile(1, 4, 9);
	struct phy_pon_burst_profile over = t_profile(1, 9, 4);
	struct phy_pon_burst_profile none = t_profile(1, 0, 0);
	struct phy_pon_burst_profile edge = t_profile(1, 0, 8);
	struct airoha_pon_phy *phy = test->priv;

	KUNIT_EXPECT_EQ(test, airoha_pon_phy_burst_profile_apply(phy, &over),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, airoha_pon_phy_burst_profile_apply(phy, &none),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			airoha_pon_phy_burst_profile_apply(phy, &long_pre),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			*t_phy_reg(phy, AIROHA_PON_PHY_REG_PREAMBLE_HI(1)), 0);
	KUNIT_EXPECT_EQ(test, *t_phy_reg(phy, AIROHA_PON_PHY_REG_PSBU_INFO(1)),
			0);

	KUNIT_EXPECT_EQ(test, airoha_pon_phy_burst_profile_apply(phy, &edge),
			0);
	KUNIT_EXPECT_EQ(test, *t_phy_reg(phy, AIROHA_PON_PHY_REG_PSBU_INFO(1)),
			FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_LEN, 8) |
			FIELD_PREP(AIROHA_PON_PHY_PSBU_PREAMBLE_REPEAT, 3));
}

/**
 * t_rx_enabled() - whether the downstream receiver is enabled
 * @phy: the Airoha PON PHY of the test
 *
 * Return: the receive enable bit of RX_SYNC_CTRL.
 */
static bool t_rx_enabled(struct airoha_pon_phy *phy)
{
	return *t_phy_reg(phy, AIROHA_PON_PHY_REG_RX_SYNC_CTRL) &
	       AIROHA_PON_PHY_RX_ENABLE;
}

/**
 * airoha_pon_phy_timer_retrain_once_test() - never retrain twice in a row
 * @test: the test case
 *
 * Light without sync at a search poll retrains once and keeps searching. A
 * poll set AIROHA_PON_PHY_POLL_RETRAINED_MS ahead, the one after a retrain,
 * does not retrain again.
 */
static void airoha_pon_phy_timer_retrain_once_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	phy->link = AIROHA_PON_PHY_LINK_UNKNOWN;
	phy->poll_ms = AIROHA_PON_PHY_POLL_SEARCH_MS;
	t_light_set(phy, true);

	airoha_pon_phy_timer_event(phy);
	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 1);
	KUNIT_EXPECT_EQ(test, phy->poll_ms, AIROHA_PON_PHY_POLL_SEARCH_MS);

	phy->poll_ms = AIROHA_PON_PHY_POLL_RETRAINED_MS;
	airoha_pon_phy_timer_event(phy);
	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 1);
}

/**
 * airoha_pon_phy_los_parks_receiver_test() - park the receiver in the dark
 * @test: the test case
 *
 * A loss of signal on a ready link with no light parks the receiver and
 * marks the link lost, without a retrain.
 */
static void airoha_pon_phy_los_parks_receiver_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	phy->link = AIROHA_PON_PHY_LINK_READY;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_RX_SYNC_CTRL) =
		AIROHA_PON_PHY_RX_ENABLE;
	t_light_set(phy, false);

	airoha_pon_phy_irq_event(phy, AIROHA_PON_PHY_INT_RX_LOS);

	KUNIT_EXPECT_EQ(test, phy->link, AIROHA_PON_PHY_LINK_LOS);
	KUNIT_EXPECT_FALSE(test, t_rx_enabled(phy));
	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 0);
}

/**
 * airoha_pon_phy_lof_keeps_receiver_test() - the light stays, so does the
 *					      receiver
 * @test: the test case
 *
 * A loss of frame on a ready link with light and no sync makes the link
 * unknown and leaves the receiver enabled, without a retrain: the receiver
 * finds the framing again on its own.
 */
static void airoha_pon_phy_lof_keeps_receiver_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	phy->link = AIROHA_PON_PHY_LINK_READY;
	*t_phy_reg(phy, AIROHA_PON_PHY_REG_RX_SYNC_CTRL) =
		AIROHA_PON_PHY_RX_ENABLE;
	t_light_set(phy, true);

	airoha_pon_phy_irq_event(phy, AIROHA_PON_PHY_INT_RX_LOF);

	KUNIT_EXPECT_EQ(test, phy->link, AIROHA_PON_PHY_LINK_UNKNOWN);
	KUNIT_EXPECT_TRUE(test, t_rx_enabled(phy));
	KUNIT_EXPECT_EQ(test, t_phy_of(phy)->retrains, 0);
}

/**
 * airoha_pon_phy_ds_fec_test() - the DBG_CTRL bits of each FEC mode
 * @test: the test case
 *
 * On sets force off alone, off clears the four bits, following the OLT
 * sets force off, XG OC enable and the OC reference. An unknown mode is
 * refused and keeps the mode recorded before.
 */
static void airoha_pon_phy_ds_fec_test(struct kunit *test)
{
	u32 *dbg = t_phy_reg(test->priv, AIROHA_PON_PHY_REG_DBG_CTRL);
	struct airoha_pon_phy *phy = test->priv;

	*dbg = AIROHA_PON_PHY_DBG_RX_FEC_FORCE_EN;

	KUNIT_EXPECT_EQ(test, airoha_pon_phy_ds_fec_apply(phy, PHY_PON_FEC_ON),
			0);
	KUNIT_EXPECT_EQ(test, *dbg, AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF);

	KUNIT_EXPECT_EQ(test,
			airoha_pon_phy_ds_fec_apply(phy, PHY_PON_FEC_OFF), 0);
	KUNIT_EXPECT_EQ(test, *dbg, 0);

	KUNIT_EXPECT_EQ(test,
			airoha_pon_phy_ds_fec_apply(phy, PHY_PON_FEC_AUTO), 0);
	KUNIT_EXPECT_EQ(test, *dbg,
			AIROHA_PON_PHY_DBG_XG_OC_EN |
			AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF |
			AIROHA_PON_PHY_DBG_RX_FEC_OC_REF_EN);

	KUNIT_EXPECT_EQ(test, airoha_pon_phy_ds_fec_apply(phy, -1), -EINVAL);
	KUNIT_EXPECT_EQ(test, phy->ds_fec, PHY_PON_FEC_AUTO);
}

/**
 * airoha_pon_phy_rogue_hold_test() - a rogue ONU report holds the laser off
 * @test: the test case
 *
 * Asking for the transmitter arms the detector. A report disarms it and
 * latches. Asking for the transmitter again, or restoring it after a
 * reset, neither arms the detector nor ends the latch; the request itself
 * is kept.
 */
static void airoha_pon_phy_rogue_hold_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	airoha_pon_phy_laser(phy, true);
	KUNIT_EXPECT_TRUE(test, phy->rogue_armed);

	airoha_pon_phy_rogue(phy);
	KUNIT_EXPECT_TRUE(test, phy->rogue);
	KUNIT_EXPECT_FALSE(test, phy->rogue_armed);

	airoha_pon_phy_laser(phy, true);
	airoha_pon_phy_laser_restore(phy);
	KUNIT_EXPECT_TRUE(test, phy->rogue);
	KUNIT_EXPECT_FALSE(test, phy->rogue_armed);
	KUNIT_EXPECT_TRUE(test, phy->laser_on);
}

/**
 * airoha_pon_phy_rogue_power_off_test() - the operator ends a rogue hold
 * @test: the test case
 *
 * A report holds the transmitter off. The power off that the MAC runs for
 * an enable 0 ends the hold and drops a report still pending. The next
 * request for the transmitter arms the detector again.
 */
static void airoha_pon_phy_rogue_power_off_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;
	struct phy *gphy;

	gphy = kunit_kzalloc(test, sizeof(*gphy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gphy);
	phy_set_drvdata(gphy, phy);

	airoha_pon_phy_laser(phy, true);
	airoha_pon_phy_rogue(phy);
	phy->rogue_pending = true;

	KUNIT_EXPECT_EQ(test, airoha_pon_phy_op_power_off(gphy), 0);
	KUNIT_EXPECT_FALSE(test, phy->rogue);
	KUNIT_EXPECT_FALSE(test, phy->rogue_pending);

	airoha_pon_phy_laser(phy, true);
	KUNIT_EXPECT_TRUE(test, phy->rogue_armed);
}

/**
 * airoha_pon_phy_laser_shutdown_test() - a shutdown holds the laser off
 * @test: the test case
 *
 * After the shutdown a request for the transmitter, or its restore after a
 * reset, does not arm the detector, which every switch on does; the request
 * itself is kept.
 */
static void airoha_pon_phy_laser_shutdown_test(struct kunit *test)
{
	struct airoha_pon_phy *phy = test->priv;

	airoha_pon_phy_laser(phy, true);
	KUNIT_EXPECT_TRUE(test, phy->rogue_armed);

	airoha_pon_phy_laser_shutdown(phy);
	phy->rogue_armed = false;

	airoha_pon_phy_laser(phy, true);
	airoha_pon_phy_laser_restore(phy);
	KUNIT_EXPECT_FALSE(test, phy->rogue_armed);
	KUNIT_EXPECT_TRUE(test, phy->laser_on);
}

static struct kunit_case airoha_pon_phy_test_cases[] = {
	KUNIT_CASE(airoha_pon_phy_fec_fold_twice_test),
	KUNIT_CASE(airoha_pon_phy_fec_fold_count_on_test),
	KUNIT_CASE(airoha_pon_phy_fec_hw_clear_test),
	KUNIT_CASE(airoha_pon_phy_fec_retrain_test),
	KUNIT_CASE(airoha_pon_phy_los_rdy_light_test),
	KUNIT_CASE(airoha_pon_phy_los_rdy_dark_test),
	KUNIT_CASE(airoha_pon_phy_state_uninitialized_test),
	KUNIT_CASE(airoha_pon_phy_burst_profile_test),
	KUNIT_CASE(airoha_pon_phy_burst_profile_range_test),
	KUNIT_CASE(airoha_pon_phy_timer_retrain_once_test),
	KUNIT_CASE(airoha_pon_phy_los_parks_receiver_test),
	KUNIT_CASE(airoha_pon_phy_lof_keeps_receiver_test),
	KUNIT_CASE(airoha_pon_phy_ds_fec_test),
	KUNIT_CASE(airoha_pon_phy_rogue_hold_test),
	KUNIT_CASE(airoha_pon_phy_rogue_power_off_test),
	KUNIT_CASE(airoha_pon_phy_laser_shutdown_test),
	{}
};

static struct kunit_suite airoha_pon_phy_test_suite = {
	.name = "airoha_pon_phy",
	.init = t_phy_init,
	.test_cases = airoha_pon_phy_test_cases,
};

kunit_test_suite(airoha_pon_phy_test_suite);
