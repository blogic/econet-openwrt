// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Register facts from airoha_xpon.h of https://github.com/cjdelisle/econet_xpon
 */

#include <linux/types.h>
#include <net/pon.h>

#include "econet_gpon.h"

static int gtc_count_read(struct econet_gpon *gpon,
			  enum econet_gpon_gtc_id id, u32 *count)
{
	if (id == ECONET_GPON_GTC_BIP_ERRORS)
		return econet_gpon_bip_errors_get(gpon, count);

	*count = econet_gpon_hw_gtc_count_get(gpon, id);

	return 0;
}

static bool gtc_counted(const struct econet_gpon *gpon,
			enum econet_gpon_gtc_id id)
{
	return id != ECONET_GPON_GTC_BIP_ERRORS ||
	       gpon->ploam.state == PON_PLOAM_STATE_O5;
}

void econet_gpon_gtc_sync(struct econet_gpon *gpon)
{
	struct econet_gpon_gtc_count *gtc;
	unsigned int id;
	u32 count;

	for (id = 0; id < ECONET_GPON_NUM_GTC; id++) {
		gtc = &gpon->gtc[id];
		gtc->valid = !gtc_count_read(gpon, id, &count);
		if (gtc->valid)
			gtc->last = count;
	}
}

void econet_gpon_gtc_fold(struct econet_gpon *gpon)
{
	struct econet_gpon_gtc_count *gtc;
	unsigned int id;
	u32 count;

	for (id = 0; id < ECONET_GPON_NUM_GTC; id++) {
		gtc = &gpon->gtc[id];
		gtc->valid = !gtc_count_read(gpon, id, &count);
		if (!gtc->valid)
			continue;

		if (gtc_counted(gpon, id))
			gtc->total += (u32)(count - gtc->last);
		gtc->last = count;
	}
}

void econet_gpon_gtc_stats_get(struct econet_gpon *gpon,
			       struct pon_tc_stats *stats)
{
	const struct econet_gpon_gtc_count *gtc = gpon->gtc;

	if (gpon->ploam.running)
		econet_gpon_gtc_fold(gpon);

	stats->gtc.rx_frames = gtc[ECONET_GPON_GTC_RX_FRAMES].total;
	stats->gtc.gem_hec_corrected =
		gtc[ECONET_GPON_GTC_HEC_ONE_BIT].total +
		gtc[ECONET_GPON_GTC_HEC_TWO_BITS].total;
	stats->gtc.gem_hec_uncorrectable =
		gtc[ECONET_GPON_GTC_HEC_UNCORRECTABLE].total;

	if (gtc[ECONET_GPON_GTC_BIP_ERRORS].valid)
		stats->gtc.bip_errors = gtc[ECONET_GPON_GTC_BIP_ERRORS].total;
}
