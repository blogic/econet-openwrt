// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "airoha_pon.h"
#include "airoha_pon_regs.h"

/**
 * DOC: PON MAC tables
 *
 * The indirect tables of the PON MAC: the alloc-id to T-CONT table; the GEM
 * port id table; the GEM counter table with its index; the counter clear.
 *
 * Every table command polls the table's own done bit and can time out. A
 * caller that can act on that tests it; the teardown paths call for effect,
 * because a table the hardware has stopped acknowledging is not made better
 * by giving up half way through clearing it.
 */

/**
 * tables_tcont_wait() - wait for the T-CONT table command to complete
 * @pon: the PON MAC
 * @sts: filled with the status word, which carries a read's result, or NULL
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT.
 */
static int tables_tcont_wait(struct airoha_pon *pon, u32 *sts)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout_atomic(pon->base + PON_REG_TCONT_ID_STS, val,
					val & PON_TCONT_STS_CMD_DONE,
					AIROHA_PON_POLL_US,
					AIROHA_PON_POLL_TIMEOUT_US);
	if (ret)
		return ret;

	if (sts)
		*sts = val;

	return 0;
}

/**
 * tables_tcont_write() - write one entry of the T-CONT table
 * @pon: the PON MAC
 * @index: the T-CONT index, which is the upstream channel
 * @valid: mark the entry valid
 * @alloc_id: the 14 bit alloc-id the entry answers grants for
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT.
 */
static int tables_tcont_write(struct airoha_pon *pon, int index, bool valid,
			      u16 alloc_id)
{
	u32 cfg = PON_TCONT_CFG_CMD_WRITE |
		  FIELD_PREP(PON_TCONT_CFG_INDEX, index) |
		  FIELD_PREP(PON_TCONT_CFG_ID, alloc_id);

	if (valid)
		cfg |= PON_TCONT_CFG_ID_VALID;

	writel(cfg, pon->base + PON_REG_TCONT_ID_CFG);
	return tables_tcont_wait(pon, NULL);
}

/**
 * tables_tcont_read() - read one entry of the T-CONT table
 * @pon: the PON MAC
 * @index: the T-CONT index
 * @valid: filled with the valid bit of the entry
 * @alloc_id: filled with the alloc-id of the entry
 *
 * The command field value 0 is a read, so the configuration word carries
 * only the index.
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT.
 */
static int tables_tcont_read(struct airoha_pon *pon, int index, bool *valid,
			     u16 *alloc_id)
{
	u32 sts;
	int ret;

	writel(FIELD_PREP(PON_TCONT_CFG_INDEX, index),
	       pon->base + PON_REG_TCONT_ID_CFG);

	ret = tables_tcont_wait(pon, &sts);
	if (ret)
		return ret;

	*valid = !!(sts & PON_TCONT_STS_ID_VALID);
	*alloc_id = FIELD_GET(PON_TCONT_STS_ID, sts);
	return 0;
}

/**
 * airoha_pon_tcont_table_unbind() - invalidate the T-CONT bound to an alloc-id
 * @pon: the PON MAC
 * @alloc_id: the alloc-id to release
 *
 * The freed entry is written invalid with the unassigned alloc-id, as the
 * vendor writes it.
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US per
 * entry.
 * Return: the freed T-CONT index, -ENOENT if the alloc-id was not bound, or
 * -ETIMEDOUT.
 */
int airoha_pon_tcont_table_unbind(struct airoha_pon *pon, u16 alloc_id)
{
	bool valid;
	int i, ret;
	u16 id;

	for (i = 0; i < AIROHA_PON_MAX_TCONT; i++) {
		ret = tables_tcont_read(pon, i, &valid, &id);
		if (ret)
			return ret;
		if (valid && id == alloc_id) {
			ret = tables_tcont_write(pon, i, false,
						 AIROHA_PON_ALLOC_UNASSIGNED);
			return ret ? ret : i;
		}
	}
	return -ENOENT;
}

/**
 * airoha_pon_tcont_table_bind() - bind an alloc-id to a free T-CONT
 * @pon: the PON MAC
 * @alloc_id: the alloc-id to bind
 * @want: the T-CONT index to take when it is free, or a negative value
 *
 * Drops any stale binding for the alloc-id, then takes @want or the first
 * free T-CONT. Index 0 shadows the ONU-id, so the search starts at 1.
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US per
 * entry.
 * Return: the assigned T-CONT index, -ENOSPC when every T-CONT is taken, or
 * -ETIMEDOUT.
 */
int airoha_pon_tcont_table_bind(struct airoha_pon *pon, u16 alloc_id, int want)
{
	bool valid;
	int i, ret;
	u16 id;

	airoha_pon_tcont_table_unbind(pon, alloc_id);

	if (want > 0 && want < AIROHA_PON_MAX_TCONT) {
		ret = tables_tcont_read(pon, want, &valid, &id);
		if (ret)
			return ret;
		if (!valid) {
			ret = tables_tcont_write(pon, want, true, alloc_id);
			return ret ? ret : want;
		}
	}

	for (i = 1; i < AIROHA_PON_MAX_TCONT; i++) {
		ret = tables_tcont_read(pon, i, &valid, &id);
		if (ret)
			return ret;
		if (!valid) {
			ret = tables_tcont_write(pon, i, true, alloc_id);
			return ret ? ret : i;
		}
	}
	return -ENOSPC;
}

/**
 * airoha_pon_gem_table_write() - program one entry of the GEM port id table
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @valid: create the entry when true, invalidate it when false
 * @unicast: unicast when true, broadcast/multicast when false
 * @encrypt: upstream AES encryption
 *
 * A write to GEM_PORT_CFG followed by a poll of GEM_PORT_STS. Re-writing an
 * existing entry is harmless, so there is no separate exists check.
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, -EINVAL for a GEM id above AIROHA_PON_MAX_VALID_GEM_ID, or
 * -ETIMEDOUT.
 */
int airoha_pon_gem_table_write(struct airoha_pon *pon, u16 gem_id, bool valid,
			       bool unicast, bool encrypt)
{
	u32 cfg, val;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID)
		return -EINVAL;

	cfg = PON_GEM_CFG_CMD_WRITE | FIELD_PREP(PON_GEM_CFG_PORT_ID, gem_id);
	if (valid)
		cfg |= PON_GEM_CFG_VALID;
	if (unicast)
		cfg |= PON_GEM_CFG_UNICAST;
	if (encrypt)
		cfg |= PON_GEM_CFG_US_ENCRYPT;

	writel(cfg, pon->base + PON_REG_GEM_PORT_CFG);

	return readl_poll_timeout_atomic(pon->base + PON_REG_GEM_PORT_STS, val,
					 val & PON_GEM_STS_CMD_DONE,
					 AIROHA_PON_POLL_US,
					 AIROHA_PON_POLL_TIMEOUT_US);
}

/**
 * airoha_pon_counter_clear() - clear the normal or the error counters
 * @pon: the PON MAC
 * @errors: clear the error counters when true, the normal ones when false
 *
 * The TC layer latches are folded into their totals before the clear and
 * rebased after it, so the totals do not go back.
 *
 * Context: Instance lock held.
 */
void airoha_pon_counter_clear(struct airoha_pon *pon, bool errors)
{
	u32 bit = errors ? PON_CNT_CLR_ERROR : PON_CNT_CLR_NORMAL;

	airoha_pon_tc_fold(pon);
	airoha_pon_rmw(pon, PON_REG_CNT_CLR, bit, bit);
	airoha_pon_tc_rebase(pon);
}

/**
 * airoha_pon_gem_table_mib_idx_write() - write one GEM MIB index table entry
 * @pon: the PON MAC
 * @addr: the table address
 * @data: the index value
 *
 * Context: Any context; busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, or -ETIMEDOUT.
 */
int airoha_pon_gem_table_mib_idx_write(struct airoha_pon *pon, u16 addr,
				       u16 data)
{
	u32 val;

	writel(PON_GPIDX_CMD_WRITE | FIELD_PREP(PON_GPIDX_ADDR, addr) |
	       FIELD_PREP(PON_GPIDX_WDATA, data),
	       pon->base + PON_REG_GPIDX_TBL_CTRL);

	return readl_poll_timeout_atomic(pon->base + PON_REG_GPIDX_TBL_STS, val,
					 val & PON_GPIDX_CMD_DONE,
					 AIROHA_PON_POLL_US,
					 AIROHA_PON_POLL_TIMEOUT_US);
}

/**
 * airoha_pon_gem_table_mib_read() - read one GEM port counter
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @type: the counter type the MIB table takes
 * @clear: read-and-clear when true
 * @val: filled with the 64-bit counter
 *
 * Context: Instance lock held, because the read-and-clear setting is shared;
 * busy-waits up to AIROHA_PON_POLL_TIMEOUT_US.
 * Return: 0, -EINVAL for a GEM id above AIROHA_PON_MAX_VALID_GEM_ID, or
 * -ETIMEDOUT.
 */
int airoha_pon_gem_table_mib_read(struct airoha_pon *pon, u16 gem_id, u8 type,
				  bool clear, u64 *val)
{
	u32 sts;
	int ret;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID)
		return -EINVAL;

	airoha_pon_rmw(pon, PON_REG_MIB_TBL_CONFIG, PON_MIB_TBL_RD_CLR,
		       clear ? PON_MIB_TBL_RD_CLR : 0);

	writel(FIELD_PREP(PON_MIB_TYPE, type) |
	       FIELD_PREP(PON_MIB_GPID, gem_id),
	       pon->base + PON_REG_MIB_CTRL_STS);

	ret = readl_poll_timeout_atomic(pon->base + PON_REG_MIB_CTRL_STS, sts,
					sts & PON_MIB_CMD_DONE,
					AIROHA_PON_POLL_US,
					AIROHA_PON_POLL_TIMEOUT_US);
	if (ret)
		return ret;

	*val = (u64)readl(pon->base + PON_REG_MIB_RDATA_H32) << 32;
	*val += readl(pon->base + PON_REG_MIB_RDATA_L32);

	return 0;
}

/**
 * airoha_pon_mib_counter_type_set() - select the GEM MIB counter frame type
 * @pon: the PON MAC
 * @ethernet: count Ethernet frames when true, GEM frames when false
 */
void airoha_pon_mib_counter_type_set(struct airoha_pon *pon, bool ethernet)
{
	airoha_pon_rmw(pon, PON_REG_MIB_CTRL, PON_MIB_CTRL_FRAME_TYPE,
		       ethernet ? PON_MIB_CTRL_FRAME_TYPE : 0);
}

/**
 * airoha_pon_tx_fcs_tbl_init() - start the transmit FCS table initialization
 * @pon: the PON MAC
 *
 * Sets the start bit and does not wait for the done bit, as the vendor does
 * after it releases a T-CONT.
 *
 * Context: Instance lock held.
 */
void airoha_pon_tx_fcs_tbl_init(struct airoha_pon *pon)
{
	airoha_pon_rmw(pon, PON_REG_G_TX_FCS_TBL_INIT,
		       PON_G_TX_FCS_TBL_INIT_START,
		       PON_G_TX_FCS_TBL_INIT_START);
}
