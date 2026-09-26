// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * T-CONT and GEM port bookkeeping: the flow, the tables, the
 * active channel count and the idle GEM threshold.
 */

#include <linux/array_size.h>
#include <linux/delay.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

#include "airoha_pon.h"

#define GEM_TCONT_QUIESCE_US	1000
#define GEM_DEFAULT_CHANNEL	0

/**
 * struct gem_idle_threshold - one step of the idle GEM threshold ladder
 * @max_channels: the largest active T-CONT channel count the step covers
 * @threshold: the idle GEM threshold the MAC takes for that count
 *
 * The values are the vendor's XGS-PON set, CONFIG_IDLEGEMTHRESHOLD_XGSTYPE0
 * to CONFIG_IDLEGEMTHRESHOLD_XGSTYPE4.
 */
struct gem_idle_threshold {
	unsigned int max_channels;
	u16 threshold;
};

static const struct gem_idle_threshold gem_idle_thresholds[] = {
	{ .max_channels = 2,			.threshold = 0x34 },
	{ .max_channels = 8,			.threshold = 0x5e },
	{ .max_channels = 16,			.threshold = 0xbc },
	{ .max_channels = 24,			.threshold = 0x119 },
	{ .max_channels = AIROHA_PON_MAX_TCONT,	.threshold = 0x176 },
};

/**
 * gem_idle_threshold_pick() - the idle GEM threshold for a channel count
 * @channels: the number of active T-CONT channels
 *
 * Return: the threshold of the first step that covers @channels, or that of
 * the last step.
 */
static u16 gem_idle_threshold_pick(unsigned int channels)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(gem_idle_thresholds) - 1; i++)
		if (channels <= gem_idle_thresholds[i].max_channels)
			break;

	return gem_idle_thresholds[i].threshold;
}

/**
 * gem_idle_threshold_update() - follow the active channel count
 * @pon: the PON MAC
 *
 * Programs the idle GEM threshold that the active T-CONT channel count
 * picks. Skips the register write when the value does not change.
 *
 * Context: Instance lock held.
 */
static void gem_idle_threshold_update(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	u16 thld;

	thld = gem_idle_threshold_pick(tables->active_channels);
	if (thld == tables->idle_threshold)
		return;

	airoha_pon_idle_gem_threshold_set(pon, thld);
	tables->idle_threshold = thld;
}

/**
 * gem_lookup() - the entry of one GEM port
 * @tables: the GEM and T-CONT tables
 * @gem_id: the GEM port id
 *
 * Return: the entry, or NULL when the table does not hold that GEM port.
 */
static struct airoha_pon_gem_info *
gem_lookup(struct airoha_pon_gem_tables *tables, u16 gem_id)
{
	return xa_load(&tables->gem_port, gem_id);
}

/**
 * gem_entry_write() - program the hardware entry of one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @unicast: unicast when true, broadcast/multicast when false
 * @encrypt: upstream AES encryption
 *
 * A MAC held in reset takes no table command. The entry is then left to
 * airoha_pon_gem_tables_restore(), which writes it at the release.
 *
 * Context: Instance lock held.
 * Return: 0, or what airoha_pon_gem_table_write() returns.
 */
static int gem_entry_write(struct airoha_pon *pon, u16 gem_id, bool unicast,
			   bool encrypt)
{
	if (airoha_pon_mac_held(pon)) {
		pon->gem.stale = true;
		return 0;
	}

	return airoha_pon_gem_table_write(pon, gem_id, true, unicast, encrypt);
}

/**
 * airoha_pon_gem_info_find() - the hardware state of one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 *
 * Context: Instance lock held, which keeps the entry alive.
 * Return: the entry, or NULL when the table does not hold that GEM port.
 */
struct airoha_pon_gem_info *airoha_pon_gem_info_find(struct airoha_pon *pon,
						     u16 gem_id)
{
	return gem_lookup(&pon->gem, gem_id);
}

/**
 * airoha_pon_gem_tx_get() - what the transmit path needs of one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @tx: filled with the channel, the T-CONT index and the OMCC flag
 *
 * Context: Any context; the entry is read under RCU, so the transmit path
 * needs no lock.
 * Return: 0, or -ENOENT when the table does not hold that GEM port.
 */
int airoha_pon_gem_tx_get(struct airoha_pon *pon, u16 gem_id,
			  struct airoha_pon_gem_tx *tx)
{
	struct airoha_pon_gem_info *info;
	int ret = -ENOENT;

	rcu_read_lock();
	info = xa_load(&pon->gem.gem_port, gem_id);
	if (info) {
		tx->tcont_index = READ_ONCE(info->tcont_index);
		tx->channel = READ_ONCE(info->channel);
		tx->omcc = info->omcc;
		ret = 0;
	}
	rcu_read_unlock();

	return ret;
}

/**
 * tcont_channel_last() - the channel an alloc-id held before
 * @tables: the GEM and T-CONT tables
 * @alloc_id: the alloc-id to look for
 *
 * Channel 0 belongs to the default alloc-id, so the search starts at 1.
 *
 * Return: the channel, or -ENOENT when the alloc-id held none.
 */
static int tcont_channel_last(struct airoha_pon_gem_tables *tables,
			      u16 alloc_id)
{
	unsigned int i;

	for (i = 1; i < AIROHA_PON_MAX_TCONT; i++)
		if (tables->alloc_last[i] == alloc_id)
			return i;

	return -ENOENT;
}

/**
 * gem_tcont_follows() - test whether a GEM port follows the channel of an
 * alloc-id
 * @info: the GEM port
 * @alloc_id: the alloc-id
 *
 * The OMCC GEM port stays on the channel of the default alloc-id; a
 * downstream only GEM port keeps the multicast channel.
 *
 * Return: true when @info rides @alloc_id and takes its channel.
 */
static bool gem_tcont_follows(const struct airoha_pon_gem_info *info,
			      u16 alloc_id)
{
	return !info->omcc && info->alloc_id == alloc_id &&
	       info->channel != AIROHA_PON_MULTICAST_CHANNEL;
}

/**
 * tcont_gems_unbind() - take the GEM ports of an alloc-id off its channel
 * @tables: the GEM and T-CONT tables
 * @alloc_id: the alloc-id the OLT withdrew
 *
 * The GEM port table has no channel field; the channel alone picks the
 * T-CONT, so a GEM port left on the channel would transmit in the grants of
 * the next alloc-id bound to it.
 *
 * Context: Instance lock held.
 */
static void tcont_gems_unbind(struct airoha_pon_gem_tables *tables,
			      u16 alloc_id)
{
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;

	xa_for_each(&tables->gem_port, gem_id, info)
		if (gem_tcont_follows(info, alloc_id))
			WRITE_ONCE(info->channel, AIROHA_PON_UNKNOWN_CHANNEL);
}

/**
 * tcont_gems_bind() - put the GEM ports of an alloc-id on its channel
 * @pon: the PON MAC
 * @alloc_id: the alloc-id the OLT assigned
 * @channel: the hardware channel bound to @alloc_id
 *
 * The GEM ports that ride @alloc_id take @channel and their encryption.
 *
 * Context: Instance lock held.
 */
static void tcont_gems_bind(struct airoha_pon *pon, u16 alloc_id, u8 channel)
{
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;

	xa_for_each(&pon->gem.gem_port, gem_id, info) {
		if (!gem_tcont_follows(info, alloc_id))
			continue;

		WRITE_ONCE(info->channel, channel);
		airoha_pon_gem_encrypt_set(pon, info->port_id, info->encrypt);
	}
}

/**
 * airoha_pon_onu_assigned() - take the ONU-id and its OMCC GEM port
 * @pon: the PON MAC
 * @onu_id: the ONU-id the OLT assigned, which is also the default alloc-id
 *	    and the OMCC GEM port id
 *
 * The default alloc-id takes channel 0, the one channel active from now on.
 * The OMCC GEM port rides it. So do the GEM ports of the default alloc-id,
 * with their encryption. See ITU-T G.9807.1 clauses C.6.1.5.7 and C.6.1.5.8
 * and Tables C.6.5 and C.6.6.
 *
 * Context: Instance lock held. Sleeps.
 */
void airoha_pon_onu_assigned(struct airoha_pon *pon, u16 onu_id)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;

	WRITE_ONCE(tables->alloc_id[GEM_DEFAULT_CHANNEL], onu_id);
	tcont_gems_bind(pon, onu_id, GEM_DEFAULT_CHANNEL);
	tables->active_channels = 1;
	gem_idle_threshold_update(pon);
	airoha_pon_gem_add(pon, onu_id, GEM_DEFAULT_CHANNEL, true, onu_id,
			   true);
}

/**
 * airoha_pon_tcont_add() - bind an alloc-id to a hardware channel
 * @pon: the PON MAC
 * @alloc_id: the alloc-id the OLT assigned
 *
 * Handles the XGEM-encapsulated payload type of Assign_Alloc-ID for an
 * assignable alloc-id. An alloc-id the OLT assigns again after a new
 * activation gets the channel it had, when that channel is free; one it
 * deallocated in between has no such preference. The GEM ports that ride
 * the alloc-id take the channel and their encryption. See ITU-T G.9807.1
 * clause C.11.3.3.7 and Table C.6.5.
 *
 * Context: Instance lock held.
 * Return: 0, -ENOSPC when every channel is taken, -ETIMEDOUT when the
 * T-CONT table does not answer, or -ERANGE.
 */
int airoha_pon_tcont_add(struct airoha_pon *pon, u16 alloc_id)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	int channel;

	channel = airoha_pon_tcont_table_bind(pon, alloc_id,
					      tcont_channel_last(tables,
								 alloc_id));
	if (channel < 0)
		return channel;
	if (channel >= AIROHA_PON_MAX_TCONT)
		return -ERANGE;

	WRITE_ONCE(tables->alloc_id[channel], alloc_id);
	tables->alloc_last[channel] = alloc_id;
	tcont_gems_bind(pon, alloc_id, channel);

	if (tables->active_channels < AIROHA_PON_MAX_TCONT)
		tables->active_channels++;
	gem_idle_threshold_update(pon);

	return 0;
}

/**
 * airoha_pon_tcont_channel() - the channel an alloc-id is bound to
 * @pon: the PON MAC
 * @alloc_id: the alloc-id to look for
 *
 * Context: Instance lock held.
 * Return: the channel, or -ENOENT when no channel holds the alloc-id.
 */
int airoha_pon_tcont_channel(struct airoha_pon *pon, u16 alloc_id)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	unsigned int i;

	for (i = 0; i < AIROHA_PON_MAX_TCONT; i++)
		if (tables->alloc_id[i] == alloc_id)
			return i;

	return -ENOENT;
}

/**
 * airoha_pon_tcont_del() - release the channel bound to an alloc-id
 * @pon: the PON MAC
 * @alloc_id: the alloc-id the OLT withdrew
 *
 * Handles the Deallocate type of Assign_Alloc-ID. Waits
 * GEM_TCONT_QUIESCE_US for the upstream to drain, invalidates the T-CONT
 * table entry and starts the initialization of the transmit FCS table, in
 * the vendor's order. The GEM ports that ride the alloc-id have no channel
 * until the OLT assigns it again. See ITU-T G.9807.1 clause C.11.3.3.7.
 *
 * Context: Instance lock held. Sleeps.
 * Return: 0, or -ENOENT when no channel holds the alloc-id.
 */
int airoha_pon_tcont_del(struct airoha_pon *pon, u16 alloc_id)
{
	int channel = airoha_pon_tcont_channel(pon, alloc_id);
	struct airoha_pon_gem_tables *tables = &pon->gem;

	if (channel < 0)
		return channel;

	WRITE_ONCE(tables->alloc_id[channel], AIROHA_PON_ALLOC_UNASSIGNED);
	tables->alloc_last[channel] = AIROHA_PON_ALLOC_UNASSIGNED;
	tcont_gems_unbind(tables, alloc_id);
	usleep_range(GEM_TCONT_QUIESCE_US, 2 * GEM_TCONT_QUIESCE_US);
	airoha_pon_tcont_table_unbind(pon, alloc_id);
	airoha_pon_tx_fcs_tbl_init(pon);

	if (tables->active_channels > 1)
		tables->active_channels--;
	gem_idle_threshold_update(pon);

	return 0;
}

/**
 * airoha_pon_tcont_del_all() - release every channel
 * @pon: the PON MAC
 *
 * On the way to O1 the ONU discards every alloc-id assignment, the default
 * one included. The channel each alloc-id last held is kept, for
 * airoha_pon_tcont_add() on the next activation. See ITU-T G.9807.1 clause
 * C.6.1.5.7 and Table C.12.5.
 *
 * Context: Instance lock held.
 */
void airoha_pon_tcont_del_all(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	unsigned int i;

	for (i = 0; i < AIROHA_PON_MAX_TCONT; i++) {
		if (tables->alloc_id[i] != AIROHA_PON_ALLOC_UNASSIGNED)
			airoha_pon_tcont_table_unbind(pon, tables->alloc_id[i]);
		WRITE_ONCE(tables->alloc_id[i], AIROHA_PON_ALLOC_UNASSIGNED);
	}
	tables->active_channels = 1;
	gem_idle_threshold_update(pon);
}

/**
 * airoha_pon_alloc_exists() - test whether an alloc-id holds a channel
 * @pon: the PON MAC
 * @alloc_id: the alloc-id to look for
 *
 * Context: Instance lock held.
 * Return: true when a channel is bound to it.
 */
bool airoha_pon_alloc_exists(struct airoha_pon *pon, u16 alloc_id)
{
	return airoha_pon_tcont_channel(pon, alloc_id) >= 0;
}

/**
 * gem_counters_fold_one() - move the counters of one GEM port into software
 * @pon: the PON MAC
 * @info: the GEM port
 *
 * Reads each hardware counter with read-and-clear and adds it to the
 * running total. A counter that does not answer is left in hardware.
 *
 * Context: Instance lock held.
 */
static void gem_counters_fold_one(struct airoha_pon *pon,
				  struct airoha_pon_gem_info *info)
{
	unsigned int type;

	for (type = 0; type < AIROHA_PON_GEM_MIB_COUNT; type++) {
		u64 val;

		if (!airoha_pon_gem_table_mib_read(pon, info->port_id, type,
						   true, &val))
			info->mib_total[type] += val;
	}
}

/**
 * gem_counters_fold() - move the counters of every GEM port into software
 * @pon: the PON MAC
 *
 * Runs before a GEM port add or delete, because the counter slot of a GEM
 * port follows from the MIB index table, which the change rebuilds. A MAC
 * held in reset answers no counter read; airoha_pon_gem_tables_hold() folded
 * the counters before the hold, so there is nothing to fold then.
 *
 * Context: Instance lock held.
 */
static void gem_counters_fold(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;

	if (airoha_pon_mac_held(pon))
		return;

	xa_for_each(&tables->gem_port, gem_id, info)
		gem_counters_fold_one(pon, info);
}

/**
 * airoha_pon_gem_counters() - read the counters of one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @counters: filled with the counters in enum airoha_pon_gem_mib order
 *
 * Each counter is the software total plus what the hardware holds now.
 * While the MAC is held in reset the software total is the counter:
 * airoha_pon_gem_tables_hold() folded the hardware before the hold.
 *
 * Context: Instance lock held.
 * Return: 0, -ENOENT when the table does not hold the GEM, or -ETIMEDOUT.
 */
int airoha_pon_gem_counters(struct airoha_pon *pon, u16 gem_id,
			    u64 *counters)
{
	struct airoha_pon_gem_info *info = gem_lookup(&pon->gem, gem_id);
	bool held = airoha_pon_mac_held(pon);
	unsigned int type;

	if (!info)
		return -ENOENT;

	for (type = 0; type < AIROHA_PON_GEM_MIB_COUNT; type++) {
		u64 val;
		int ret;

		if (held) {
			counters[type] = info->mib_total[type];
			continue;
		}

		ret = airoha_pon_gem_table_mib_read(pon, gem_id, type, false,
						    &val);
		if (ret)
			return ret;

		counters[type] = info->mib_total[type] + val;
	}

	return 0;
}

/**
 * gem_mib_rebuild() - rewrite the GEM MIB index table
 * @pon: the PON MAC
 *
 * Entry k of the hardware table is the number of GEM ports whose id is below
 * k * AIROHA_PON_GEM_MIB_BLOCK, so it is a prefix sum over the blocks. It is
 * built from the GEM ports themselves; there are at most 256 of them against
 * 65536 ids. Rebuilt before a GEM port add or delete returns, so that a
 * counter read that follows indexes the right slot. Not while the MAC is
 * held in reset: the table takes no write then.
 * airoha_pon_gem_tables_restore() rebuilds it at the release.
 *
 * Context: Instance lock held.
 */
static void gem_mib_rebuild(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;
	unsigned int i = 0, idx = 0;
	unsigned long gem_id;

	if (airoha_pon_mac_held(pon)) {
		tables->stale = true;
		return;
	}

	memset(tables->gem_mib_block, 0, sizeof(tables->gem_mib_block));

	xa_for_each(&tables->gem_port, gem_id, info)
		tables->gem_mib_block[info->port_id /
				      AIROHA_PON_GEM_MIB_BLOCK]++;

	if (airoha_pon_gem_table_mib_idx_write(pon, 0, 0))
		goto err;
	for (i = 1; i < AIROHA_PON_GPID_TAB_ADDRS; i++) {
		idx += tables->gem_mib_block[i - 1];
		if (airoha_pon_gem_table_mib_idx_write(pon, i, idx))
			goto err;
	}

	return;

err:
	dev_warn_ratelimited(pon->dev,
			     "the GEM MIB index rebuild stopped at entry %u\n",
			     i);
}

/**
 * airoha_pon_gem_add() - create one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @channel: the hardware channel, or the multicast/unknown values
 * @unicast: unicast when true, multicast when false
 * @alloc_id: the alloc-id the GEM rides, for the channel fix-up
 * @omcc: this GEM carries the OMCC
 *
 * A GEM port the table already holds is re-programmed in place, which is
 * what a T-CONT that moves to another alloc-id needs. A new OMCC GEM port
 * gets no GEM port table entry from here. While the MAC is held in reset
 * the entry is written at the release, see gem_entry_write(). The id bound
 * is the top of the assignable XGEM Port-ID range; 65535 is the idle
 * Port-ID. See ITU-T G.9807.1 clause C.6.1.5.8 and Table C.6.6.
 *
 * Context: Instance lock held. Sleeps.
 * Return: 0, -EINVAL on a bad id or channel, -ENOSPC on a full table, or
 * -ENOMEM.
 */
int airoha_pon_gem_add(struct airoha_pon *pon, u16 gem_id, u8 channel,
		       bool unicast, u16 alloc_id, bool omcc)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *old, *info;
	int ret;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID ||
	    (channel >= AIROHA_PON_MAX_TCONT &&
	     channel != AIROHA_PON_MULTICAST_CHANNEL &&
	     channel != AIROHA_PON_UNKNOWN_CHANNEL))
		return -EINVAL;

	old = xa_load(&tables->gem_port, gem_id);
	if (old) {
		WRITE_ONCE(old->channel, channel);
		old->alloc_id = alloc_id;
		gem_entry_write(pon, gem_id, unicast, old->tx_encrypt);
		return 0;
	}

	if (tables->gem_count >= AIROHA_PON_MAX_GEMPORT)
		return -ENOSPC;

	info = kzalloc_obj(*info, GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->port_id = gem_id;
	info->omcc = omcc;
	info->channel = channel;
	info->alloc_id = alloc_id;

	gem_counters_fold(pon);

	ret = xa_err(xa_store(&tables->gem_port, gem_id, info, GFP_KERNEL));
	if (ret) {
		kfree(info);
		return ret;
	}

	tables->gem_count++;

	if (!omcc)
		gem_entry_write(pon, gem_id, unicast, info->tx_encrypt);
	gem_mib_rebuild(pon);

	return 0;
}

/**
 * airoha_pon_gem_encrypt_set() - set the encryption of one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 * @enc: the encryption key ring, as ITU-T G.988 clause 9.2.3 numbers it
 *
 * Only key ring 1, unicast encryption in both directions, sets the upstream
 * encryption bit of the table entry; the other key rings clear it. The
 * downstream side is the OLT's choice and the MAC follows the key index each
 * XGEM header names. While the MAC is held in reset the entry is written at
 * the release, see gem_entry_write(). See ITU-T G.9807.1 clauses C.9.1.2
 * and C.15.4.2.
 *
 * Context: Instance lock held.
 * Return: 0, -EINVAL on a bad id or value or a GEM with no channel, -ENOENT
 * when the GEM does not exist.
 */
int airoha_pon_gem_encrypt_set(struct airoha_pon *pon, u16 gem_id,
			       enum airoha_pon_gem_encryption enc)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID)
		return -EINVAL;

	info = gem_lookup(tables, gem_id);
	if (!info)
		return -ENOENT;
	if (info->channel == AIROHA_PON_UNKNOWN_CHANNEL)
		return -EINVAL;

	switch (enc) {
	case AIROHA_PON_ENCRYPT_UNICAST:
		info->tx_encrypt = 1;
		break;
	case AIROHA_PON_ENCRYPT_BROADCAST:
	case AIROHA_PON_ENCRYPT_UNICAST_DS:
	case AIROHA_PON_ENCRYPT_NONE:
		info->tx_encrypt = 0;
		break;
	default:
		return -EINVAL;
	}

	gem_entry_write(pon, info->port_id,
			info->channel != AIROHA_PON_MULTICAST_CHANNEL,
			info->tx_encrypt);
	return 0;
}

/**
 * airoha_pon_gem_del() - remove one GEM port
 * @pon: the PON MAC
 * @gem_id: the GEM port id
 *
 * The hardware entry is invalidated first, whether software holds the GEM
 * or not. A MAC held in reset takes no table command, so the id is kept
 * in @gem_gone and airoha_pon_gem_tables_restore() invalidates the entry
 * at the release. Software keeps a GEM port whose entry the MAC did not
 * invalidate.
 *
 * Context: Instance lock held. The entry is freed after an RCU grace
 * period, for the transmit path.
 * Return: 0, also when the table no longer holds the GEM, -EINVAL on a bad
 * id, -ETIMEDOUT when the MAC does not complete the invalidation, or
 * -ENOMEM.
 */
int airoha_pon_gem_del(struct airoha_pon *pon, u16 gem_id)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;
	int ret;

	if (gem_id > AIROHA_PON_MAX_VALID_GEM_ID)
		return -EINVAL;

	if (airoha_pon_mac_held(pon)) {
		ret = xa_err(xa_store(&tables->gem_gone, gem_id,
				      xa_mk_value(gem_id), GFP_KERNEL));
		tables->stale = true;
	} else {
		ret = airoha_pon_gem_table_write(pon, gem_id, false, false,
						 false);
	}
	if (ret)
		return ret;

	info = xa_load(&tables->gem_port, gem_id);
	if (!info)
		return 0;

	gem_counters_fold(pon);
	xa_erase(&tables->gem_port, gem_id);
	kfree_rcu(info, rcu);
	tables->gem_count--;

	gem_mib_rebuild(pon);
	return 0;
}

/**
 * airoha_pon_gem_unbind_all() - take the GEM ports off their channels
 * @pon: the PON MAC
 *
 * For the entry into O1: removes the GEM port of the OMCC and keeps every
 * other one. A unicast GEM port has no channel until the OLT assigns its
 * alloc-id again. See ITU-T G.9807.1 clause C.6.1.5.8 and Table C.12.5.
 *
 * Context: Instance lock held.
 */
void airoha_pon_gem_unbind_all(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;

	xa_for_each(&tables->gem_port, gem_id, info) {
		if (info->omcc) {
			gem_counters_fold(pon);
			xa_erase(&tables->gem_port, gem_id);
			kfree_rcu(info, rcu);
			tables->gem_count--;
			gem_mib_rebuild(pon);
			continue;
		}

		if (info->channel != AIROHA_PON_MULTICAST_CHANNEL)
			WRITE_ONCE(info->channel, AIROHA_PON_UNKNOWN_CHANNEL);
	}
}

/**
 * airoha_pon_gem_tables_init() - set the tables up
 * @pon: the PON MAC
 *
 * Marks every channel unassigned. Touches no register.
 *
 * Context: Probe, before the device is published.
 */
void airoha_pon_gem_tables_init(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	unsigned int i;

	for (i = 0; i < AIROHA_PON_MAX_TCONT; i++) {
		tables->alloc_id[i] = AIROHA_PON_ALLOC_UNASSIGNED;
		tables->alloc_last[i] = AIROHA_PON_ALLOC_UNASSIGNED;
	}
	xa_init(&tables->gem_port);
	xa_init(&tables->gem_gone);
	tables->active_channels = 1;
}

/**
 * airoha_pon_gem_tables_exit() - drop the tables
 * @pon: the PON MAC
 *
 * Frees the entries at once, without an RCU grace period.
 *
 * Context: Probe failure or removal, once the data network device is gone
 * and nothing transmits.
 */
void airoha_pon_gem_tables_exit(struct airoha_pon *pon)
{
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;

	xa_for_each(&pon->gem.gem_port, gem_id, info)
		kfree(info);
	xa_destroy(&pon->gem.gem_port);
	xa_destroy(&pon->gem.gem_gone);
}

/**
 * airoha_pon_gem_tables_hold() - fold the GEM port counters before a hold
 * @pon: the PON MAC
 *
 * A MAC held in reset answers no counter read. The restore at the release
 * may move the counter slot of every GEM port. So the counters go into
 * software while the MAC still answers; the read-and-clear leaves the
 * hardware slots at zero.
 *
 * Context: Instance lock held, or probe and removal. Right before the MAC
 * reset is held.
 */
void airoha_pon_gem_tables_hold(struct airoha_pon *pon)
{
	gem_counters_fold(pon);
}

/**
 * airoha_pon_gem_tables_restore() - write the GEM port changes of a hold
 * @pon: the PON MAC
 *
 * A MAC held in reset takes no table command, so a GEM port added, changed
 * or deleted meanwhile changed software only. Once the MAC is released,
 * this invalidates the entry of every GEM port deleted meanwhile that
 * software does not hold again. It writes the entry of every GEM port
 * software holds (the OMCC GEM port excepted) and rebuilds the MIB index.
 * Does nothing when nothing changed during the hold. See ITU-T G.9807.1
 * clause C.6.1.5.8.
 *
 * Context: Instance lock held, or probe and removal. Right after the MAC
 * reset is released.
 */
void airoha_pon_gem_tables_restore(struct airoha_pon *pon)
{
	struct airoha_pon_gem_tables *tables = &pon->gem;
	struct airoha_pon_gem_info *info;
	unsigned long gem_id;
	void *gone;

	if (!tables->stale)
		return;

	tables->stale = false;

	xa_for_each(&tables->gem_gone, gem_id, gone)
		if (!xa_load(&tables->gem_port, gem_id))
			airoha_pon_gem_table_write(pon, gem_id, false, false,
						   false);
	xa_destroy(&tables->gem_gone);

	xa_for_each(&tables->gem_port, gem_id, info)
		if (!info->omcc)
			gem_entry_write(pon, gem_id,
					info->channel !=
						AIROHA_PON_MULTICAST_CHANNEL,
					info->tx_encrypt);

	gem_mib_rebuild(pon);
}
