/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#ifndef AIROHA_PON_H
#define AIROHA_PON_H

#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/if_ether.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/pon.h>
#include <net/pon/phy.h>
#include <net/pon/ploam_msg.h>
#include <uapi/linux/pon.h>

struct airoha_pon;
struct device;
struct regmap;
struct sk_buff;

#define AIROHA_PON_POLL_US		1
#define AIROHA_PON_POLL_TIMEOUT_US	3000
#define AIROHA_PON_IF_STOP_POLL_US	1
#define AIROHA_PON_IF_STOP_TIMEOUT_US	1000

#define AIROHA_PON_IF_MBI_RX	BIT(0)
#define AIROHA_PON_IF_MBI_TX	BIT(1)
#define AIROHA_PON_IF_MPI_RX	BIT(2)
#define AIROHA_PON_IF_MPI_TX	BIT(3)

/**
 * struct airoha_pon_platform - the board facts the PON cannot read itself
 * @mac: the MAC address of the data network device
 *
 * Programmed into flash in manufacturing and read at probe the way any
 * network device reads its own address.
 */
struct airoha_pon_platform {
	u8 mac[ETH_ALEN];
};

/**
 * enum airoha_pon_key_slot - the 128-bit key slots of the MAC
 * @AIROHA_PON_KEY_AES_UC0: unicast data key, index 0
 * @AIROHA_PON_KEY_AES_UC1: unicast data key, index 1
 * @AIROHA_PON_KEY_AES_BC0: broadcast data key, index 0
 * @AIROHA_PON_KEY_AES_BC1: broadcast data key, index 1
 * @AIROHA_PON_KEY_PLOAM_IK0: PLOAM integrity key, group 0
 * @AIROHA_PON_KEY_PLOAM_IK1: PLOAM integrity key, group 1
 * @AIROHA_PON_KEY_OMCI_IK0: OMCI integrity key, group 0
 * @AIROHA_PON_KEY_OMCI_IK1: OMCI integrity key, group 1
 * @AIROHA_PON_KEY_KEK0: key encryption key, group 0
 * @AIROHA_PON_KEY_KEK1: key encryption key, group 1
 * @AIROHA_PON_KEY_MSK: the master session key the derivations start from
 *
 * Each slot is four registers; airoha_pon_key_write() maps a slot to them.
 */
enum airoha_pon_key_slot {
	AIROHA_PON_KEY_AES_UC0,
	AIROHA_PON_KEY_AES_UC1,
	AIROHA_PON_KEY_AES_BC0,
	AIROHA_PON_KEY_AES_BC1,
	AIROHA_PON_KEY_PLOAM_IK0,
	AIROHA_PON_KEY_PLOAM_IK1,
	AIROHA_PON_KEY_OMCI_IK0,
	AIROHA_PON_KEY_OMCI_IK1,
	AIROHA_PON_KEY_KEK0,
	AIROHA_PON_KEY_KEK1,
	AIROHA_PON_KEY_MSK,
};

/**
 * enum airoha_pon_keygen_cmd - the hardware key derivations
 * @AIROHA_PON_KEYGEN_REG_MSK: the MSK from the registration id,
 *	ITU-T G.9807.1 formula C.15-2
 * @AIROHA_PON_KEYGEN_SK: the session key, formula C.15-3
 * @AIROHA_PON_KEYGEN_OMCI_IK: the OMCI integrity key, formula C.15-4
 * @AIROHA_PON_KEYGEN_PLOAM_IK: the PLOAM integrity key, formula C.15-5
 * @AIROHA_PON_KEYGEN_KEK: the key encryption key, formula C.15-6
 *
 * The start bits of the KEY_GEN register. See G.9807.1 clauses C.15.3.2 and
 * C.15.3.3.
 */
enum airoha_pon_keygen_cmd {
	AIROHA_PON_KEYGEN_REG_MSK	= BIT(0),
	AIROHA_PON_KEYGEN_SK		= BIT(1),
	AIROHA_PON_KEYGEN_OMCI_IK	= BIT(2),
	AIROHA_PON_KEYGEN_PLOAM_IK	= BIT(3),
	AIROHA_PON_KEYGEN_KEK		= BIT(4),
};

/**
 * enum airoha_pon_key_out - the readable outputs of the key derivations
 * @AIROHA_PON_KEY_OUT_REG_MSK: the MSK derived from the registration id
 * @AIROHA_PON_KEY_OUT_HW: the key the last integrity key or KEK derivation
 *	produced
 */
enum airoha_pon_key_out {
	AIROHA_PON_KEY_OUT_REG_MSK,
	AIROHA_PON_KEY_OUT_HW,
};

#define AIROHA_PON_CMAC_DIR_NORMAL	0
#define AIROHA_PON_CMAC_DIR_DS		1
#define AIROHA_PON_CMAC_KEY_OMCI	2
#define AIROHA_PON_CMAC_KEY_KEK		4

#define AIROHA_PON_CMAC_MSG_MAX		2048
#define AIROHA_PON_CMAC_RESULT_MAX	32

/**
 * struct airoha_pon_cmac - the OMCI CMAC engine's buffers
 * @lock: serializes the callers of the engine and its buffers
 * @msg: the message buffer, AIROHA_PON_CMAC_MSG_MAX bytes
 * @msg_phys: the DMA address of @msg
 * @result: the result buffer, AIROHA_PON_CMAC_RESULT_MAX bytes
 * @result_phys: the DMA address of @result
 *
 * The engine hashes one message into one result at a time.
 */
struct airoha_pon_cmac {
	/* one caller on the engine and its buffers at a time */
	struct mutex lock;
	u8 *msg;
	dma_addr_t msg_phys;
	u8 *result;
	dma_addr_t result_phys;
};

/**
 * enum airoha_pon_state - the ONU activation states, in the MAC's encoding
 * @AIROHA_PON_STATE_O1: Initial state
 * @AIROHA_PON_STATE_O2_3: Serial Number state
 * @AIROHA_PON_STATE_O4: Ranging state
 * @AIROHA_PON_STATE_O5: Operation state
 * @AIROHA_PON_STATE_O6: Intermittent LODS state
 * @AIROHA_PON_STATE_O7: Emergency Stop state
 *
 * The values are what the ACTIVATION_ST register takes. See ITU-T G.9807.1
 * clause C.12.1.4.1 and Table C.12.1.
 */
enum airoha_pon_state {
	AIROHA_PON_STATE_O1	= 1,
	AIROHA_PON_STATE_O2_3	= 2,
	AIROHA_PON_STATE_O4	= 4,
	AIROHA_PON_STATE_O5	= 5,
	AIROHA_PON_STATE_O6	= 6,
	AIROHA_PON_STATE_O7	= 7,
};

/**
 * enum airoha_pon_exit - why the ONU deactivates or leaves O5
 * @AIROHA_PON_EXIT_LODS: loss of downstream sync
 * @AIROHA_PON_EXIT_DEACTIVATE: Deactivate_ONU-ID from the OLT
 * @AIROHA_PON_EXIT_ONU_ID: Assign_ONU-ID with another ONU-ID for this ONU
 * @AIROHA_PON_EXIT_DISABLE_SN: Disable_Serial_Number from the OLT
 * @AIROHA_PON_EXIT_ENABLE_SN: Disable_Serial_Number with the enable option
 * @AIROHA_PON_EXIT_TO2: TO2 expired in O6
 * @AIROHA_PON_EXIT_LINK_OFF: userspace disabled the link
 * @AIROHA_PON_EXIT_LINK_ON: userspace enabled the link, which restarts it
 * @AIROHA_PON_EXIT_EMERGENCY: userspace set or cleared the emergency stop
 * @AIROHA_PON_EXIT_COUNT: the number of causes
 *
 * The events of ITU-T G.9807.1 Table C.12.4 and the driver's own.
 */
enum airoha_pon_exit {
	AIROHA_PON_EXIT_LODS,
	AIROHA_PON_EXIT_DEACTIVATE,
	AIROHA_PON_EXIT_ONU_ID,
	AIROHA_PON_EXIT_DISABLE_SN,
	AIROHA_PON_EXIT_ENABLE_SN,
	AIROHA_PON_EXIT_TO2,
	AIROHA_PON_EXIT_LINK_OFF,
	AIROHA_PON_EXIT_LINK_ON,
	AIROHA_PON_EXIT_EMERGENCY,
	AIROHA_PON_EXIT_COUNT,
};

#define AIROHA_PON_LINK_OFF	0
#define AIROHA_PON_LINK_UP	1

#define AIROHA_PON_PLOAM_DOWN_WORDS	13

/**
 * struct airoha_pon_onu - the identity and activation state of the ONU
 * @state: the activation state, an enum airoha_pon_state value
 * @onu_id: the ONU-ID the OLT assigned, or PON_PLOAM_ONU_ID_UNASSIGNED
 * @omcc: the XGEM port id of the OMCC, or PON_PLOAM_ONU_ID_UNASSIGNED
 * @sn: the serial number, Vendor_ID then VSSN
 * @reg_id: the Registration_ID
 * @pon_tag: the PON-TAG of the last Burst_Profile taken, the one the MAC
 *	holds
 * @eqd_olt_absolute: the equalization delay the OLT assigned, in bit periods
 *	at 2.48832 Gbit/s
 * @eqd_olt_init: the value of @eqd_olt_absolute the MAC was last programmed
 *	with
 * @emergency: the OLT disabled the ONU; it stays in O7
 * @saved_ploam_kidx: the PLOAM integrity key index kept across a type-B
 *	switch
 * @saved_omci_kidx: the OMCI integrity key index kept across a type-B switch
 * @link_status: AIROHA_PON_LINK_UP or AIROHA_PON_LINK_OFF
 *
 * The PLOAM engine owns it and every other part of the driver reads it
 * through the instance. See ITU-T G.9807.1 clause C.11.2.6 for the serial
 * number, Table C.11.25 for the Registration_ID, Table C.11.4 for the
 * PON-TAG and Table C.11.7 for the equalization delay.
 */
struct airoha_pon_onu {
	u32 state;
	u32 onu_id;
	u16 omcc;
	u8 sn[PON_PLOAM_SN_LEN];
	u8 reg_id[PON_PLOAM_REG_ID_LEN];
	u8 pon_tag[PON_PLOAM_PON_TAG_LEN];
	u32 eqd_olt_absolute;
	u32 eqd_olt_init;
	u8 emergency;
	u8 saved_ploam_kidx;
	u8 saved_omci_kidx;
	u32 link_status;
};

/**
 * struct airoha_pon_ploam - the activation engine
 * @irq_lock: guards the latch that the interrupt fills and the deferred half
 *	drains, @irq_status to @irq_err
 * @irq_status: the interrupt status bits not yet handled
 * @irq_tx: the transmit error status not yet handled
 * @irq_sn_sent: the Serial_Number_ONU sent interrupts not yet handled
 * @irq_reg_sent: the interrupts not yet handled of a Registration message
 *	the MAC sent in O4
 * @irq_err: the error group interrupts not yet handled
 * @err_int_window: the start of the one-second window of the error interrupt
 *	throttle, in jiffies, or 0
 * @err_int_count: the error interrupts in the current window
 * @err_int_throttled: the error interrupts are masked
 * @sn_sent_count: the Serial_Number_ONU messages sent since the last entry
 *	to O1, O4, O5 or O7
 * @rx_overruns: the overruns of the downstream PLOAM FIFO seen
 * @tx_unsent: the upstream PLOAM messages not written for lack of room in
 *	the upstream PLOAM FIFO
 * @irq_work: the deferred half of the interrupt
 * @state_report: reports the activation state to net/pon
 * @to1: the ranging timer TO1
 * @to2: the LODS timer TO2
 * @saved_us_profiles: the burst profile valid bits kept across O6
 * @phy_link_ready: the PHY reports downstream sync; kept so that a repeated
 *	PHY event costs nothing
 * @link_enabled: userspace enabled the link
 *
 * See ITU-T G.9807.1 clause C.12.1.4.1 and Table C.12.2 for TO1 and TO2.
 */
struct airoha_pon_ploam {
	/* guards the interrupt latch, @irq_status to @irq_err */
	spinlock_t irq_lock;
	u32 irq_status;
	u32 irq_tx;
	u32 irq_sn_sent;
	u32 irq_reg_sent;
	u32 irq_err;
	unsigned long err_int_window;
	u32 err_int_count;
	bool err_int_throttled;
	int sn_sent_count;
	u64 rx_overruns;
	u64 tx_unsent;
	struct pon_work irq_work;
	struct pon_work state_report;
	struct pon_delayed_work to1;
	struct pon_delayed_work to2;
	u32 saved_us_profiles;
	bool phy_link_ready;
	bool link_enabled;
};

/**
 * enum airoha_pon_tc_latch - the counter latches of the TC layer
 * @AIROHA_PON_TC_HLEND_HEC_1: HLend HEC, one error
 * @AIROHA_PON_TC_HLEND_HEC_2: HLend HEC, two errors
 * @AIROHA_PON_TC_HLEND_HEC_3: HLend HEC, three errors
 * @AIROHA_PON_TC_ALLOC_HEC_1: allocation structure HEC, one error
 * @AIROHA_PON_TC_ALLOC_HEC_2: allocation structure HEC, two errors
 * @AIROHA_PON_TC_ALLOC_HEC_3: allocation structure HEC, three errors
 * @AIROHA_PON_TC_HDR_HEC_1: XGEM header HEC, one error
 * @AIROHA_PON_TC_HDR_HEC_2: XGEM header HEC, two errors
 * @AIROHA_PON_TC_HDR_HEC_3: XGEM header HEC, three errors
 * @AIROHA_PON_TC_SFC_HEC: HEC errors of the PSBd superframe counter structure
 * @AIROHA_PON_TC_PON_ID_HEC: HEC errors of the PSBd operation control
 *	structure, which carries the PON-ID
 * @AIROHA_PON_TC_PLOAM_MIC: downstream PLOAM messages with a wrong MIC
 * @AIROHA_PON_TC_OMCI_MIC: downstream OMCI messages with a wrong MIC
 * @AIROHA_PON_TC_ETH_FCS: Ethernet frames received with a wrong FCS
 * @AIROHA_PON_TC_KEY_ERR: XGEM frames received with a key that is not valid
 * @AIROHA_PON_TC_LOST_WORDS: words lost after an XGEM header HEC error
 * @AIROHA_PON_TC_INVALID_PROF: grants that name an unknown burst profile
 * @AIROHA_PON_TC_RX_PLOAMD: downstream PLOAM messages received
 * @AIROHA_PON_TC_TX_PLOAMU: upstream PLOAM messages sent
 * @AIROHA_PON_TC_TX_XGEM: XGEM frames sent
 * @AIROHA_PON_TC_RX_BYTES: bytes received in non-idle XGEM frames
 * @AIROHA_PON_TC_TX_BYTES: bytes sent in non-idle XGEM frames
 * @AIROHA_PON_TC_TX_NLF_XGEM: XGEM frames sent that are not the last fragment
 * @AIROHA_PON_TC_TX_ACK_PLOAMU: upstream Acknowledgment messages sent, those
 *	of the software and those the hardware generates
 * @AIROHA_PON_TC_LATCHES: the number of latches
 *
 * The one, two and three error split is that of the vendor counter names.
 * See ITU-T G.9807.1 clauses C.8.1.1.1, C.8.1.1.2.7, C.10.1.1.1.2 and
 * C.10.1.1.1.3 for the HEC fields.
 */
enum airoha_pon_tc_latch {
	AIROHA_PON_TC_HLEND_HEC_1,
	AIROHA_PON_TC_HLEND_HEC_2,
	AIROHA_PON_TC_HLEND_HEC_3,
	AIROHA_PON_TC_ALLOC_HEC_1,
	AIROHA_PON_TC_ALLOC_HEC_2,
	AIROHA_PON_TC_ALLOC_HEC_3,
	AIROHA_PON_TC_HDR_HEC_1,
	AIROHA_PON_TC_HDR_HEC_2,
	AIROHA_PON_TC_HDR_HEC_3,
	AIROHA_PON_TC_SFC_HEC,
	AIROHA_PON_TC_PON_ID_HEC,
	AIROHA_PON_TC_PLOAM_MIC,
	AIROHA_PON_TC_OMCI_MIC,
	AIROHA_PON_TC_ETH_FCS,
	AIROHA_PON_TC_KEY_ERR,
	AIROHA_PON_TC_LOST_WORDS,
	AIROHA_PON_TC_INVALID_PROF,
	AIROHA_PON_TC_RX_PLOAMD,
	AIROHA_PON_TC_TX_PLOAMU,
	AIROHA_PON_TC_TX_XGEM,
	AIROHA_PON_TC_RX_BYTES,
	AIROHA_PON_TC_TX_BYTES,
	AIROHA_PON_TC_TX_NLF_XGEM,
	AIROHA_PON_TC_TX_ACK_PLOAMU,
	AIROHA_PON_TC_LATCHES,
};

#define AIROHA_PON_TC_FOLD_MS		1000

#define AIROHA_PON_PLOAM_DOWN_IDS	(PON_PLOAM_DOWN_REBOOT_ONU + 1)
#define AIROHA_PON_PLOAM_UP_IDS		(PON_PLOAM_UP_SLEEP_REQUEST + 1)

/**
 * struct airoha_pon_tc - the counters of the transmission convergence layer
 * @last: the value each latch had at the last fold or rebase
 * @total: the 64-bit total of each latch
 * @rx_msg: the downstream PLOAM messages received, per message type
 * @tx_msg: the upstream PLOAM messages sent, per message type
 * @fold: folds the latches into @total every AIROHA_PON_TC_FOLD_MS
 *
 * @last and @total are indexed by enum airoha_pon_tc_latch. See ITU-T G.988
 * clauses 9.2.15, 9.2.16 and 9.2.17 for what the counters report.
 */
struct airoha_pon_tc {
	u32 last[AIROHA_PON_TC_LATCHES];
	u64 total[AIROHA_PON_TC_LATCHES];
	u64 rx_msg[AIROHA_PON_PLOAM_DOWN_IDS];
	u64 tx_msg[AIROHA_PON_PLOAM_UP_IDS];
	struct pon_delayed_work fold;
};

#define AIROHA_PON_KEY_LEN		16
#define AIROHA_PON_KEY_GROUPS		2

/**
 * struct airoha_pon_security - the XG(S)-PON key machinery
 * @sma_valid: a secure mutual association exists: an OMCI authentication
 *	handed over @sma_msk
 * @sma_switch_pending: the PLOAM_IK and the KEK of the association take
 *	over at the next Request_Registration
 * @sma_omci_group: the key group of the OMCI_IK of @sma_msk
 * @sma_ploam_group: the key group of the PLOAM_IK and the KEK of @sma_msk
 * @state: the ONU key exchange state, KN0 to KN4
 * @active_index: the key index of the confirmed unicast data key, 0 while
 *	there is none; set on the entry to KN4, cleared on the return to KN0
 *	and when a Key_Control(Generate) names it
 * @report_index: the key index of the last Key_Report(NewKey); in KN2 the
 *	index of the key in exchange
 * @report_seq_no: the sequence number of the last Key_Report(NewKey)
 * @pon_tag: the PON-TAG of the last derivation that completed
 * @keys_stale: no derivation completed since the probe, since the serial
 *	number or the Registration_ID changed, or since keys of an OMCI
 *	authentication took slots of the two groups
 * @kek: the key encryption keys, per key group, the only copy of a derived
 *	key the driver keeps: the key wrap needs it
 * @uc_key: the unicast data keys, per key index
 * @wrapped_key: the new unicast data key, encrypted with the KEK
 * @sma_msk: the master session key of the last OMCI authentication (ITU-T
 *	G.988 clause 9.13.11)
 * @tk4: the key exchange waiting timer TK4
 * @tk5: the Key Ack waiting timer TK5
 *
 * Key group 1 holds the keys derived from the default Registration_ID, key
 * group 0 those derived from the ONU's own; an OMCI authentication puts its
 * keys into the slots the indices do not use. See ITU-T G.9807.1 clause
 * C.15.2.1 for the registration-based keys, clause C.15.3 for the
 * derivations and clause C.15.5.3.3 for the key exchange states and timers.
 */
struct airoha_pon_security {
	bool sma_valid;
	bool sma_switch_pending;
	u8 sma_omci_group;
	u8 sma_ploam_group;
	u8 state;
	u8 active_index;
	u8 report_index;
	u8 report_seq_no;
	u8 pon_tag[PON_PLOAM_PON_TAG_LEN];
	bool keys_stale;
	u8 kek[AIROHA_PON_KEY_GROUPS][AIROHA_PON_KEY_LEN];
	u8 uc_key[AIROHA_PON_KEY_GROUPS][AIROHA_PON_KEY_LEN];
	u8 wrapped_key[AIROHA_PON_KEY_LEN];
	u8 sma_msk[AIROHA_PON_KEY_LEN];
	struct pon_delayed_work tk4;
	struct pon_delayed_work tk5;
};

#define AIROHA_PON_MAX_ALLOC_ID		16384
#define AIROHA_PON_MAX_VALID_GEM_ID	65534

#define AIROHA_PON_NUM_QOS_QUEUES	8

#define AIROHA_PON_HW_FEATURES			\
	(NETIF_F_IP_CSUM | NETIF_F_RXCSUM |	\
	 NETIF_F_TSO6 | NETIF_F_IPV6_CSUM |	\
	 NETIF_F_SG | NETIF_F_TSO | NETIF_F_HW_TC)
#define AIROHA_PON_ALLOC_UNASSIGNED	PON_PLOAM_ALLOC_ID_SN_GRANT_2G5

#define AIROHA_PON_MAX_TCONT		32
#define AIROHA_PON_MAX_GEMPORT		256
#define AIROHA_PON_GPID_TAB_ADDRS	2048
#define AIROHA_PON_GEM_MIB_BLOCK	32

#define AIROHA_PON_MULTICAST_CHANNEL	AIROHA_PON_MAX_TCONT
#define AIROHA_PON_UNKNOWN_CHANNEL	(AIROHA_PON_MAX_TCONT + 1)

/**
 * enum airoha_pon_gem_encryption - the encryption key ring of a GEM port
 * @AIROHA_PON_ENCRYPT_NONE: no encryption
 * @AIROHA_PON_ENCRYPT_UNICAST: unicast encryption in both directions
 * @AIROHA_PON_ENCRYPT_BROADCAST: broadcast (multicast) encryption
 * @AIROHA_PON_ENCRYPT_UNICAST_DS: unicast encryption, downstream only
 *
 * The values of the Encryption key ring attribute of the GEM port network
 * CTP. The GEM port table of the MAC takes only whether the upstream is
 * encrypted. See ITU-T G.988 clause 9.2.3.
 */
enum airoha_pon_gem_encryption {
	AIROHA_PON_ENCRYPT_NONE		= 0,
	AIROHA_PON_ENCRYPT_UNICAST	= 1,
	AIROHA_PON_ENCRYPT_BROADCAST	= 2,
	AIROHA_PON_ENCRYPT_UNICAST_DS	= 3,
};

/**
 * enum airoha_pon_gem_mib - the per-GEM MIB counters
 * @AIROHA_PON_GEM_MIB_RX_FRAMES: frames received
 * @AIROHA_PON_GEM_MIB_RX_BYTES: payload bytes received
 * @AIROHA_PON_GEM_MIB_TX_FRAMES: frames sent
 * @AIROHA_PON_GEM_MIB_TX_BYTES: payload bytes sent
 * @AIROHA_PON_GEM_MIB_COUNT: the number of counters
 *
 * The values are the counter types of the MIB_CTRL_STS register, in the
 * order the counter table holds them.
 */
enum airoha_pon_gem_mib {
	AIROHA_PON_GEM_MIB_RX_FRAMES	= 0,
	AIROHA_PON_GEM_MIB_RX_BYTES	= 1,
	AIROHA_PON_GEM_MIB_TX_FRAMES	= 2,
	AIROHA_PON_GEM_MIB_TX_BYTES	= 3,
	AIROHA_PON_GEM_MIB_COUNT,
};

/**
 * struct airoha_pon_gem_info - one GEM port
 * @port_id: the GEM port id
 * @channel: the transmit channel, AIROHA_PON_MULTICAST_CHANNEL or
 *	AIROHA_PON_UNKNOWN_CHANNEL
 * @tx_encrypt: the upstream encrypt bit of the GEM port table entry
 * @encrypt: the encryption key ring, an enum airoha_pon_gem_encryption value
 * @omcc: the GEM port carries the OMCC
 * @alloc_id: the alloc-id the GEM port rides
 * @tcont_index: the net/pon T-CONT index, which is also the queue of the
 *	data interface
 * @mib_total: the counters folded in before the table was cleared, in
 *	enum airoha_pon_gem_mib order
 * @rcu: frees the entry after the transmit path is done with it
 */
struct airoha_pon_gem_info {
	u32 port_id;
	u8 channel;
	u8 tx_encrypt;
	u8 encrypt;
	bool omcc;
	u16 alloc_id;
	u16 tcont_index;
	u64 mib_total[AIROHA_PON_GEM_MIB_COUNT];
	struct rcu_head rcu;
};

/**
 * struct airoha_pon_gem_tx - what the transmit path needs of a GEM port
 * @tcont_index: the net/pon T-CONT index
 * @channel: the transmit channel
 * @omcc: the GEM port carries the OMCC
 */
struct airoha_pon_gem_tx {
	u16 tcont_index;
	u8 channel;
	bool omcc;
};

/**
 * struct airoha_pon_gem_tables - the T-CONT and GEM port tables
 * @alloc_id: the alloc-id bound to each channel, or
 *	AIROHA_PON_ALLOC_UNASSIGNED
 * @alloc_last: the alloc-id each channel held last, so that an alloc-id the
 *	OLT assigns again after a new activation gets its channel back;
 *	airoha_pon_tcont_del() clears the entry, airoha_pon_tcont_del_all()
 *	keeps it
 * @gem_port: the GEM ports, by port id; the transmit path reads it under RCU
 * @gem_gone: the ids of the GEM ports deleted while the MAC was held in
 *	reset, whose hardware entries airoha_pon_gem_tables_restore()
 *	invalidates
 * @gem_count: the number of entries in @gem_port
 * @gem_mib_block: the valid GEM ports per block of AIROHA_PON_GEM_MIB_BLOCK
 *	ids, rebuilt with every GEM port add and delete; scratch, not state
 * @active_channels: the T-CONT channels the upstream scheduler arbitrates
 * @idle_threshold: the idle GEM threshold @active_channels selects
 * @stale: the GEM port table or the MIB index changed in software while the
 *	MAC was held in reset, so the hardware does not hold the change yet
 *
 * AIROHA_PON_MAX_ALLOC_ID and AIROHA_PON_MAX_VALID_GEM_ID follow from the
 * ITU-T field widths and bound what an OLT may ask for.
 * AIROHA_PON_MAX_TCONT, AIROHA_PON_MAX_GEMPORT and AIROHA_PON_GPID_TAB_ADDRS
 * are the Airoha depths, what this MAC can hold at once. The OLT never
 * assigns a serial number grant alloc-id to an ONU, so
 * AIROHA_PON_ALLOC_UNASSIGNED uses one as the empty mark of @alloc_id. A
 * T-CONT is a QDMA transmit channel; the QDMA gives every channel
 * AIROHA_PON_NUM_QOS_QUEUES queues, so a T-CONT schedules that many
 * priority queues.
 */
struct airoha_pon_gem_tables {
	u16 alloc_id[AIROHA_PON_MAX_TCONT];
	u16 alloc_last[AIROHA_PON_MAX_TCONT];
	struct xarray gem_port;
	struct xarray gem_gone;
	u32 gem_count;
	u16 gem_mib_block[AIROHA_PON_GPID_TAB_ADDRS];
	unsigned int active_channels;
	u16 idle_threshold;
	bool stale;
};

/**
 * struct airoha_pon_net_priv - the private area of the data network device
 * @pon: the PON MAC the device belongs to
 *
 * AIROHA_PON_HW_FEATURES is what the frame engine does for a PON frame, the
 * same set the ethernet side offers. The driver names it because the PON
 * data interface is its own device and must not reach into the private
 * header of the ethernet driver for it.
 */
struct airoha_pon_net_priv {
	struct airoha_pon *pon;
};

/**
 * struct airoha_pon - one Airoha PON MAC
 * @dev: the platform device
 * @base: the MAC register window
 * @scu: the system control unit
 * @phy: the PON PHY the MAC drives
 * @pcs: the PON PCS of the PHY, which the MAC attaches to its net/pon
 *	 device: the sync level, the FEC counters and the link reports
 * @phy_powered: the MAC powered the PHY on
 * @irq: the MAC interrupt
 * @dgasp_irq: the dying gasp interrupt, or a negative value without one
 * @plat: what the board's flash says about the ONU
 * @pdev: the net/pon device, from its registration until the driver gives it
 *	  back, which is after it has unregistered
 * @netdev: the data network device
 * @onu: the identity and activation state the engine keeps
 * @ploam: the activation engine
 * @security: the key machinery
 * @cmac: the OMCI CMAC engine's buffers
 * @gem: the T-CONT and GEM port tables
 * @tc: the counters of the transmission convergence layer
 */
struct airoha_pon {
	struct device *dev;
	void __iomem *base;
	struct regmap *scu;
	struct phy *phy;
	struct pon_pcs *pcs;
	bool phy_powered;
	int irq;
	int dgasp_irq;

	struct airoha_pon_platform plat;
	struct pon_dev *pdev;
	struct net_device *netdev;

	struct airoha_pon_onu onu;
	struct airoha_pon_ploam ploam;
	struct airoha_pon_security security;
	struct airoha_pon_cmac cmac;
	struct airoha_pon_gem_tables gem;
	struct airoha_pon_tc tc;
};

int airoha_pon_tcont_table_bind(struct airoha_pon *pon, u16 alloc_id, int want);
int airoha_pon_tcont_table_unbind(struct airoha_pon *pon, u16 alloc_id);
int airoha_pon_gem_table_write(struct airoha_pon *pon, u16 gem_id, bool valid,
			       bool unicast, bool encrypt);
void airoha_pon_counter_clear(struct airoha_pon *pon, bool errors);
int airoha_pon_gem_table_mib_idx_write(struct airoha_pon *pon, u16 addr,
				       u16 data);
int airoha_pon_gem_table_mib_read(struct airoha_pon *pon, u16 gem_id, u8 type,
				  bool clear, u64 *val);
void airoha_pon_mib_counter_type_set(struct airoha_pon *pon, bool ethernet);
void airoha_pon_tx_fcs_tbl_init(struct airoha_pon *pon);

int airoha_pon_key_write(struct airoha_pon *pon, int slot, const u8 *key);
void airoha_pon_key_index_set(struct airoha_pon *pon, bool omci, u8 index);
u8 airoha_pon_key_index_get(struct airoha_pon *pon, bool omci);
int airoha_pon_keygen_run(struct airoha_pon *pon, u32 cmd);
int airoha_pon_keygen_read(struct airoha_pon *pon, int out, u8 *key);
int airoha_pon_rx_key_valid(struct airoha_pon *pon, int slot, bool valid);
bool airoha_pon_rx_keys_valid(struct airoha_pon *pon, bool broadcast);
void airoha_pon_tx_key_set(struct airoha_pon *pon, bool second, bool valid);
void airoha_pon_tx_key_invalidate(struct airoha_pon *pon);
void airoha_pon_us_aes_seq_14b_set(struct airoha_pon *pon, bool enable);
int airoha_pon_cmac_init(struct airoha_pon *pon);
int airoha_pon_cmac_hash(struct airoha_pon *pon, u8 key_idx, u8 dir,
			 const u8 *msg, u32 msg_len, u8 *result,
			 u32 result_len);

void airoha_pon_rmw(struct airoha_pon *pon, u32 reg, u32 mask, u32 val);
void airoha_pon_serial_set(struct airoha_pon *pon, const u8 *sn);
void airoha_pon_reg_id_set(struct airoha_pon *pon, const u8 *reg_id);
void airoha_pon_onu_id_set(struct airoha_pon *pon, u16 onu_id, bool valid);
void airoha_pon_tag_set(struct airoha_pon *pon, const u8 *tag);
void airoha_pon_act_state_set(struct airoha_pon *pon, u8 state);
bool airoha_pon_mac_held(struct airoha_pon *pon);
int airoha_pon_if_enable(struct airoha_pon *pon, u32 sel, bool on);
void airoha_pon_mac_reset(struct airoha_pon *pon, bool hold);
void airoha_pon_tx_late_resync_set(struct airoha_pon *pon, bool enable);
int airoha_pon_resync(struct airoha_pon *pon);
bool airoha_pon_tx_sync_ready(struct airoha_pon *pon);
int airoha_pon_us_profile_set(struct airoha_pon *pon, u8 index, u32 psbu_len,
			      u8 version);
void airoha_pon_us_profiles_invalidate(struct airoha_pon *pon);
u32 airoha_pon_us_profiles_get(struct airoha_pon *pon);
void airoha_pon_us_profiles_set(struct airoha_pon *pon, u32 val);
void airoha_pon_response_time_set(struct airoha_pon *pon, u16 tresp);
u32 airoha_pon_response_time_get(struct airoha_pon *pon);
void airoha_pon_eqd_set(struct airoha_pon *pon, u32 eqd);
u32 airoha_pon_eqd_get(struct airoha_pon *pon);
void airoha_pon_idle_gem_threshold_set(struct airoha_pon *pon, u16 thld);
void airoha_pon_ploam_mic_drop_set(struct airoha_pon *pon, bool enable);
void airoha_pon_dying_gasp_set(struct airoha_pon *pon, bool hw, u32 num);
int airoha_pon_ds_fec_mode_set(struct airoha_pon *pon, enum phy_pon_fec mode);
void airoha_pon_omci_mic_hw_set(struct airoha_pon *pon, bool downstream,
				bool hw);
void airoha_pon_ploam_filter_set(struct airoha_pon *pon, bool msg, bool prof);
void airoha_pon_o52_idle_only_set(struct airoha_pon *pon, bool enable);
void airoha_pon_tc_fold(struct airoha_pon *pon);
u64 airoha_pon_tc_fcs_errors(struct airoha_pon *pon);
void airoha_pon_tc_rebase(struct airoha_pon *pon);
void airoha_pon_tc_stats(struct airoha_pon *pon, struct pon_tc_stats *stats);

u32 airoha_pon_int_enable_get(struct airoha_pon *pon);
void airoha_pon_int_enable_set(struct airoha_pon *pon, u32 enable);
u32 airoha_pon_int_status_ack(struct airoha_pon *pon, u32 enable);
void airoha_pon_int_status_clear(struct airoha_pon *pon, u32 bits);
u32 airoha_pon_err_status_ack(struct airoha_pon *pon);
bool airoha_pon_ploam_recv_overrun(struct airoha_pon *pon);
int airoha_pon_ploam_recv(struct airoha_pon *pon, __be32 *msg,
			  unsigned int nwords);
int airoha_pon_ploam_send(struct airoha_pon *pon, const __be32 *msg,
			  unsigned int nwords);

void airoha_pon_ploam_init(struct airoha_pon *pon);
int airoha_pon_ploam_register(struct airoha_pon *pon);
void airoha_pon_ploam_unregister(struct airoha_pon *pon);
void airoha_pon_ploam_int_init(struct airoha_pon *pon);
int airoha_pon_reset_ctrl(struct airoha_pon *pon, bool hold);
void airoha_pon_mac_init(struct airoha_pon *pon);
void airoha_pon_ploam_deactivate(struct airoha_pon *pon,
				 enum airoha_pon_exit cause);
void airoha_pon_ploam_emergency_set(struct airoha_pon *pon, bool on);
void airoha_pon_ploam_timers_stop(struct airoha_pon *pon);
void airoha_pon_ploam_tc_fold_start(struct airoha_pon *pon);
void airoha_pon_ploam_send_key_report(struct airoha_pon *pon, u8 seq_no,
				      u8 type, u8 index, u8 num, const u8 *key,
				      u8 len);
void airoha_pon_ploam_pcs_link(struct airoha_pon *pon, bool up);
void airoha_pon_ploam_link_clear(struct airoha_pon *pon);
bool airoha_pon_ploam_sync_check(struct airoha_pon *pon);
void airoha_pon_identity_serial_set(struct airoha_pon *pon, const u8 *sn);
void airoha_pon_identity_reg_id_set(struct airoha_pon *pon, const u8 *reg_id);

u8 airoha_pon_security_ploam_ik_idx_get(struct airoha_pon *pon);
u8 airoha_pon_security_omci_ik_idx_get(struct airoha_pon *pon);
void airoha_pon_security_keys_derive(struct airoha_pon *pon);
int airoha_pon_security_key_request(struct airoha_pon *pon, u8 index,
				    u8 control, u8 seq_no);
void airoha_pon_security_registration(struct airoha_pon *pon);
int airoha_pon_security_msk_set(struct airoha_pon *pon, const u8 *msk);
int airoha_pon_security_bcast_key_set(struct airoha_pon *pon, u8 index,
				      const u8 *wrapped);
void airoha_pon_security_reset(struct airoha_pon *pon);
void airoha_pon_security_data_keys_invalidate(struct airoha_pon *pon);
void airoha_pon_security_stop(struct airoha_pon *pon);
void airoha_pon_security_init(struct airoha_pon *pon);
void airoha_pon_security_start(struct airoha_pon *pon);
void airoha_pon_security_exit(struct airoha_pon *pon);

void airoha_pon_gem_tables_init(struct airoha_pon *pon);
void airoha_pon_gem_tables_exit(struct airoha_pon *pon);
void airoha_pon_gem_tables_hold(struct airoha_pon *pon);
void airoha_pon_gem_tables_restore(struct airoha_pon *pon);
void airoha_pon_onu_assigned(struct airoha_pon *pon, u16 onu_id);
int airoha_pon_tcont_add(struct airoha_pon *pon, u16 alloc_id);
int airoha_pon_tcont_channel(struct airoha_pon *pon, u16 alloc_id);
int airoha_pon_tcont_del(struct airoha_pon *pon, u16 alloc_id);
void airoha_pon_tcont_del_all(struct airoha_pon *pon);
bool airoha_pon_alloc_exists(struct airoha_pon *pon, u16 alloc_id);
int airoha_pon_gem_add(struct airoha_pon *pon, u16 gem_id, u8 channel,
		       bool unicast, u16 alloc_id, bool omcc);
int airoha_pon_gem_encrypt_set(struct airoha_pon *pon, u16 gem_id,
			       enum airoha_pon_gem_encryption enc);
int airoha_pon_gem_del(struct airoha_pon *pon, u16 gem_id);
void airoha_pon_gem_unbind_all(struct airoha_pon *pon);
struct airoha_pon_gem_info *airoha_pon_gem_info_find(struct airoha_pon *pon,
						     u16 gem_id);
int airoha_pon_gem_tx_get(struct airoha_pon *pon, u16 gem_id,
			  struct airoha_pon_gem_tx *tx);
int airoha_pon_gem_counters(struct airoha_pon *pon, u16 gem_id,
			    u64 *counters);

int airoha_pon_net_create(struct airoha_pon *pon, const u8 *mac);
int airoha_pon_net_gem_xmit(struct pon_dev *pdev, u16 gem_id,
			    struct sk_buff *skb);
void airoha_pon_net_destroy(struct airoha_pon *pon);

int airoha_pon_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb);
int airoha_pon_omci_mic_ds(struct airoha_pon *pon, struct sk_buff *skb);

void airoha_pon_event(struct airoha_pon *pon, const struct pon_event *ev);
void airoha_pon_alarm(struct airoha_pon *pon, u32 alarm, bool raised);
void airoha_pon_ploam_notify(struct airoha_pon *pon, u8 state);

int airoha_pon_ops_register(struct airoha_pon *pon);
void airoha_pon_ops_unregister(struct airoha_pon *pon);
void airoha_pon_ops_release(struct airoha_pon *pon);

u32 airoha_pon_dev_mode(struct airoha_pon *pon);
u32 airoha_pon_response_time_ns(struct airoha_pon *pon);
int airoha_pon_start(struct airoha_pon *pon, bool on);

#endif /* AIROHA_PON_H */
