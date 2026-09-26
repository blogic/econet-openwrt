// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * The net/pon reporting of the PON MAC: the discrete events, the alarms and
 * the activation state notification.
 */

#include <net/pon.h>

#include "airoha_pon.h"

/**
 * airoha_pon_event() - report one discrete event to net/pon
 * @pon: the PON MAC
 * @ev: the event and the arguments of its type
 *
 * Without a net/pon device the event is dropped.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
void airoha_pon_event(struct airoha_pon *pon, const struct pon_event *ev)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (pdev)
		pon_dev_event(pdev, ev);
}

/**
 * airoha_pon_alarm() - raise or clear one ONU alarm in net/pon
 * @pon: the PON MAC
 * @alarm: the alarm, enum pon_alarm
 * @raised: true while the condition holds, false once it ends
 *
 * Without a net/pon device the change is dropped.
 *
 * Context: Any context.
 */
void airoha_pon_alarm(struct airoha_pon *pon, u32 alarm, bool raised)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (pdev)
		pon_dev_alarm_set(pdev, alarm, raised);
}

/**
 * airoha_pon_ploam_notify() - report the activation state to net/pon
 * @pon: the PON MAC
 * @state: the MAC's own encoding, enum airoha_pon_state
 *
 * Maps the MAC's state code to the states of ITU-T G.9807.1 Table C.12.1.
 * The MAC has one register code for O2 and O3, so O3 is never reported.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_ploam_notify(struct airoha_pon *pon, u8 state)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);
	u32 ploam;

	if (!pdev)
		return;

	switch (state) {
	case AIROHA_PON_STATE_O1:
		ploam = PON_PLOAM_STATE_O1;
		break;
	case AIROHA_PON_STATE_O2_3:
		ploam = PON_PLOAM_STATE_O2;
		break;
	case AIROHA_PON_STATE_O4:
		ploam = PON_PLOAM_STATE_O4;
		break;
	case AIROHA_PON_STATE_O5:
		ploam = PON_PLOAM_STATE_O5;
		break;
	case AIROHA_PON_STATE_O6:
		ploam = PON_PLOAM_STATE_O6;
		break;
	case AIROHA_PON_STATE_O7:
		ploam = PON_PLOAM_STATE_O7;
		break;
	default:
		ploam = PON_PLOAM_STATE_UNKNOWN;
		break;
	}

	pon_dev_state_report(pdev, ploam);
}
