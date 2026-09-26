// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * The key hardware of the PON MAC: the key slots, the integrity key index
 * switch, the key derivation engine, the data key valid bits and the CMAC
 * hash unit.
 */

#include <kunit/static_stub.h>
#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/unaligned.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

static const u16 aes_key_slot_off[] = {
	[AIROHA_PON_KEY_AES_UC0]	= PON_REG_KEY_AES_UC0,
	[AIROHA_PON_KEY_AES_UC1]	= PON_REG_KEY_AES_UC1,
	[AIROHA_PON_KEY_AES_BC0]	= PON_REG_KEY_AES_BC0,
	[AIROHA_PON_KEY_AES_BC1]	= PON_REG_KEY_AES_BC1,
	[AIROHA_PON_KEY_PLOAM_IK0]	= PON_REG_KEY_PLOAM_IK0,
	[AIROHA_PON_KEY_PLOAM_IK1]	= PON_REG_KEY_PLOAM_IK1,
	[AIROHA_PON_KEY_OMCI_IK0]	= PON_REG_KEY_OMCI_IK0,
	[AIROHA_PON_KEY_OMCI_IK1]	= PON_REG_KEY_OMCI_IK1,
	[AIROHA_PON_KEY_KEK0]		= PON_REG_KEY_KEK0,
	[AIROHA_PON_KEY_KEK1]		= PON_REG_KEY_KEK1,
	[AIROHA_PON_KEY_MSK]		= PON_REG_KEY_MSK,
};

/**
 * airoha_pon_key_write() - write or clear one 128-bit key slot
 * @pon: the PON MAC
 * @slot: an enum airoha_pon_key_slot value
 * @key: the 16 key bytes, or NULL to clear the slot
 *
 * Each key slot holds four words. The 16 key bytes are written last word
 * first, each word packed most significant byte first.
 *
 * Context: Any context.
 * Return: 0, or -EINVAL for an unknown slot.
 */
int airoha_pon_key_write(struct airoha_pon *pon, int slot, const u8 *key)
{
	unsigned int word;
	u32 val;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_key_write, pon, slot, key);

	if (slot < 0 || slot >= ARRAY_SIZE(aes_key_slot_off))
		return -EINVAL;

	for (word = 0; word < 4; word++) {
		val = key ? get_unaligned_be32(&key[12 - 4 * word]) : 0;
		writel(val, pon->base + aes_key_slot_off[slot] + 4 * word);
	}

	return 0;
}

/**
 * airoha_pon_key_index_set() - request an integrity key index switch
 * @pon: the PON MAC
 * @omci: switch the OMCI integrity key when true, the PLOAM one when false
 * @index: the key index, 0 or 1
 *
 * Sets the index and its enable bit in SW_SET_KIDX and leaves the other
 * integrity key's fields as they are. The switch between the key groups
 * follows ITU-T G.9807.1 clause C.15.8.
 *
 * Context: Any context.
 */
void airoha_pon_key_index_set(struct airoha_pon *pon, bool omci, u8 index)
{
	u32 val;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_key_index_set, pon, omci, index);

	val = readl(pon->base + PON_REG_SW_SET_KIDX);
	if (omci) {
		val &= ~PON_KIDX_OIK_IDX;
		if (index)
			val |= PON_KIDX_OIK_IDX;
		val |= PON_KIDX_OIK_EN;
	} else {
		val &= ~PON_KIDX_PIK_IDX;
		if (index)
			val |= PON_KIDX_PIK_IDX;
		val |= PON_KIDX_PIK_EN;
	}
	writel(val, pon->base + PON_REG_SW_SET_KIDX);
}

/**
 * airoha_pon_key_index_get() - read the integrity key index the MAC uses
 * @pon: the PON MAC
 * @omci: the OMCI integrity key when true, the PLOAM one when false
 *
 * Context: Any context.
 * Return: the index, 0 or 1.
 */
u8 airoha_pon_key_index_get(struct airoha_pon *pon, bool omci)
{
	u32 val;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_key_index_get, pon, omci);

	val = readl(pon->base + PON_REG_CUR_KIDX);
	return !!(val & (omci ? PON_CUR_KIDX_OMCI : PON_CUR_KIDX_PLOAM));
}

/**
 * airoha_pon_keygen_run() - run one hardware key derivation
 * @pon: the PON MAC
 * @cmd: the derivation to start, an AIROHA_PON_KEYGEN_* value
 *
 * Clears the calculation-done interrupt status, starts the derivation and
 * waits for it to complete. The engine computes the AES-CMAC formulas C.15-2
 * to C.15-6 of ITU-T G.9807.1 clauses C.15.3.2 and C.15.3.3 from the key and
 * identity registers.
 *
 * Context: Any context. Busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT if the calculation does not finish.
 */
int airoha_pon_keygen_run(struct airoha_pon *pon, u32 cmd)
{
	u32 val;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_keygen_run, pon, cmd);

	writel(PON_INT_KEY_CAL_DONE, pon->base + PON_REG_INT_STATUS);
	writel(cmd, pon->base + PON_REG_KEY_GEN);

	ret = readl_poll_timeout_atomic(pon->base + PON_REG_INT_STATUS, val,
					val & PON_INT_KEY_CAL_DONE,
					AIROHA_PON_POLL_US,
					AIROHA_PON_POLL_TIMEOUT_US);
	if (ret)
		return ret;

	writel(PON_INT_KEY_CAL_DONE, pon->base + PON_REG_INT_STATUS);

	return 0;
}

/**
 * airoha_pon_keygen_read() - read one hardware key derivation output
 * @pon: the PON MAC
 * @out: an AIROHA_PON_KEY_OUT_* value
 * @key: filled with sixteen bytes, highest register first
 *
 * Both outputs are laid out most significant byte first, the order the key
 * slots take.
 *
 * Context: Any context.
 * Return: 0, or -EINVAL for an unknown output.
 */
int airoha_pon_keygen_read(struct airoha_pon *pon, int out, u8 *key)
{
	unsigned int word;
	u32 off;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_keygen_read, pon, out, key);

	switch (out) {
	case AIROHA_PON_KEY_OUT_REG_MSK:
		off = PON_REG_REGMSK_0;
		break;
	case AIROHA_PON_KEY_OUT_HW:
		off = PON_REG_HW_GENK_0;
		break;
	default:
		return -EINVAL;
	}

	for (word = 0; word < 4; word++)
		put_unaligned_be32(readl(pon->base + off + 4 * (3 - word)),
				   key + 4 * word);

	return 0;
}

/**
 * airoha_pon_rx_key_valid() - mark one receive data key slot valid or invalid
 * @pon: the PON MAC
 * @slot: one of the four AES data key slots
 * @valid: valid when true
 *
 * Sets or clears the valid to receive bit of the slot in DS_AES_KEY_VLD,
 * the receive side of the key validity of ITU-T G.9807.1 clause C.15.5.3.1.
 *
 * Context: Any context.
 * Return: 0, or -EINVAL for a slot that is not an AES data key.
 */
int airoha_pon_rx_key_valid(struct airoha_pon *pon, int slot, bool valid)
{
	u32 val;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_rx_key_valid, pon, slot, valid);

	if (slot < AIROHA_PON_KEY_AES_UC0 || slot > AIROHA_PON_KEY_AES_BC1)
		return -EINVAL;

	val = readl(pon->base + PON_REG_DS_AES_KEY_VLD);
	val &= ~BIT(slot);
	if (valid)
		val |= BIT(slot);
	writel(val, pon->base + PON_REG_DS_AES_KEY_VLD);

	return 0;
}

/**
 * airoha_pon_rx_keys_valid() - whether a receive data key of one kind is valid
 * @pon: the PON MAC
 * @broadcast: the broadcast keys when true, the unicast keys when false
 *
 * Reads the valid to receive bits of the two slots of the kind in
 * DS_AES_KEY_VLD.
 *
 * Context: Any context.
 * Return: true when the MAC holds at least one valid key of the kind.
 */
bool airoha_pon_rx_keys_valid(struct airoha_pon *pon, bool broadcast)
{
	u32 slots = BIT(AIROHA_PON_KEY_AES_UC0) | BIT(AIROHA_PON_KEY_AES_UC1);

	if (broadcast)
		slots = BIT(AIROHA_PON_KEY_AES_BC0) |
			BIT(AIROHA_PON_KEY_AES_BC1);

	return readl(pon->base + PON_REG_DS_AES_KEY_VLD) & slots;
}

/**
 * airoha_pon_tx_key_set() - select and validate the transmit data key
 * @pon: the PON MAC
 * @second: use key index 1 when true, index 0 when false
 * @valid: mark the key valid when true
 *
 * Writes the index first, then the valid bit. Then waits for the key switch
 * to complete. With @valid set, the key becomes valid to transmit, as ITU-T
 * G.9807.1 clause C.15.5.3.3 requires for the Key Ack state KN3.
 *
 * A switch that does not complete is not reported: the caller has no
 * recovery for it and the hardware retries on the next grant.
 *
 * Context: Any context. Busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 */
void airoha_pon_tx_key_set(struct airoha_pon *pon, bool second, bool valid)
{
	u32 val;

	writel(PON_INT_US_KEY_SWITCH_DONE, pon->base + PON_REG_INT_STATUS);

	val = readl(pon->base + PON_REG_US_AES_KEY_CTRL);
	val &= ~PON_TX_KEY_IDX;
	if (second)
		val |= PON_TX_KEY_IDX;
	writel(val, pon->base + PON_REG_US_AES_KEY_CTRL);

	val &= ~PON_TX_KEY_VALID;
	if (valid)
		val |= PON_TX_KEY_VALID;
	writel(val, pon->base + PON_REG_US_AES_KEY_CTRL);

	if (!readl_poll_timeout_atomic(pon->base + PON_REG_INT_STATUS, val,
				       val & PON_INT_US_KEY_SWITCH_DONE,
				       AIROHA_PON_POLL_US,
				       AIROHA_PON_POLL_TIMEOUT_US))
		writel(PON_INT_US_KEY_SWITCH_DONE,
		       pon->base + PON_REG_INT_STATUS);
}

/**
 * airoha_pon_tx_key_invalidate() - mark the transmit data key invalid
 * @pon: the PON MAC
 *
 * Clears the valid bit in US_AES_KEY_CTRL and leaves the key index as it
 * is.
 *
 * Context: Any context.
 */
void airoha_pon_tx_key_invalidate(struct airoha_pon *pon)
{
	u32 val;

	KUNIT_STATIC_STUB_REDIRECT(airoha_pon_tx_key_invalidate, pon);

	val = readl(pon->base + PON_REG_US_AES_KEY_CTRL);
	val &= ~PON_TX_KEY_VALID;
	writel(val, pon->base + PON_REG_US_AES_KEY_CTRL);
}

/**
 * airoha_pon_us_aes_seq_14b_set() - select the upstream AES sequence width
 * @pon: the PON MAC
 * @enable: 14-bit sequence numbers when true, 128-bit when false
 *
 * The 14-bit mode increments only the 14-bit intra-frame counter of the
 * initial counter block from one 16-byte block of an upstream FS burst to
 * the next. The 128-bit mode increments the whole counter block, as ITU-T
 * G.9807.1 clause C.15.4.1 asks; airoha_pon_mac_init() selects it.
 *
 * Context: Any context.
 */
void airoha_pon_us_aes_seq_14b_set(struct airoha_pon *pon, bool enable)
{
	u32 val;

	val = readl(pon->base + PON_REG_CAP);
	val &= ~PON_CAP_US_AES_SEQ_14B;
	if (enable)
		val |= PON_CAP_US_AES_SEQ_14B;
	writel(val, pon->base + PON_REG_CAP);
}

/**
 * aes_cmac_run() - run one AES-CMAC calculation on a CMAC hash unit
 * @pon: the PON MAC
 * @unit: the hash unit, 0 or 1
 * @key_idx: the key the unit hashes under, an AIROHA_PON_CMAC_KEY_* base
 *	plus the key index
 * @dir: the direction code the unit puts before the message, an
 *	AIROHA_PON_CMAC_DIR_* value
 * @msg_phys: the DMA address of the message
 * @msg_len: the message length in bytes
 * @result_phys: the DMA address of the result buffer
 * @result_vir: the CPU address of the result buffer
 * @result_len: the result length in bytes, one more than the hash
 *
 * The unit computes the AES-CMAC of ITU-T G.9807.1 clause C.15.3.1. A
 * direction code of 1 or 2 is the Cdir of formulas C.15-7 and C.15-8
 * (clauses C.15.6.2 and C.15.7.2); 0 hashes the message as it is. The
 * engine marks the last result byte once the result write has landed.
 *
 * Context: Process context. Sleeps.
 * Return: 0, -EINVAL on a bad argument, or -ETIMEDOUT if the hash or the
 * result write does not complete.
 */
static int aes_cmac_run(struct airoha_pon *pon, unsigned int unit,
			u8 key_idx, u8 dir, dma_addr_t msg_phys,
			u32 msg_len, dma_addr_t result_phys,
			const u8 *result_vir, u32 result_len)
{
	void __iomem *base;
	u32 val;
	u8 done;
	int ret;

	if (unit > 1 || msg_len == 0 || result_len == 0)
		return -EINVAL;

	base = pon->base + PON_REG_CMAC_BASE(unit);

	val = readl(base + PON_CMAC_ENCINFO);
	val &= ~(PON_CMAC_ENCKIDX | PON_CMAC_ENCDIC);
	val |= FIELD_PREP(PON_CMAC_ENCKIDX, key_idx);
	val |= FIELD_PREP(PON_CMAC_ENCDIC, dir);
	writel(val, base + PON_CMAC_ENCINFO);

	writel(FIELD_PREP(PON_CMAC_MDTLEN, msg_len) |
	       FIELD_PREP(PON_CMAC_RDTLEN, result_len), base + PON_CMAC_ENCLEN);
	writel(msg_phys, base + PON_CMAC_MADDR);
	writel(result_phys, base + PON_CMAC_RADDR);

	writel(PON_INT_CMAC_DONE(unit), pon->base + PON_REG_INT_STATUS);

	val = readl(base + PON_CMAC_ENCSTART);
	val |= PON_CMAC_START;
	writel(val, base + PON_CMAC_ENCSTART);

	ret = readl_poll_timeout(pon->base + PON_REG_INT_STATUS, val,
				 val & PON_INT_CMAC_DONE(unit),
				 AIROHA_PON_POLL_US,
				 AIROHA_PON_POLL_TIMEOUT_US);
	if (ret)
		return ret;

	writel(PON_INT_CMAC_DONE(unit), pon->base + PON_REG_INT_STATUS);

	return read_poll_timeout(READ_ONCE, done, done == 1,
				 AIROHA_PON_POLL_US, AIROHA_PON_POLL_TIMEOUT_US,
				 false, result_vir[result_len - 1]);
}

/**
 * airoha_pon_cmac_init() - allocate the OMCI CMAC engine's buffers
 * @pon: the PON MAC
 *
 * The buffers are device-managed and go with the device.
 *
 * Context: Process context. Sleeps.
 * Return: 0, or -ENOMEM.
 */
int airoha_pon_cmac_init(struct airoha_pon *pon)
{
	struct airoha_pon_cmac *cmac = &pon->cmac;

	mutex_init(&cmac->lock);

	cmac->msg = dmam_alloc_coherent(pon->dev, AIROHA_PON_CMAC_MSG_MAX,
					&cmac->msg_phys, GFP_KERNEL);
	if (!cmac->msg)
		return -ENOMEM;

	cmac->result = dmam_alloc_coherent(pon->dev, AIROHA_PON_CMAC_RESULT_MAX,
					   &cmac->result_phys, GFP_KERNEL);
	if (!cmac->result)
		return -ENOMEM;

	return 0;
}

/**
 * airoha_pon_cmac_hash() - hash a message with the OMCI CMAC engine
 * @pon: the PON MAC
 * @key_idx: the CMAC key index
 * @dir: the pad direction (the Cdir of ITU-T G.9807.1 clause C.15.7.2) or
 *	AIROHA_PON_CMAC_DIR_NORMAL for none
 * @msg: the message
 * @msg_len: the message length, at most AIROHA_PON_CMAC_MSG_MAX
 * @result: the result buffer
 * @result_len: the result length, at most AIROHA_PON_CMAC_RESULT_MAX; the
 *	last byte is the engine's completion mark, not part of the hash
 *
 * Runs unit 0 on the engine's own buffers, one caller at a time.
 *
 * Context: Process context. Sleeps; takes @pon->cmac.lock.
 * Return: 0, -EINVAL on a bad argument, -EMSGSIZE for a message or a result
 * the buffers cannot hold, or -ETIMEDOUT if the hash or the result write
 * does not complete.
 */
int airoha_pon_cmac_hash(struct airoha_pon *pon, u8 key_idx, u8 dir,
			 const u8 *msg, u32 msg_len, u8 *result, u32 result_len)
{
	struct airoha_pon_cmac *cmac = &pon->cmac;
	int ret;

	if (!msg_len || !result_len)
		return -EINVAL;
	if (msg_len > AIROHA_PON_CMAC_MSG_MAX ||
	    result_len > AIROHA_PON_CMAC_RESULT_MAX)
		return -EMSGSIZE;

	mutex_lock(&cmac->lock);

	memcpy(cmac->msg, msg, msg_len);
	memset(cmac->result, 0, result_len);

	ret = aes_cmac_run(pon, 0, key_idx, dir, cmac->msg_phys, msg_len,
			   cmac->result_phys, cmac->result, result_len);
	if (!ret)
		memcpy(result, cmac->result, result_len);
	memzero_explicit(cmac->msg, msg_len);

	mutex_unlock(&cmac->lock);

	return ret;
}
