// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_xpon.c of https://github.com/cjdelisle/econet_xpon
 */

#include <linux/bitmap.h>
#include <linux/dev_printk.h>
#include <linux/netdevice.h>
#include <linux/netlink.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/string_choices.h>
#include <linux/xarray.h>
#include <net/pon.h>

#include "econet_gpon.h"

static void gpon_alloc_event(struct econet_gpon *gpon,
			     enum pon_event_type type, u16 alloc_id)
{
	const struct pon_event ev = {
		.type = type,
		.alloc_id = alloc_id,
	};

	pon_dev_event(gpon->pdev, &ev);
}

static int gpon_slot_find(struct econet_gpon *gpon, u16 alloc_id)
{
	unsigned int slot;

	for (slot = 0; slot < ECONET_GPON_NUM_SLOTS; slot++) {
		if (READ_ONCE(gpon->slot_alloc[slot]) == alloc_id)
			return slot;
	}

	return -ENOENT;
}

int econet_gpon_alloc_slot_get(struct econet_gpon *gpon, u16 alloc_id)
{
	int slot;

	if (alloc_id == ECONET_GPON_ALLOC_NONE)
		return -ENOLINK;

	slot = gpon_slot_find(gpon, alloc_id);
	if (slot < 0)
		return -ENOLINK;

	return slot;
}

static int gpon_slot_bind(struct econet_gpon *gpon, unsigned int slot,
			  u16 alloc_id)
{
	int ret;

	ret = econet_gpon_hw_tcont_set(gpon, slot, alloc_id, true);
	if (ret)
		return ret;

	ret = pon_conduit_channel_set(gpon->pdev, slot, true);
	if (ret) {
		econet_gpon_hw_tcont_set(gpon, slot, 0, false);
		return ret;
	}

	WRITE_ONCE(gpon->slot_alloc[slot], alloc_id);
	gpon_alloc_event(gpon, PON_EVENT_TYPE_TCONT_ALLOC, alloc_id);

	return 0;
}

static void gpon_slot_close(struct econet_gpon *gpon, unsigned int slot)
{
	pon_conduit_channel_set(gpon->pdev, slot, false);
	econet_gpon_hw_tcont_set(gpon, slot, 0, false);
}

static int gpon_slot_free_get(struct econet_gpon *gpon)
{
	unsigned int slot;

	for (slot = ECONET_GPON_DEFAULT_SLOT + 1; slot < ECONET_GPON_NUM_SLOTS;
	     slot++) {
		if (gpon->slot_alloc[slot] == ECONET_GPON_ALLOC_NONE)
			return slot;
	}

	return -ENOSPC;
}

int econet_gpon_alloc_assign(struct econet_gpon *gpon, u16 alloc_id)
{
	int slot;

	if (gpon_slot_find(gpon, alloc_id) >= 0)
		return 0;

	slot = gpon_slot_free_get(gpon);
	if (slot < 0)
		return slot;

	return gpon_slot_bind(gpon, slot, alloc_id);
}

void econet_gpon_alloc_release(struct econet_gpon *gpon, u16 alloc_id)
{
	int slot = gpon_slot_find(gpon, alloc_id);

	if (slot < 0)
		return;

	WRITE_ONCE(gpon->slot_alloc[slot], ECONET_GPON_ALLOC_NONE);
	synchronize_net();
	gpon_slot_close(gpon, slot);
	gpon_alloc_event(gpon, PON_EVENT_TYPE_TCONT_DEALLOC, alloc_id);
}

int econet_gpon_alloc_default_set(struct econet_gpon *gpon, u8 onu_id)
{
	if (gpon->slot_alloc[ECONET_GPON_DEFAULT_SLOT] == onu_id)
		return 0;

	return gpon_slot_bind(gpon, ECONET_GPON_DEFAULT_SLOT, onu_id);
}

void econet_gpon_alloc_flush(struct econet_gpon *gpon)
{
	DECLARE_BITMAP(bound, ECONET_GPON_NUM_SLOTS);
	unsigned int slot;

	bitmap_zero(bound, ECONET_GPON_NUM_SLOTS);

	for (slot = 0; slot < ECONET_GPON_NUM_SLOTS; slot++) {
		if (gpon->slot_alloc[slot] == ECONET_GPON_ALLOC_NONE)
			continue;

		WRITE_ONCE(gpon->slot_alloc[slot], ECONET_GPON_ALLOC_NONE);
		__set_bit(slot, bound);
	}

	if (bitmap_empty(bound, ECONET_GPON_NUM_SLOTS))
		return;

	synchronize_net();
	for_each_set_bit(slot, bound, ECONET_GPON_NUM_SLOTS)
		gpon_slot_close(gpon, slot);
}

static bool gpon_port_is_omcc(const struct econet_gpon *gpon, u16 port)
{
	return READ_ONCE(gpon->omcc_on) && READ_ONCE(gpon->omcc_port) == port;
}

static int gpon_counters_fold(struct econet_gpon *gpon)
{
	struct pon_gem_stats unowned = {};
	struct econet_gpon_gem *gem;
	unsigned int port;
	int ret;

	for_each_set_bit(port, gpon->counted, ECONET_GPON_NUM_PORTS) {
		gem = xa_load(&gpon->gems, port);
		ret = econet_gpon_hw_gem_stats_take(gpon, port,
						    gem ? &gem->stats :
							  &unowned);
		if (ret)
			return ret;
	}

	return 0;
}

static void gpon_blocks_sync(struct econet_gpon *gpon)
{
	unsigned int block;
	u16 base = 0;

	for (block = 0; block < ECONET_GPON_NUM_BLOCKS; block++) {
		if (gpon->block_base[block] != base) {
			if (econet_gpon_hw_gem_base_set(gpon, block, base))
				return;

			gpon->block_base[block] = base;
		}

		base += hweight16(bitmap_read(gpon->counted,
					      block * ECONET_GPON_BLOCK_PORTS,
					      ECONET_GPON_BLOCK_PORTS));
	}
}

static bool gpon_port_is_valid(struct econet_gpon *gpon, u16 port)
{
	if (gpon_port_is_omcc(gpon, port))
		return true;

	return gpon->gems_on && xa_load(&gpon->gems, port);
}

static int gpon_port_write(struct econet_gpon *gpon, u16 port)
{
	bool valid = gpon_port_is_valid(gpon, port);
	int ret;

	ret = econet_gpon_hw_gem_set(gpon, port, valid,
				     test_bit(port, gpon->encrypted));
	if (ret)
		return ret;

	__assign_bit(port, gpon->counted, valid);

	return 0;
}

static int gpon_port_sync(struct econet_gpon *gpon, u16 port)
{
	int ret;

	if (gpon_port_is_valid(gpon, port) == test_bit(port, gpon->counted))
		return gpon_port_write(gpon, port);

	gpon_counters_fold(gpon);
	ret = gpon_port_write(gpon, port);
	if (ret)
		return ret;

	gpon_blocks_sync(gpon);

	return 0;
}

int econet_gpon_port_encrypt(struct econet_gpon *gpon, u16 port,
			     bool encrypted)
{
	__assign_bit(port, gpon->encrypted, encrypted);

	return gpon_port_sync(gpon, port);
}

void econet_gpon_encrypt_flush(struct econet_gpon *gpon)
{
	unsigned int port;
	int ret = 0;

	for_each_set_bit(port, gpon->encrypted, ECONET_GPON_NUM_PORTS) {
		__clear_bit(port, gpon->encrypted);
		if (ret != -ETIMEDOUT)
			ret = gpon_port_sync(gpon, port);
	}
}

int econet_gpon_omcc_set(struct econet_gpon *gpon, u16 port, bool on)
{
	int ret;

	if (!on) {
		ret = econet_gpon_hw_omcc_set(gpon, port, false);
		WRITE_ONCE(gpon->omcc_on, false);
		gpon_port_sync(gpon, port);
		return ret;
	}

	WRITE_ONCE(gpon->omcc_port, port);
	WRITE_ONCE(gpon->omcc_on, true);

	ret = gpon_port_sync(gpon, port);
	if (!ret)
		ret = econet_gpon_hw_omcc_set(gpon, port, true);

	if (!ret)
		return 0;

	WRITE_ONCE(gpon->omcc_on, false);
	gpon_port_sync(gpon, port);

	return ret;
}

int econet_gpon_tcont_set(struct pon_dev *pdev,
			  const struct pon_tcont_cfg *cfg,
			  struct netlink_ext_ack *extack)
{
	return 0;
}

int econet_gpon_tcont_clear(struct pon_dev *pdev,
			    const struct pon_tcont_cfg *cfg,
			    struct netlink_ext_ack *extack)
{
	return 0;
}

int econet_gpon_tcont_channel(struct pon_dev *pdev,
			      const struct pon_tcont_cfg *cfg)
{
	return econet_gpon_alloc_slot_get(pdev->drv_priv, cfg->alloc_id);
}

static struct econet_gpon_gem *gpon_gem_alloc(const struct pon_gem_cfg *cfg)
{
	struct econet_gpon_gem *gem;

	gem = kzalloc(sizeof(*gem), GFP_KERNEL);
	if (!gem)
		return NULL;

	gem->alloc_id = ECONET_GPON_ALLOC_NONE;
	gem->queue = cfg->queue;

	if (cfg->tcont_valid && cfg->dir != PON_GEM_DIR_DOWNSTREAM) {
		gem->tcont_index = cfg->tcont_index;
		gem->alloc_id = cfg->alloc_id;
		gem->upstream = true;
	}

	return gem;
}

static void gpon_gem_restore(struct econet_gpon *gpon, u16 port,
			     struct econet_gpon_gem *old,
			     struct econet_gpon_gem *new)
{
	if (old)
		xa_store(&gpon->gems, port, old, GFP_KERNEL);
	else
		xa_erase(&gpon->gems, port);

	kfree_rcu(new, rcu);
	gpon_port_sync(gpon, port);
}

int econet_gpon_gem_add(struct pon_dev *pdev, const struct pon_gem_cfg *cfg,
			struct netlink_ext_ack *extack)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct econet_gpon_gem *gem, *old;
	int ret;

	if (cfg->queue >= ECONET_GPON_NUM_QUEUES) {
		NL_SET_ERR_MSG(extack, "the queue is out of range");
		return -ERANGE;
	}

	if (gpon_port_is_omcc(gpon, cfg->id)) {
		NL_SET_ERR_MSG(extack, "the OMCC rides this GEM port");
		return -EBUSY;
	}

	gem = gpon_gem_alloc(cfg);
	if (!gem)
		return -ENOMEM;

	old = xa_store(&gpon->gems, cfg->id, gem, GFP_KERNEL);
	if (xa_is_err(old)) {
		kfree(gem);
		return xa_err(old);
	}

	if (old)
		gem->stats = old->stats;

	ret = gpon_port_sync(gpon, cfg->id);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the GEM port table did not answer");
		gpon_gem_restore(gpon, cfg->id, old, gem);
		return ret;
	}

	if (old)
		kfree_rcu(old, rcu);

	return 0;
}

int econet_gpon_gem_del(struct pon_dev *pdev, u16 gem_id,
			struct netlink_ext_ack *extack)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct econet_gpon_gem *gem;

	if (gpon_port_is_omcc(gpon, gem_id)) {
		NL_SET_ERR_MSG(extack, "the OMCC rides this GEM port");
		return -EBUSY;
	}

	gem = xa_erase(&gpon->gems, gem_id);
	if (!gem)
		return 0;

	kfree_rcu(gem, rcu);

	return gpon_port_sync(gpon, gem_id);
}

int econet_gpon_gem_stats(struct pon_dev *pdev, u16 gem_id,
			  struct pon_gem_stats *stats)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct econet_gpon_gem *gem;
	int ret = 0;

	gem = xa_load(&gpon->gems, gem_id);
	if (!gem)
		return -ENOENT;

	if (test_bit(gem_id, gpon->counted))
		ret = econet_gpon_hw_gem_stats_take(gpon, gem_id, &gem->stats);

	*stats = gem->stats;

	return ret;
}

int econet_gpon_gem_encrypted(struct pon_dev *pdev, u16 gem_id,
			      bool *encrypted)
{
	struct econet_gpon *gpon = pdev->drv_priv;

	*encrypted = test_bit(gem_id, gpon->counted) &&
		     test_bit(gem_id, gpon->encrypted);

	return 0;
}

static int gpon_port_switch(struct econet_gpon *gpon, u16 port)
{
	int ret;

	ret = gpon_port_write(gpon, port);
	if (ret)
		dev_err_ratelimited(gpon->dev,
				    "GEM port %u did not turn %s: %d\n", port,
				    str_on_off(gpon->gems_on), ret);

	return ret;
}

static int gpon_ports_on(struct econet_gpon *gpon)
{
	struct econet_gpon_gem *gem;
	unsigned long port;
	int ret = 0;

	xa_for_each(&gpon->gems, port, gem)
		__set_bit(port, gpon->counted);

	gpon_blocks_sync(gpon);

	xa_for_each(&gpon->gems, port, gem) {
		if (ret != -ETIMEDOUT)
			ret = gpon_port_switch(gpon, port);
		if (ret)
			__clear_bit(port, gpon->counted);
	}

	return ret;
}

static int gpon_ports_off(struct econet_gpon *gpon)
{
	unsigned int end = ECONET_GPON_NUM_PORTS;
	unsigned int port;
	int ret = 0;

	while (ret != -ETIMEDOUT) {
		port = find_last_bit(gpon->counted, end);
		if (port == end)
			break;

		ret = gpon_port_switch(gpon, port);
		end = port;
	}

	return ret;
}

void econet_gpon_gem_ports_set(struct econet_gpon *gpon, bool on)
{
	int ret;

	if (gpon->gems_on == on)
		return;

	gpon->gems_on = on;
	ret = gpon_counters_fold(gpon);
	if (ret)
		dev_err_ratelimited(gpon->dev,
				    "the GEM counters did not answer: %d\n",
				    ret);

	ret = on ? gpon_ports_on(gpon) : gpon_ports_off(gpon);
	if (ret == -ETIMEDOUT) {
		econet_gpon_restart(gpon);
		return;
	}

	gpon_blocks_sync(gpon);
}

void econet_gpon_gem_ports_forget(struct econet_gpon *gpon)
{
	bitmap_zero(gpon->counted, ECONET_GPON_NUM_PORTS);
}

void econet_gpon_gem_counters_reset(struct econet_gpon *gpon)
{
	memset(gpon->block_base, 0, sizeof(gpon->block_base));
	gpon_blocks_sync(gpon);
}

int econet_gpon_gem_tx_get(struct econet_gpon *gpon, u16 gem_id,
			   struct pon_tx_info *info, u16 *tcont_index)
{
	const struct econet_gpon_gem *gem;
	int slot;

	if (READ_ONCE(gpon->ploam.state) != PON_PLOAM_STATE_O5)
		return -ENETDOWN;

	if (gpon_port_is_omcc(gpon, gem_id))
		return -EBUSY;

	gem = xa_load(&gpon->gems, gem_id);
	if (!gem || !gem->upstream)
		return -ENOENT;

	slot = econet_gpon_alloc_slot_get(gpon, gem->alloc_id);
	if (slot < 0)
		return slot;

	info->gem_id = gem_id;
	info->channel = slot;
	info->queue = gem->queue;
	info->oam = false;
	if (tcont_index)
		*tcont_index = gem->tcont_index;

	return 0;
}

int econet_gpon_conduit_xmit(struct econet_gpon *gpon, struct sk_buff *skb,
			     const struct pon_tx_info *info)
{
	int ret = pon_conduit_xmit(gpon->pdev, skb, info);

	if (ret == -ENETDOWN)
		atomic_set(&gpon->tx_refused, 1);

	return ret;
}

int econet_gpon_gem_xmit(struct pon_dev *pdev, u16 gem_id,
			 struct sk_buff *skb)
{
	struct econet_gpon *gpon = pdev->drv_priv;
	struct pon_tx_info info;
	int ret;

	rcu_read_lock();
	ret = econet_gpon_gem_tx_get(gpon, gem_id, &info, NULL);
	rcu_read_unlock();
	if (ret) {
		dev_kfree_skb_any(skb);
		return ret;
	}

	return econet_gpon_conduit_xmit(gpon, skb, &info);
}

void econet_gpon_tables_init(struct econet_gpon *gpon)
{
	unsigned int slot;

	xa_init(&gpon->gems);
	for (slot = 0; slot < ECONET_GPON_NUM_SLOTS; slot++)
		gpon->slot_alloc[slot] = ECONET_GPON_ALLOC_NONE;
}

void econet_gpon_tables_exit(struct econet_gpon *gpon)
{
	struct econet_gpon_gem *gem;
	unsigned long port;

	xa_for_each(&gpon->gems, port, gem)
		kfree(gem);

	xa_destroy(&gpon->gems);
}
