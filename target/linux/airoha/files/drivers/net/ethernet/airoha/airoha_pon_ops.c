// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 John Crispin <john@phrozen.org> */

#include <crypto/utils.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <net/pon.h>

#include "airoha_pon.h"

/**
 * DOC: net/pon device operations
 *
 * The driver's pon_dev_ops: what net/pon asks the Airoha PON MAC for. The
 * T-CONTs, the GEM ports, the identity, the counters and the OMCI channel.
 */

static const struct pon_dev_caps airoha_pon_dev_caps = {
	.modes		= BIT(PON_MODE_XGS_PON),
	.max_tconts	= AIROHA_PON_MAX_TCONT,
	.max_gems	= AIROHA_PON_MAX_GEMPORT - 1,
};

/**
 * ops_pon() - the PON MAC behind a net/pon device
 * @pdev: the net/pon device
 *
 * Return: the driver's instance.
 */
static struct airoha_pon *ops_pon(struct pon_dev *pdev)
{
	return pdev->drv_priv;
}

/**
 * ops_gem_channel() - the channel a GEM port rides
 * @pon: the PON MAC
 * @alloc_id: the alloc-id of the GEM port's T-CONT
 * @unicast: the GEM port carries upstream frames
 *
 * A unicast GEM rides the channel its alloc-id is bound to. The activation
 * core binds the alloc-id on every activation and keeps the binding in
 * the software copy @pon->gem.alloc_id[], which the lookup reads; an
 * alloc-id with no channel yet gets the unknown channel and the transmit
 * path refuses the GEM until a later bind resolves it.
 *
 * Context: Instance lock held.
 * Return: the channel, AIROHA_PON_MULTICAST_CHANNEL for a downstream only
 * GEM port, or AIROHA_PON_UNKNOWN_CHANNEL.
 */
static u8 ops_gem_channel(struct airoha_pon *pon, u16 alloc_id, bool unicast)
{
	int channel;

	if (!unicast)
		return AIROHA_PON_MULTICAST_CHANNEL;

	channel = airoha_pon_tcont_channel(pon, alloc_id);

	return channel < 0 ? AIROHA_PON_UNKNOWN_CHANNEL : channel;
}

/**
 * ops_gem_is_omcc() - test for the GEM port of the OMCC
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 *
 * The OMCC rides the default XGEM Port-ID, which equals the ONU-ID. See
 * ITU-T G.9807.1 clause C.6.1.5.8. Without an ONU-ID there is no OMCC; the
 * unassigned mark 0x3FF is then XGEM Port-ID 1023, which Table C.6.6 makes
 * assignable like any other.
 *
 * Context: Instance lock held.
 * Return: true when @gem_id carries the OMCC.
 */
static bool ops_gem_is_omcc(struct airoha_pon *pon, u16 gem_id)
{
	return pon->onu.onu_id != PON_PLOAM_ONU_ID_UNASSIGNED &&
	       gem_id == pon->onu.omcc;
}

/**
 * ops_gem_program() - create or re-program one GEM port for the core
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @alloc_id: the alloc-id of the GEM port's T-CONT
 * @unicast: the GEM port carries upstream frames
 *
 * The table re-programs a GEM it already holds and creates one it does not.
 * An alloc-id is 14 bits wide (ITU-T G.9807.1 clause C.6.1.5.7).
 *
 * Context: Instance lock held. Sleeps.
 * Return: 0, -EBUSY for the GEM port of the OMCC, -ERANGE for an alloc-id
 * out of range, or what airoha_pon_gem_add() returns.
 */
static int ops_gem_program(struct airoha_pon *pon, u16 gem_id, u16 alloc_id,
			   bool unicast)
{
	u8 channel = ops_gem_channel(pon, alloc_id, unicast);

	if (ops_gem_is_omcc(pon, gem_id))
		return -EBUSY;
	if (unicast && alloc_id >= AIROHA_PON_MAX_ALLOC_ID)
		return -ERANGE;

	return airoha_pon_gem_add(pon, gem_id, channel, unicast, alloc_id,
				  false);
}

/**
 * ops_tcont_set() - accept a T-CONT binding from the core
 * @pdev: the net/pon device
 * @cfg: the T-CONT index and its alloc-id
 * @extack: the netlink extended ack
 *
 * Implements the tcont_set op of struct pon_dev_ops. The driver binds an
 * alloc-id to a channel when the OLT assigns it with Assign_Alloc-ID, so
 * this only checks the alloc-id range (ITU-T G.9807.1 clause C.6.1.5.7).
 *
 * Context: Instance lock held.
 * Return: 0, or -ERANGE for an alloc-id wider than 14 bits.
 */
static int ops_tcont_set(struct pon_dev *pdev,
			 const struct pon_tcont_cfg *cfg,
			 struct netlink_ext_ack *extack)
{
	if (cfg->alloc_id >= AIROHA_PON_MAX_ALLOC_ID) {
		NL_SET_ERR_MSG(extack, "the alloc-id is out of range");
		return -ERANGE;
	}

	return 0;
}

/**
 * ops_tcont_clear() - accept the release of a T-CONT from the core
 * @pdev: the net/pon device
 * @cfg: the stored T-CONT binding
 * @extack: the netlink extended ack
 *
 * Implements the tcont_clear op of struct pon_dev_ops. The channel belongs
 * to the alloc-id until the OLT deallocates it or the ONU leaves the
 * activation, so there is nothing to undo here.
 *
 * Context: Instance lock held.
 * Return: 0.
 */
static int ops_tcont_clear(struct pon_dev *pdev,
			   const struct pon_tcont_cfg *cfg,
			   struct netlink_ext_ack *extack)
{
	return 0;
}

/**
 * ops_tcont_channel() - the conduit channel a T-CONT is bound to
 * @pdev: the net/pon device
 * @cfg: the T-CONT binding
 *
 * Implements the tcont_channel op of struct pon_dev_ops.
 *
 * Context: Instance lock held; rtnl held by some callers only.
 * Return: the channel, or -ENOLINK while the OLT has not assigned the
 * alloc-id.
 */
static int ops_tcont_channel(struct pon_dev *pdev,
			     const struct pon_tcont_cfg *cfg)
{
	u8 channel = ops_gem_channel(ops_pon(pdev), cfg->alloc_id, true);

	return channel == AIROHA_PON_UNKNOWN_CHANNEL ? -ENOLINK : channel;
}

/**
 * ops_gem_add() - create or re-program a GEM port
 * @pdev: the net/pon device
 * @cfg: the GEM port
 * @extack: the netlink extended ack
 *
 * Implements the gem_add op of struct pon_dev_ops. A GEM port whose
 * direction is ANI-to-UNI only is programmed as a multicast GEM port; the
 * others ride the channel of their alloc-id. The encryption key ring of
 * ITU-T G.988 clause 9.2.3 maps onto enum airoha_pon_gem_encryption. The
 * broadcast key ring decrypts downstream with the key that
 * ops_bcast_key_set() installed for the key index of each frame. The key
 * ring reaches the hardware once the GEM port has a channel.
 *
 * Context: Instance lock held. Sleeps.
 * Return: 0, or what ops_gem_program() or airoha_pon_gem_encrypt_set()
 * returns.
 */
static int ops_gem_add(struct pon_dev *pdev, const struct pon_gem_cfg *cfg,
		       struct netlink_ext_ack *extack)
{
	bool unicast = cfg->dir != PON_GEM_DIR_DOWNSTREAM;
	struct airoha_pon *pon = ops_pon(pdev);
	enum airoha_pon_gem_encryption enc;
	struct airoha_pon_gem_info *info;
	int ret;

	ret = ops_gem_program(pon, cfg->id, cfg->alloc_id, unicast);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the driver refused the GEM port");
		return ret;
	}

	switch (cfg->key_ring) {
	case PON_GEM_KEY_RING_UNICAST:
		enc = AIROHA_PON_ENCRYPT_UNICAST;
		break;
	case PON_GEM_KEY_RING_UNICAST_DOWNSTREAM:
		enc = AIROHA_PON_ENCRYPT_UNICAST_DS;
		break;
	case PON_GEM_KEY_RING_BROADCAST:
		enc = AIROHA_PON_ENCRYPT_BROADCAST;
		break;
	default:
		enc = AIROHA_PON_ENCRYPT_NONE;
		break;
	}

	info = airoha_pon_gem_info_find(pon, cfg->id);
	if (!info)
		return 0;

	WRITE_ONCE(info->tcont_index, cfg->tcont_valid ? cfg->tcont_index : 0);
	info->encrypt = enc;

	if (info->channel == AIROHA_PON_UNKNOWN_CHANNEL)
		return 0;

	ret = airoha_pon_gem_encrypt_set(pon, cfg->id, enc);
	if (ret) {
		NL_SET_ERR_MSG(extack,
			       "the driver refused the encryption mode");
		return ret;
	}

	return 0;
}

static int ops_gem_encrypted(struct pon_dev *pdev, u16 gem_id,
			     bool *encrypted)
{
	struct airoha_pon *pon = ops_pon(pdev);
	struct airoha_pon_gem_info *info;
	bool broadcast;

	*encrypted = false;

	info = airoha_pon_gem_info_find(pon, gem_id);
	if (!info || info->encrypt == AIROHA_PON_ENCRYPT_NONE)
		return 0;

	broadcast = info->encrypt == AIROHA_PON_ENCRYPT_BROADCAST;
	*encrypted = airoha_pon_rx_keys_valid(pon, broadcast);

	return 0;
}

/**
 * ops_gem_del() - destroy a GEM port
 * @pdev: the net/pon device
 * @gem_id: the GEM port id
 * @extack: the netlink extended ack
 *
 * Implements the gem_del op of struct pon_dev_ops. The GEM port of the OMCC
 * is the driver's and stays.
 *
 * Context: Instance lock held.
 * Return: 0, -EBUSY for the GEM port of the OMCC, or what
 * airoha_pon_gem_del() returns.
 */
static int ops_gem_del(struct pon_dev *pdev, u16 gem_id,
		       struct netlink_ext_ack *extack)
{
	struct airoha_pon *pon = ops_pon(pdev);
	int ret;

	if (ops_gem_is_omcc(pon, gem_id)) {
		NL_SET_ERR_MSG(extack, "the OMCC rides this GEM port");
		return -EBUSY;
	}

	ret = airoha_pon_gem_del(pon, gem_id);
	if (ret)
		NL_SET_ERR_MSG(extack, "the driver refused the removal");
	return ret;
}

/**
 * ops_gem_xmit() - send one frame on a GEM port
 * @pdev: the net/pon device
 * @gem_id: the GEM port
 * @skb: the frame, consumed whatever this returns
 *
 * Implements the gem_xmit op of struct pon_dev_ops.
 *
 * Context: ndo_start_xmit of a GEM network device, without the instance
 * lock.
 * Return: what airoha_pon_net_gem_xmit() returns.
 */
static int ops_gem_xmit(struct pon_dev *pdev, u16 gem_id,
			struct sk_buff *skb)
{
	return airoha_pon_net_gem_xmit(pdev, gem_id, skb);
}

/**
 * ops_gem_stats() - read the counters of one GEM port
 * @pdev: the net/pon device
 * @gem_id: the GEM port
 * @stats: filled with the frame and payload byte counts
 *
 * Implements the gem_stats op of struct pon_dev_ops. The frame counts are
 * Ethernet frames, the MIB frame type airoha_pon_mac_init() selects, as the
 * vendor driver counts them. ITU-T G.988 clause 9.2.13 counts GEM frames: an
 * Ethernet frame the MAC splits over two allocations counts once here and
 * twice at the OLT.
 *
 * Context: Instance lock held.
 * Return: 0, -ERANGE for an id above AIROHA_PON_MAX_VALID_GEM_ID, or what
 * airoha_pon_gem_counters() returns.
 */
static int ops_gem_stats(struct pon_dev *pdev, u16 gem_id,
			 struct pon_gem_stats *stats)
{
	u64 counters[AIROHA_PON_GEM_MIB_COUNT];
	int ret;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID)
		return -ERANGE;

	ret = airoha_pon_gem_counters(ops_pon(pdev), gem_id, counters);
	if (ret)
		return ret;

	stats->rx_frames = counters[AIROHA_PON_GEM_MIB_RX_FRAMES];
	stats->rx_bytes = counters[AIROHA_PON_GEM_MIB_RX_BYTES];
	stats->tx_frames = counters[AIROHA_PON_GEM_MIB_TX_FRAMES];
	stats->tx_bytes = counters[AIROHA_PON_GEM_MIB_TX_BYTES];

	return 0;
}

/**
 * ops_pcs_link() - the link of the PON PCS went up or down
 * @pdev: the net/pon device
 * @up: the PHY has downstream sync
 *
 * Implements the pcs_link op of struct pon_dev_ops: the DSYNC or the LODS
 * input of the activation state machine.
 *
 * Context: Instance lock held. Sleeps.
 */
static void ops_pcs_link(struct pon_dev *pdev, bool up)
{
	airoha_pon_ploam_pcs_link(ops_pon(pdev), up);
}

/**
 * ops_tc_stats() - read the counters of the transmission convergence layer
 * @pdev: the net/pon device
 * @stats: the members the driver keeps are filled
 *
 * Implements the tc_stats op of struct pon_dev_ops.
 *
 * Context: Instance lock held.
 * Return: 0.
 */
static int ops_tc_stats(struct pon_dev *pdev, struct pon_tc_stats *stats)
{
	airoha_pon_tc_stats(ops_pon(pdev), stats);

	return 0;
}

/**
 * ops_response_time() - the ONU response time the MAC applies
 * @pdev: the net/pon device
 * @ns: filled with the response time in nanoseconds
 *
 * Implements the response_time op of struct pon_dev_ops.
 *
 * Context: Instance lock held.
 * Return: 0.
 */
static int ops_response_time(struct pon_dev *pdev, u32 *ns)
{
	*ns = airoha_pon_response_time_ns(ops_pon(pdev));

	return 0;
}

/**
 * ops_msk_set() - take the master session key of an OMCI authentication
 * @pdev: the net/pon device
 * @msk: the PON_KEY_LEN bytes of the key
 * @extack: the netlink extended ack
 *
 * Implements the msk_set op of struct pon_dev_ops through
 * airoha_pon_security_msk_set().
 *
 * Context: Instance lock held.
 * Return: 0, or what airoha_pon_security_msk_set() returns.
 */
static int ops_msk_set(struct pon_dev *pdev, const u8 *msk,
		       struct netlink_ext_ack *extack)
{
	int ret;

	ret = airoha_pon_security_msk_set(ops_pon(pdev), msk);
	if (ret)
		NL_SET_ERR_MSG(extack,
			       "the MAC did not derive the keys of the MSK");
	return ret;
}

/**
 * ops_bcast_key_set() - install or clear a broadcast data key
 * @pdev: the net/pon device
 * @index: the key index, 1 or 2
 * @key: the PON_KEY_LEN bytes encrypted with the KEK, or NULL to clear
 * @extack: the netlink extended ack
 *
 * Implements the bcast_key_set op of struct pon_dev_ops through
 * airoha_pon_security_bcast_key_set().
 *
 * Context: Instance lock held.
 * Return: 0, or what airoha_pon_security_bcast_key_set() returns.
 */
static int ops_bcast_key_set(struct pon_dev *pdev, u8 index, const u8 *key,
			     struct netlink_ext_ack *extack)
{
	return airoha_pon_security_bcast_key_set(ops_pon(pdev), index, key);
}

/**
 * ops_set_identity() - apply the ONU identity
 * @pdev: the net/pon device
 * @id: the identity, of which only the members marked set changed
 * @extack: the netlink extended ack
 *
 * Implements the set_identity op of struct pon_dev_ops. The registration id
 * is the 36 octet Registration_ID of ITU-T G.9807.1 Table C.11.25. The
 * keys of the activation derive from it (clause C.15.3.3), so a changed one
 * is refused while the link is enabled; the same one is a success. The
 * disabled state enters the emergency stop state O7 (Table C.12.1).
 *
 * Context: Instance lock held.
 * Return: 0, or -EBUSY for a changed registration id while the link is
 * enabled.
 */
static int ops_set_identity(struct pon_dev *pdev,
			    const struct pon_identity *id,
			    struct netlink_ext_ack *extack)
{
	struct airoha_pon *pon = ops_pon(pdev);
	u8 reg_id[PON_PLOAM_REG_ID_LEN] = {};
	bool changed;

	if (id->reg_id_set) {
		memcpy(reg_id, id->reg_id, sizeof(reg_id));
		changed = crypto_memneq(reg_id, pon->onu.reg_id,
					sizeof(reg_id));
		if (changed && pon->ploam.link_enabled) {
			memzero_explicit(reg_id, sizeof(reg_id));
			NL_SET_ERR_MSG(extack,
				       "the registration id cannot change while the link is enabled");
			return -EBUSY;
		}
	}

	if (id->serial_set)
		airoha_pon_identity_serial_set(pon, id->serial);

	if (id->reg_id_set)
		airoha_pon_identity_reg_id_set(pon, reg_id);
	memzero_explicit(reg_id, sizeof(reg_id));

	if (id->disabled)
		airoha_pon_ploam_emergency_set(pon, true);

	return 0;
}

/**
 * ops_enable() - start or stop the ONU upstream link
 * @pdev: the net/pon device
 * @on: start the activation when true, park the link when false
 * @extack: the netlink extended ack
 *
 * Implements the enable op of struct pon_dev_ops. net/pon refuses a start
 * until the device holds a serial number, which the ONU needs to answer a
 * serial number grant.
 *
 * Context: Instance lock held. Sleeps.
 * Return: 0, or what airoha_pon_start() returns.
 */
static int ops_enable(struct pon_dev *pdev, bool on,
		      struct netlink_ext_ack *extack)
{
	struct airoha_pon *pon = ops_pon(pdev);
	int ret;

	ret = airoha_pon_start(pon, on);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the driver refused the link change");
		return ret;
	}
	return 0;
}

/**
 * ops_omci_xmit() - send one OMCI PDU to the OLT
 * @pdev: the net/pon device
 * @skb: the bare PDU, consumed whatever this returns
 *
 * Implements the omci_xmit op of struct pon_dev_ops.
 *
 * Context: Instance lock held, bottom halves disabled.
 * Return: what airoha_pon_omci_xmit() returns.
 */
static int ops_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb)
{
	return airoha_pon_omci_xmit(pdev, skb);
}

/**
 * ops_omci_verify() - check the MIC of a received OMCI PDU
 * @pdev: the net/pon device
 * @skb: the PDU, linear, ending with the 4 byte MIC
 *
 * Implements the omci_verify op of struct pon_dev_ops, for a PDU the MAC
 * passed up unchecked. See ITU-T G.9807.1 clause C.15.7.2.
 *
 * Context: Instance lock held. Sleeps.
 * Return: what airoha_pon_omci_mic_ds() returns.
 */
static int ops_omci_verify(struct pon_dev *pdev, struct sk_buff *skb)
{
	return airoha_pon_omci_mic_ds(ops_pon(pdev), skb);
}

static int ops_default_alloc_id(struct pon_dev *pdev, u16 *alloc_id)
{
	const struct airoha_pon *pon = ops_pon(pdev);

	if (pon->onu.onu_id == PON_PLOAM_ONU_ID_UNASSIGNED)
		return -ENODATA;

	*alloc_id = pon->onu.onu_id;

	return 0;
}

static const struct pon_dev_ops airoha_pon_dev_ops = {
	.enable		= ops_enable,
	.set_identity	= ops_set_identity,
	.tcont_set	= ops_tcont_set,
	.tcont_clear	= ops_tcont_clear,
	.tcont_channel	= ops_tcont_channel,
	.gem_add	= ops_gem_add,
	.gem_del	= ops_gem_del,
	.gem_encrypted	= ops_gem_encrypted,
	.gem_stats	= ops_gem_stats,
	.gem_xmit	= ops_gem_xmit,
	.pcs_link	= ops_pcs_link,
	.tc_stats	= ops_tc_stats,
	.response_time	= ops_response_time,
	.default_alloc_id = ops_default_alloc_id,
	.omci_xmit	= ops_omci_xmit,
	.omci_verify	= ops_omci_verify,
	.msk_set	= ops_msk_set,
	.bcast_key_set	= ops_bcast_key_set,
};

/**
 * airoha_pon_ops_register() - publish the PON MAC on net/pon
 * @pon: the PON MAC
 *
 * Attaches the PON PCS of the PHY to the new device, so that net/pon reads
 * the sync level and the FEC counters of the PHY and passes a change of the
 * link to ops_pcs_link(). The activation state the core starts from is
 * reported from the instance's own context, because the report needs the
 * instance lock.
 *
 * Context: Probe, after the data network device is registered. Sleeps.
 * Return: 0, -ENODEV without a data network device, or what
 * pon_dev_create() or pon_dev_pcs_attach() returns.
 */
int airoha_pon_ops_register(struct airoha_pon *pon)
{
	struct net_device *ndev = pon->netdev;
	struct pon_dev *pdev;
	int ret;

	if (!ndev)
		return -ENODEV;

	pdev = pon_dev_create(ndev, pon->dev, &airoha_pon_dev_ops,
			      &airoha_pon_dev_caps, airoha_pon_dev_mode(pon),
			      pon);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	ret = pon_dev_pcs_attach(pdev, pon->pcs);
	if (ret) {
		pon_dev_unregister(pdev);
		pon_dev_put(pdev);
		return ret;
	}

	WRITE_ONCE(pon->pdev, pdev);
	pon_work_queue(pdev, &pon->ploam.state_report);
	return 0;
}

/**
 * airoha_pon_ops_unregister() - withdraw the PON MAC from net/pon
 * @pon: the PON MAC
 *
 * net/pon stops the link on the way. The PON PCS is detached afterwards, so
 * no report of the PHY reaches the device once this returns. The device stays
 * until airoha_pon_ops_release(), for the interrupt and the data network
 * device that still name it.
 *
 * Context: Removal. Sleeps.
 */
void airoha_pon_ops_unregister(struct airoha_pon *pon)
{
	if (!pon->pdev)
		return;

	pon_dev_unregister(pon->pdev);
	pon_dev_pcs_detach(pon->pdev);
}

/**
 * airoha_pon_ops_release() - give the net/pon device back
 * @pon: the PON MAC
 *
 * Runs last, once nothing of the driver can name the device.
 *
 * Context: Removal.
 */
void airoha_pon_ops_release(struct airoha_pon *pon)
{
	struct pon_dev *pdev = pon->pdev;

	if (!pdev)
		return;

	WRITE_ONCE(pon->pdev, NULL);
	pon_dev_put(pdev);
}
