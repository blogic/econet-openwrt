/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#ifndef PHY_AIROHA_PON_H
#define PHY_AIROHA_PON_H

#include <linux/bits.h>
#include <linux/ioport.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <net/pon.h>
#include <net/pon/phy.h>

/* How often the link is looked at. The PHY raises an interrupt on the
 * edges, but it is not the only way the link changes, so the state is
 * polled as well. An interrupt is handled as an event of its own and puts
 * the next poll one interval away.
 */
#define AIROHA_PON_PHY_POLL_READY_MS		1500
/* The search interval has to be long: the only thing to do while the
 * receiver hunts is retrain the serdes. A retrain asserts the PCS resets and
 * sleeps. The vendor backs off to the same 3500 ms for the same reason.
 */
#define AIROHA_PON_PHY_POLL_SEARCH_MS		3500
#define AIROHA_PON_PHY_POLL_RETRAINED_MS	50
#define AIROHA_PON_PHY_POLL_RETRAIN_MIN_MS	100

#define AIROHA_PON_PHY_RETRAIN_PRE_US		2000
#define AIROHA_PON_PHY_RETRAIN_POST_US		8000
#define AIROHA_PON_PHY_STEP_US			1000
#define AIROHA_PON_PHY_RST_PULSE_US		1

/* How long the serdes is left alone after the fiber is taken in with light
 * already on it, before anything reads the link back.
 */
#define AIROHA_PON_PHY_SETTLE_MS		350

/* The PON PHY digital registers, offsets within RG1. */
#define AIROHA_PON_PHY_REG_RX_SYNC_CTRL	0xa04
#define   AIROHA_PON_PHY_RX_ENABLE		BIT(16)
#define AIROHA_PON_PHY_REG_RST_N		0xa0c
#define   AIROHA_PON_PHY_RST_N_ASSERT		0x0
#define   AIROHA_PON_PHY_RST_N_RELEASE		0x3
#define AIROHA_PON_PHY_REG_INT_STA		0xa10
#define AIROHA_PON_PHY_REG_INT_EN		0xa14
#define   AIROHA_PON_PHY_INT_TX_FAULT		BIT(21)
#define   AIROHA_PON_PHY_INT_RX_RDY		BIT(9)
#define   AIROHA_PON_PHY_INT_RX_LOF		BIT(2)
#define   AIROHA_PON_PHY_INT_RX_SYNC_OK	BIT(1)
#define   AIROHA_PON_PHY_INT_RX_LOS		BIT(0)

/* The four upstream burst profiles of ITU-T G.9807.1 Table C.11.4. Each
 * carries an eight byte preamble and an eight byte delimiter as two
 * big-endian words each. The lengths and the repeat count share one word.
 * One FEC indication bit per profile sits in a register shared by all four.
 */
#define AIROHA_PON_PHY_BURST_PROFILES		4
#define AIROHA_PON_PHY_REG_PREAMBLE_HI(n)	(0xa18 + (n) * 8)
#define AIROHA_PON_PHY_REG_PREAMBLE_LO(n)	(0xa1c + (n) * 8)
#define AIROHA_PON_PHY_REG_DELIMITER_HI(n)	(0xa38 + (n) * 8)
#define AIROHA_PON_PHY_REG_DELIMITER_LO(n)	(0xa3c + (n) * 8)
#define AIROHA_PON_PHY_REG_TX_FEC_EN		0xa58
#define   AIROHA_PON_PHY_TX_FEC_EN(n)		BIT((n) * 8)
#define AIROHA_PON_PHY_REG_PSBU_INFO(n)	(0xa5c + (n) * 4)
#define   AIROHA_PON_PHY_PSBU_DELIMITER_LEN	GENMASK(3, 0)
#define   AIROHA_PON_PHY_PSBU_PREAMBLE_LEN	GENMASK(11, 8)
#define   AIROHA_PON_PHY_PSBU_PREAMBLE_REPEAT	GENMASK(23, 16)
#define AIROHA_PON_PHY_PREAMBLE_LEN_MIN	1

/* The downstream FEC decoding mode. The guide, chapter 27 DBG_CTRL, PDF
 * p2637-2638, describes the FEC bits as:
 *
 * bit 6 dbg_rx_fec_force_en: "rx fec setting function enable 0:
 * dbg_rx_fec_switch function normal mode 1: dbg_rx_fec_switch function
 * enable"
 * bit 5 dbg_rx_xg_oc_en: "rx fec setting function emable for xpon mode 0:
 * disable FEC for xgpon mode 1: enable FEC for xgpon mode"
 * bit 4 dbg_rx_fec_force_off: "rx fec setting function disable 0:
 * dbg_rx_fec_switch function disable 1: dbg_rx_fec_switch function normal
 * mode"
 * bit 1 dbg_rx_fec_oc_ref_en: "xgspon rx fec decode enable/disable refer
 * to oc or not 0: xgspon rx fec not refer to oc,and rx fec on 1: xgspon rx
 * fec  refer to oc"
 * bit 0 dbg_rx_fec_disable: "rx fec  disable force setting for debug when
 * fec is on 0: fec decode function not force disable 1: fec  decode
 * function force disable and abandon parity"
 *
 * The driver reads bit 4 clear as the receive FEC off and bit 4 set as the
 * receive FEC running; that reading is ours, not the guide's. The driver
 * reads bit 6 set as the debug override of the FEC switch in bits 3:2
 * turned on. The driver does not write bit 0.
 */
#define AIROHA_PON_PHY_REG_DBG_CTRL		0xa84
#define   AIROHA_PON_PHY_DBG_RX_FEC_FORCE_EN	BIT(6)
#define   AIROHA_PON_PHY_DBG_XG_OC_EN		BIT(5)
#define   AIROHA_PON_PHY_DBG_RX_FEC_FORCE_OFF	BIT(4)
#define   AIROHA_PON_PHY_DBG_RX_FEC_OC_REF_EN	BIT(1)

/* The downstream FEC decoder counters. */
#define AIROHA_PON_PHY_REG_FEC_UNCORRECTED_CW	0xb24
#define AIROHA_PON_PHY_REG_FEC_CORRECTED_CW	0xb28
#define AIROHA_PON_PHY_REG_FEC_TOTAL_CW	0xba4
#define AIROHA_PON_PHY_REG_FEC_CORRECTED_BYTES	0xba8
#define AIROHA_PON_PHY_REG_PM_CNT_CLR		0xbb0
#define   AIROHA_PON_PHY_FEC_DECODE_CNT_CLR	BIT(1)
#define AIROHA_PON_PHY_REG_FEC_ERR_SECONDS	0xbbc

/* The receive synchronization state, a two bit field: hunt, pre-sync,
 * sync, re-sync, the states of ITU-T G.9807.1 clause C.10.1.1.3. Bit 1 set
 * means sync or re-sync, the two states in which LODS is not declared.
 */
#define AIROHA_PON_PHY_REG_RX_SYNC_ST		0xb1c
#define   AIROHA_PON_PHY_RX_IN_SYNC		BIT(1)

/* The active level of each of the optical module's status lines, one bit
 * per line in the same order as the status register below. The value is a
 * property of the module the board carries.
 */
#define AIROHA_PON_PHY_REG_SFP_VLD_LEVEL	0xb48

/* The optical module's own status lines, as the PHY samples them. */
#define AIROHA_PON_PHY_REG_SFP_STA		0xb4c
#define   AIROHA_PON_PHY_SFP_RX_LOS		BIT(0)

/* The link sources, the only sources the driver acts on and the only ones
 * left unmasked.
 */
#define AIROHA_PON_PHY_INT_LINK_SET			\
	(AIROHA_PON_PHY_INT_RX_RDY |			\
	 AIROHA_PON_PHY_INT_RX_LOF |			\
	 AIROHA_PON_PHY_INT_RX_SYNC_OK |		\
	 AIROHA_PON_PHY_INT_RX_LOS)

/* The system control unit registers the PHY needs. The clock controller
 * syscon carries the WAN mode select and the PHY resets; the chip syscon
 * carries the pin mux.
 */
#define AIROHA_PON_PHY_SCU_WAN_CONF		0x070
#define   AIROHA_PON_PHY_SCU_WAN_MODE		GENMASK(7, 0)
#define   AIROHA_PON_PHY_SCU_WAN_MODE_RESET	0x11
#define AIROHA_PON_PHY_SCU_SSR			0x090
#define   AIROHA_PON_PHY_SCU_LED1_MODE		BIT(10)
#define AIROHA_PON_PHY_SCU_RST_CFG		0x830
#define   AIROHA_PON_PHY_SCU_TOP_RST		BIT(0)
#define AIROHA_PON_PHY_SCU_RST_ACC_CHK_BMAP	0x92c
#define   AIROHA_PON_PHY_SCU_PBUS_CTRL_DISABLE	BIT(2)

#define AIROHA_PON_PHY_CHIP_SCU_IOMUX_CTRL_3	0x21c
#define   AIROHA_PON_PHY_CHIP_SCU_GPIO_PON_MODE BIT(0)

/* The PMA fields these land in are two and four bits wide. */
#define AIROHA_PON_PHY_RX_GAIN_MAX	3
#define AIROHA_PON_PHY_RX_PEAKING_MAX	15
#define AIROHA_PON_PHY_SFP_VLD_LEVEL_MAX	GENMASK(3, 0)

struct device;
struct gpio_desc;
struct phylink_pcs;
struct regmap;

/**
 * enum airoha_pon_phy_win - the register windows the PHY maps
 * @AIROHA_PON_PHY_WIN_RG1: the PON PHY digital block at 0x1faf0000
 * @AIROHA_PON_PHY_WIN_NUMS: the number of windows
 *
 * The serdes windows, PON_ANA 0x1fa8a000 and PON_PMA 0x1fa8b000, belong to
 * the PCS driver and are not mapped here.
 */
enum airoha_pon_phy_win {
	AIROHA_PON_PHY_WIN_RG1,
	AIROHA_PON_PHY_WIN_NUMS,
};

/**
 * struct airoha_pon_phy - the state of one AN7581 PON PHY
 * @dev: the platform device
 * @pon_pcs: the PON PCS of the generic PHY, which reports the downstream
 *	     state to the PON core
 * @win: the mapped register windows, indexed by enum airoha_pon_phy_win
 * @win_phys: the physical base of each window, for the debugfs dump
 * @scu: the clock controller syscon: WAN mode, resets, PBUS access, LED mux
 * @chip_scu: the chip syscon: the PON pin mode
 * @pcs: the PCS that owns the PON serdes
 * @tx_disable: the transmitter disable line of the optical module, optional
 * @tx_burst_enable: the burst enable line, optional, claimed and held only
 * @poll: the link state machine, airoha_pon_phy_poll()
 * @poll_ms: the delay before the next run of @poll
 * @irq_status: the link interrupt sources latched for @poll, under @lock
 * @rogue_pending: the rogue ONU detector fired since the last @poll, under
 *		   @lock
 * @ops_lock: serializes the PHY ops, the reset and the poll
 * @irq: the PHY interrupt
 * @running: the PHY is powered on and @poll runs, written under @ops_lock
 * @reset_failed: the last airoha_pon_phy_hw_reset() did not complete
 * @sfp_vld_level: the active level of each module status line, from the DT
 * @pma_signal_cfg: the two PMA words that read the module status lines, from
 *		    the DT
 * @rx_gain: the receive front end gain, from the DT
 * @rx_peaking: the receive front end peaking, from the DT
 * @initialized: airoha_pon_phy_mod_init() succeeded since the last hardware
 *		 reset
 * @first_plug: the next plug in runs the first plug in sequence
 * @plug_out_armed: a plug out may run next
 * @plug_in_armed: a plug in may run next
 * @laser_on: the transmitter state the MAC last asked for
 * @rogue_armed: the rogue ONU detector of the PMA is armed; the interrupt
 *		 handler reads it without a lock
 * @rogue: the rogue ONU detector fired; the transmitter stays off until
 *	   airoha_pon_phy_mod_init() runs again or the PHY powers off
 * @shut_down: the system shuts down; the transmitter stays off whatever
 *	       the MAC asks
 * @ds_fec: the downstream FEC mode the MAC last asked for
 * @fec: the FEC counts folded before the hardware cleared its counters
 * @fec_base: the value of each live FEC counter that @fec already holds
 * @link: the link state as the poll last saw it
 * @lock: guards the register read, modify, write, @irq_status and
 *	  @rogue_pending
 *
 * The fiber transitions alternate. Only a plug out may follow a plug in.
 * Only a plug in may follow a plug out. So each transition records in
 * @plug_out_armed or @plug_in_armed whether the other one is allowed next.
 * The first plug in runs the long sequence and is taken once per serdes
 * enable.
 *
 * @laser_on and @ds_fec hold what the activation core last asked for. A
 * reset clears both in the hardware; neither comes back on its own.
 *
 * The rogue ONU detector of the PMA is armed every time the transmitter
 * goes on. When it fires, the interrupt handler masks it and @rogue keeps
 * the transmitter off whatever the MAC asks, as the vendor driver does.
 * The hold ends with the next airoha_pon_phy_mod_init(), a full reset or
 * the mode set after a hardware reset, as in the vendor driver; or with
 * the power off of the PHY, which the MAC runs when the operator disables
 * the link. So a report never leaves the ONU dark for good: the reset
 * after the unanswered serial number grants or an enable 0 then enable 1
 * ends it.
 *
 * The FEC latches reset with the link, a retrain or a hardware reset. So
 * @fec accumulates them before each of these. @fec takes only what a latch
 * added above @fec_base. A retrain or a hardware reset sets @fec_base to 0;
 * a latch below @fec_base restarted from 0, so all of it is new. The reads
 * add the live increments on top.
 */
struct airoha_pon_phy {
	struct device *dev;
	struct pon_pcs pon_pcs;
	void __iomem *win[AIROHA_PON_PHY_WIN_NUMS];
	resource_size_t win_phys[AIROHA_PON_PHY_WIN_NUMS];
	struct regmap *scu;
	struct regmap *chip_scu;
	struct phylink_pcs *pcs;
	struct gpio_desc *tx_disable;
	struct gpio_desc *tx_burst_enable;
	struct delayed_work poll;
	unsigned int poll_ms;
	u32 irq_status;
	bool rogue_pending;
	/* serializes the PHY ops against the poll */
	struct mutex ops_lock;
	int irq;
	bool running;
	bool reset_failed;
	u32 sfp_vld_level;
	u32 pma_signal_cfg[2];
	u8 rx_gain;
	u8 rx_peaking;
	bool initialized;
	bool first_plug;
	bool plug_out_armed;
	bool plug_in_armed;
	bool laser_on;
	bool rogue_armed;
	bool rogue;
	bool shut_down;
	enum phy_pon_fec ds_fec;
	struct pon_fec_stats fec;
	struct pon_fec_stats fec_base;
	enum {
		AIROHA_PON_PHY_LINK_UNKNOWN,
		AIROHA_PON_PHY_LINK_LOS,
		AIROHA_PON_PHY_LINK_READY,
	} link;
	/* guards the register read, modify, write and the interrupt status
	 * the handler keeps for the poll
	 */
	spinlock_t lock;
};

#endif /* PHY_AIROHA_PON_H */
