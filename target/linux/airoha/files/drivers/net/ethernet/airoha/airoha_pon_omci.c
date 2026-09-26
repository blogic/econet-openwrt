// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <crypto/utils.h>
#include <linux/bitfield.h>
#include <linux/skbuff.h>
#include <net/pon.h>

#include "airoha_pon.h"

#define OMCI_DEV_BASELINE	0x0a
#define OMCI_DEV_EXTENDED	0x0b
#define OMCI_BASELINE_LEN	48
#define OMCI_TRAILER_LEN	4
#define OMCI_CONTENT_LEN	GENMASK(10, 0)

/**
 * struct omci_hdr - the OMCI message header
 * @tc_id: the transaction correlation identifier
 * @msg_type: the message type
 * @dev_id: the device identifier, OMCI_DEV_BASELINE or OMCI_DEV_EXTENDED
 * @me_id: the managed entity identifier
 * @content_len: the message contents length in OMCI_CONTENT_LEN, extended
 *	format only; in a baseline message these bytes are the first message
 *	contents
 *
 * ITU-T G.988 Table 11.2-1 and Table 11.2-2.
 */
struct omci_hdr {
	__be16 tc_id;
	u8 msg_type;
	u8 dev_id;
	__be32 me_id;
	__be16 content_len;
} __packed;

/**
 * omci_mic_ds_len() - the length of a downstream OMCI message without its MIC
 * @hdr: the message header
 *
 * This is the OMCI_CONTENT the MIC covers, the message except its last four
 * bytes, ITU-T G.9807.1 clause C.15.7.2: 44 bytes for a baseline message,
 * the header and the stated contents for an extended one, ITU-T G.988
 * Table 11.2-2. The length field of the extended format uses 11 bits; the
 * five most significant bits are reserved, clause 11.2.5.
 *
 * Context: Any context.
 * Return: the length in bytes.
 */
static unsigned int omci_mic_ds_len(const struct omci_hdr *hdr)
{
	if (hdr->dev_id == OMCI_DEV_EXTENDED)
		return FIELD_GET(OMCI_CONTENT_LEN, ntohs(hdr->content_len)) +
		       sizeof(*hdr);

	return OMCI_BASELINE_LEN - OMCI_TRAILER_LEN;
}

/**
 * airoha_pon_omci_mic_ds() - verify the software downstream OMCI MIC
 * @pon: the PON MAC
 * @skb: the received PDU, linear, MIC trailer included
 *
 * Computes the OMCI-MIC of formula C.15-8, ITU-T G.9807.1 clause C.15.7.2,
 * with the downstream direction code under the OMCI integrity key of the
 * index in use (the key the upstream MIC uses) and compares it with
 * the last four bytes of the message. On a match the trailer is trimmed, so
 * the PDU is delivered at the length the MAC delivers the PDUs it checks
 * itself.
 *
 * Context: Process context. Sleeps.
 * Return: 0 when the MIC matches, -EBADMSG when it does not, -EINVAL for a
 * PDU too short or with an unknown device identifier, or the error of
 * airoha_pon_cmac_hash().
 */
int airoha_pon_omci_mic_ds(struct airoha_pon *pon, struct sk_buff *skb)
{
	u8 mic[OMCI_TRAILER_LEN + 1];
	struct omci_hdr *hdr;
	unsigned int msg_len;
	int ret;

	if (skb->len < sizeof(*hdr))
		return -EINVAL;

	hdr = (struct omci_hdr *)skb->data;
	if (hdr->dev_id != OMCI_DEV_BASELINE &&
	    hdr->dev_id != OMCI_DEV_EXTENDED)
		return -EINVAL;

	msg_len = omci_mic_ds_len(hdr);
	if (msg_len == 0 || msg_len + OMCI_TRAILER_LEN > skb->len)
		return -EINVAL;

	ret = airoha_pon_cmac_hash(pon, AIROHA_PON_CMAC_KEY_OMCI +
				   airoha_pon_security_omci_ik_idx_get(pon),
				   AIROHA_PON_CMAC_DIR_DS, skb->data, msg_len,
				   mic, sizeof(mic));
	if (ret)
		return ret;

	if (crypto_memneq(skb->data + msg_len, mic, OMCI_TRAILER_LEN))
		return -EBADMSG;

	skb_trim(skb, msg_len);
	return 0;
}

/**
 * airoha_pon_omci_xmit() - transmit one OMCI PDU on the OMCC GEM port
 * @pdev: the net/pon device the PDU was sent on
 * @skb: the PDU, starting at the transaction correlation id
 *
 * Consumes the skb. The PDU goes out in O5 only, as one OMCI packet on the
 * OMCC port-ID, ITU-T G.988 clause 11.2. The MAC appends the MIC, formula
 * C.15-8 of ITU-T G.9807.1 clause C.15.7.2, under the OMCI integrity key
 * index the PDU carries. The conduit puts the PDU on the channel, the queue
 * and the ring it keeps for the OMCI.
 *
 * Context: Called with bottom halves disabled, from pon_omci_xmit().
 * Return: 0 when the PDU was handed to the conduit, -EIO when it was
 * dropped, or the error of pon_conduit_xmit().
 */
int airoha_pon_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb)
{
	struct airoha_pon *pon = pdev->drv_priv;
	struct pon_tx_info info = {
		.oam = true,
	};

	if (READ_ONCE(pon->onu.state) != AIROHA_PON_STATE_O5)
		goto drop;

	info.gem_id = pon->onu.omcc;
	info.mic_index = airoha_pon_security_omci_ik_idx_get(pon) & 1;

	return pon_conduit_xmit(pdev, skb, &info);

drop:
	kfree_skb(skb);
	return -EIO;
}
