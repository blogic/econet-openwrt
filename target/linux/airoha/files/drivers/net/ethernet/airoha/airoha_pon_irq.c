// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * The interrupt registers of the PON MAC, the error status detail and the
 * PLOAM message FIFOs.
 */

#include <linux/bitfield.h>
#include <linux/io.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

/**
 * airoha_pon_int_enable_get() - read the interrupt enable mask
 * @pon: the PON MAC
 *
 * Context: Any context, hard interrupt included.
 * Return: the enable mask.
 */
u32 airoha_pon_int_enable_get(struct airoha_pon *pon)
{
	return readl(pon->base + PON_REG_INT_ENABLE);
}

/**
 * airoha_pon_int_enable_set() - write the interrupt enable mask
 * @pon: the PON MAC
 * @enable: the new enable mask, PON_INT_* bits
 *
 * Context: Any context.
 */
void airoha_pon_int_enable_set(struct airoha_pon *pon, u32 enable)
{
	writel(enable, pon->base + PON_REG_INT_ENABLE);
}

/**
 * airoha_pon_int_status_ack() - read the enabled interrupt status and clear it
 * @pon: the PON MAC
 * @enable: the interrupt enable mask
 *
 * Reads the interrupt status, masks it to the enabled bits and clears those
 * bits (the status register is write-1-to-clear).
 *
 * Context: Hard interrupt, from the MAC interrupt handler.
 * Return: the enabled and now-cleared status bits.
 */
u32 airoha_pon_int_status_ack(struct airoha_pon *pon, u32 enable)
{
	u32 status;

	status = readl(pon->base + PON_REG_INT_STATUS) & enable;
	writel(status, pon->base + PON_REG_INT_STATUS);

	return status;
}

/**
 * airoha_pon_int_status_clear() - clear interrupt status bits
 * @pon: the PON MAC
 * @bits: the status bits to clear (the register is write-1-to-clear)
 *
 * Context: Any context.
 */
void airoha_pon_int_status_clear(struct airoha_pon *pon, u32 bits)
{
	writel(bits, pon->base + PON_REG_INT_STATUS);
}

/**
 * err_status_ack() - read one error status detail register and clear it
 * @pon: the PON MAC
 * @reg: the register offset
 *
 * Clears the bits it read and no other (the register is write-1-to-clear).
 *
 * Return: the bits read.
 */
static u32 err_status_ack(struct airoha_pon *pon, u32 reg)
{
	u32 status = readl(pon->base + reg);

	writel(status, pon->base + reg);

	return status;
}

/**
 * airoha_pon_err_status_ack() - read and clear the error status detail
 * @pon: the PON MAC
 *
 * Clears the FIFO, transmit, receive and bandwidth-map check status, each
 * with the bits read from it, so a bit set after the read waits for the
 * next interrupt.
 *
 * Context: Hard interrupt, from the MAC interrupt handler.
 * Return: the transmit error status word, which the engine acts on.
 */
u32 airoha_pon_err_status_ack(struct airoha_pon *pon)
{
	u32 tx;

	err_status_ack(pon, PON_REG_FIFO_ERR_STS);
	tx = err_status_ack(pon, PON_REG_TX_ERR_STS);
	err_status_ack(pon, PON_REG_RX_ERR_STS);
	err_status_ack(pon, PON_REG_DBG_BWM_CHK_STS);

	return tx;
}

/**
 * airoha_pon_ploam_recv_overrun() - take the overrun flag of the downstream
 *				     PLOAM FIFO
 * @pon: the PON MAC
 *
 * The MAC sets the flag when it drops a message for lack of room in the
 * FIFO. The flag is write-1-to-clear; the fill level beside it is read only.
 *
 * Context: With the net/pon instance lock held.
 * Return: true when the flag was set; it is clear afterward.
 */
bool airoha_pon_ploam_recv_overrun(struct airoha_pon *pon)
{
	u32 sts = readl(pon->base + PON_REG_PLOAMD_FIFO_STS);

	if (!(sts & PON_PLOAMD_FIFO_OVRN))
		return false;

	writel(PON_PLOAMD_FIFO_OVRN, pon->base + PON_REG_PLOAMD_FIFO_STS);

	return true;
}

/**
 * airoha_pon_ploam_recv() - read one downstream PLOAM message from the FIFO
 * @pon: the PON MAC
 * @msg: buffer for @nwords message words, filled in wire byte order
 * @nwords: the message length in words
 *
 * Context: With the net/pon instance lock held.
 * Return: the FIFO depth in words (0 when empty; a message was read only
 * when the depth is at least @nwords), or -ENODATA if the FIFO holds less
 * than one message.
 */
int airoha_pon_ploam_recv(struct airoha_pon *pon, __be32 *msg,
			  unsigned int nwords)
{
	unsigned int used, i;

	used = FIELD_GET(PON_PLOAMD_FIFO_USED,
			 readl(pon->base + PON_REG_PLOAMD_FIFO_STS));
	if (used == 0)
		return 0;
	if (used < nwords)
		return -ENODATA;

	for (i = 0; i < nwords; i++)
		msg[i] = cpu_to_be32(readl(pon->base + PON_REG_PLOAMD_RDATA));

	return used;
}

/**
 * airoha_pon_ploam_send() - write one upstream PLOAM message to the FIFO
 * @pon: the PON MAC
 * @msg: the message words, in wire byte order
 * @nwords: the message length in words
 *
 * The MAC sends a message only once the FIFO holds all of it, and a message
 * takes PON_PLOAMU_FIFO_MSG_WORDS entries of the FIFO, the integrity check
 * included. A FIFO with less room takes none of the words.
 *
 * Context: With the net/pon instance lock held, which keeps the words of
 * two messages apart.
 * Return: 0, or -ENOSPC when the FIFO has no room for one message.
 */
int airoha_pon_ploam_send(struct airoha_pon *pon, const __be32 *msg,
			  unsigned int nwords)
{
	unsigned int avail, i;

	avail = FIELD_GET(PON_PLOAMU_FIFO_AVAIL,
			  readl(pon->base + PON_REG_PLOAMU_FIFO_STS));
	if (avail < PON_PLOAMU_FIFO_MSG_WORDS)
		return -ENOSPC;

	for (i = 0; i < nwords; i++)
		writel(be32_to_cpu(msg[i]), pon->base + PON_REG_PLOAMU_WDATA);

	return 0;
}
