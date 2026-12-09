// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_xpon.c of https://github.com/cjdelisle/econet_xpon
 */

#include <linux/dev_printk.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/random.h>
#include <linux/string.h>
#include <net/pon.h>

#include "econet_gpon.h"

struct ploam_handler {
	int (*handle)(struct econet_gpon *gpon,
		      const struct pon_gpon_ploam_down *msg, bool first);
	unsigned long states;
	u8 msg_id;
	bool broadcast;
	bool directed;
	bool acknowledged;
};

static void ploam_state_set(struct econet_gpon *gpon,
			    enum pon_ploam_state state)
{
	if (gpon->ploam.state == PON_PLOAM_STATE_O5 ||
	    state == PON_PLOAM_STATE_O5)
		econet_gpon_gtc_fold(gpon);

	WRITE_ONCE(gpon->ploam.state, state);
	econet_gpon_hw_state_set(gpon, state);
	econet_gpon_state_report(gpon, state);
}

static u8 ploam_up_id(const u8 *body)
{
	const struct pon_gpon_ploam_hdr *hdr = (const void *)body;

	return hdr->msg_id;
}

static bool ploam_key_unsent(const struct econet_gpon_ploam *ploam)
{
	const struct econet_gpon_up *up = ploam->tx_queue;
	unsigned int i;

	for (i = 0; i < ploam->tx_queued; i++, up++) {
		if (ploam_up_id(up->body) == PON_GPON_PLOAM_UP_ENCRYPTION_KEY &&
		    up->copies == ECONET_GPON_PLOAM_REPEAT)
			return true;
	}

	return false;
}

static void ploam_tx_drop(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	unsigned int i;

	econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_TX);
	if (ploam_key_unsent(ploam))
		ploam->key_sent = false;

	if (ploam->tx_queued)
		dev_warn_ratelimited(gpon->dev,
				     "%u PLOAM messages not sent\n",
				     ploam->tx_queued);

	for (i = 0; i < ploam->tx_queued; i++)
		ploam->stats.tx_unsent += ploam->tx_queue[i].copies;

	ploam->tx_queued = 0;
}

static void ploam_context_drop(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	unsigned int timer;

	for (timer = 0; timer < ECONET_GPON_NUM_TIMERS; timer++)
		econet_gpon_timer_stop(gpon, timer);

	ploam_tx_drop(gpon);
	econet_gpon_alarm_set(gpon, PON_ALARM_PEE, false);
	econet_gpon_hw_tx_set(gpon, false);
	if (ploam->omcc_valid)
		econet_gpon_omcc_set(gpon, ploam->omcc, false);
	econet_gpon_alloc_flush(gpon);
	econet_gpon_gem_ports_set(gpon, false);
	econet_gpon_encrypt_flush(gpon);
	econet_gpon_hw_activation_reset(gpon);

	memset(ploam->key, 0, sizeof(ploam->key));
	econet_gpon_hw_key_load(gpon, ploam->key);

	WRITE_ONCE(ploam->onu_id, PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	ploam->sn_requested = false;
	ploam->key_sent = false;
	ploam->omcc_valid = false;
	ploam->ber_interval_ms = 0;
	ploam->key_index = 0;
}

static void ploam_initial_enter(struct econet_gpon *gpon)
{
	ploam_context_drop(gpon);
	ploam_state_set(gpon, PON_PLOAM_STATE_O1);
	if (gpon->ploam.link)
		ploam_state_set(gpon, PON_PLOAM_STATE_O2);
}

static void ploam_standby_enter(struct econet_gpon *gpon)
{
	ploam_context_drop(gpon);
	ploam_state_set(gpon, PON_PLOAM_STATE_O2);
	if (!gpon->ploam.link)
		ploam_state_set(gpon, PON_PLOAM_STATE_O1);
}

static void ploam_emergency_enter(struct econet_gpon *gpon)
{
	ploam_context_drop(gpon);
	gpon->ploam.disabled = true;
	ploam_state_set(gpon, PON_PLOAM_STATE_O7);
}

static void ploam_tx_count(struct econet_gpon_ploam_stats *stats, u8 msg_id,
			   unsigned int copies)
{
	switch (msg_id) {
	case PON_GPON_PLOAM_UP_ACKNOWLEDGE:
		stats->tx_acknowledge += copies;
		return;
	case PON_GPON_PLOAM_UP_PASSWORD:
		stats->tx_registration += copies;
		break;
	case PON_GPON_PLOAM_UP_ENCRYPTION_KEY:
		stats->tx_key_report += copies;
		break;
	default:
		break;
	}

	stats->tx_ploam += copies;
}

static unsigned int ploam_tx_push(struct econet_gpon *gpon, const u8 *body,
				  unsigned int copies)
{
	unsigned int sent = econet_gpon_hw_ploam_send(gpon, body, copies);

	ploam_tx_count(&gpon->ploam.stats, ploam_up_id(body), sent);

	return sent;
}

static int ploam_tx_defer(struct econet_gpon *gpon, const u8 *body,
			  unsigned int copies)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	struct econet_gpon_up *up;

	if (ploam->tx_queued == ECONET_GPON_TX_QUEUE_LEN) {
		dev_warn_ratelimited(gpon->dev,
				     "PLOAM transmit queue full, message %u lost\n",
				     ploam_up_id(body));
		ploam->stats.tx_unsent += copies;
		return -ENOSPC;
	}

	if (!ploam->tx_queued) {
		ploam->tx_tries = 0;
		econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_TX,
					ECONET_GPON_TX_RETRY_MS);
	}

	up = &ploam->tx_queue[ploam->tx_queued++];
	memcpy(up->body, body, sizeof(up->body));
	up->copies = copies;

	return 0;
}

static unsigned int ploam_tx_flush(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	struct econet_gpon_up *up = ploam->tx_queue;
	unsigned int done = 0;
	unsigned int sent = 0;
	unsigned int copies;

	while (done < ploam->tx_queued) {
		copies = ploam_tx_push(gpon, up->body, up->copies);
		up->copies -= copies;
		sent += copies;
		if (up->copies)
			break;

		done++;
		up++;
	}

	ploam->tx_queued -= done;
	memmove(ploam->tx_queue, up, ploam->tx_queued * sizeof(*up));

	return sent;
}

static void ploam_tx_resume(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (ploam_tx_flush(gpon))
		ploam->tx_tries = 0;
	else
		ploam->tx_tries++;

	if (!ploam->tx_queued)
		return;

	if (ploam->tx_tries == ECONET_GPON_TX_TRIES) {
		ploam_tx_drop(gpon);
		return;
	}

	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_TX,
				ECONET_GPON_TX_RETRY_MS);
}

static void ploam_tx_purge(struct econet_gpon_ploam *ploam, u8 msg_id)
{
	unsigned int kept = 0;
	unsigned int i;

	for (i = 0; i < ploam->tx_queued; i++) {
		if (ploam_up_id(ploam->tx_queue[i].body) == msg_id)
			continue;

		ploam->tx_queue[kept++] = ploam->tx_queue[i];
	}

	ploam->tx_queued = kept;
}

static int ploam_send(struct econet_gpon *gpon, struct pon_gpon_ploam_up *msg,
		      unsigned int copies)
{
	u8 body[PON_GPON_PLOAM_BODY_LEN];
	unsigned int sent = 0;
	int ret;

	msg->onu_id = gpon->ploam.onu_id;
	ret = pon_gpon_ploam_up_build(body, sizeof(body), msg);
	if (ret < 0)
		return ret;

	if (gpon->ploam.tx_queued)
		ploam_tx_flush(gpon);

	if (!gpon->ploam.tx_queued)
		sent = ploam_tx_push(gpon, body, copies);

	if (sent == copies)
		return 0;

	return ploam_tx_defer(gpon, body, copies - sent);
}

static void ploam_ack_send(struct econet_gpon *gpon, const u8 *body)
{
	struct pon_gpon_ploam_up msg = {
		.msg_id = PON_GPON_PLOAM_UP_ACKNOWLEDGE,
	};

	memcpy(msg.ack.down, body, sizeof(msg.ack.down));
	ploam_send(gpon, &msg, 1);
}

static void ploam_rei_send(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	struct pon_gpon_ploam_up msg = {
		.msg_id = PON_GPON_PLOAM_UP_REI,
	};
	u32 errors;

	if (econet_gpon_bip_errors_get(gpon, &errors))
		return;

	msg.rei.errors = errors - ploam->bip_errors;
	msg.rei.seq = ploam->rei_seq;
	if (ploam_send(gpon, &msg, 1))
		return;

	ploam->bip_errors = errors;
	ploam->rei_seq = (ploam->rei_seq + 1) & PON_GPON_PLOAM_REI_SEQ_MAX;
}

static int ploam_key_send(struct econet_gpon *gpon, u8 frag_index)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	struct pon_gpon_ploam_up msg = {
		.msg_id = PON_GPON_PLOAM_UP_ENCRYPTION_KEY,
		.key = {
			.key_index = ploam->key_index,
			.frag_index = frag_index,
		},
	};

	memcpy(msg.key.fragment,
	       ploam->key + frag_index * PON_GPON_PLOAM_KEY_FRAGMENT_LEN,
	       PON_GPON_PLOAM_KEY_FRAGMENT_LEN);

	return ploam_send(gpon, &msg, ECONET_GPON_PLOAM_REPEAT);
}

static void ploam_pee_send(struct econet_gpon *gpon)
{
	struct pon_gpon_ploam_up msg = {
		.msg_id = PON_GPON_PLOAM_UP_PEE,
	};

	if (atomic_xchg(&gpon->tx_refused, 0))
		ploam_send(gpon, &msg, 1);
}

static bool ploam_serial_match(const struct econet_gpon *gpon, const u8 *sn)
{
	return !memcmp(gpon->ploam.serial, sn, PON_GPON_PLOAM_SN_LEN);
}

static int ploam_ber_start(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_BER);
	if (!ploam->ber_interval_ms)
		return 0;

	ret = econet_gpon_bip_errors_get(gpon, &ploam->bip_errors);
	if (ret)
		return ret;

	ploam->ber_end = ktime_add_ms(ktime_get(), ploam->ber_interval_ms);
	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_BER,
				ploam->ber_interval_ms);

	return 0;
}

static void ploam_ber_next(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	ktime_t now = ktime_get();
	s64 rest_ms;

	ploam->ber_end = ktime_add_ms(ploam->ber_end, ploam->ber_interval_ms);
	rest_ms = ktime_ms_delta(ploam->ber_end, now);
	if (rest_ms <= 0) {
		ploam->ber_end = ktime_add_ms(now, ploam->ber_interval_ms);
		rest_ms = ploam->ber_interval_ms;
	}

	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_BER, rest_ms);
}

static void ploam_operation_enter(struct econet_gpon *gpon)
{
	gpon->ploam.to1_count = 0;
	econet_gpon_alarm_set(gpon, PON_ALARM_SUF, false);
	ploam_state_set(gpon, PON_PLOAM_STATE_O5);
	econet_gpon_gem_ports_set(gpon, true);
	ploam_ber_start(gpon);
	atomic_set(&gpon->tx_refused, 0);
	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_PEE_TX,
				ECONET_GPON_PEE_TX_MS);
}

static int ploam_overhead_handle(struct econet_gpon *gpon,
				 const struct pon_gpon_ploam_down *msg,
				 bool first)
{
	if (gpon->tx_unsupported)
		return 0;

	econet_gpon_hw_overhead_set(gpon, &msg->overhead);
	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_TO1,
				PON_GPON_PLOAM_TO1_MS);
	ploam_state_set(gpon, PON_PLOAM_STATE_O3);
	econet_gpon_hw_tx_set(gpon, true);
	if (gpon->tx_unsupported)
		ploam_standby_enter(gpon);

	return 0;
}

static int ploam_burst_length_handle(struct econet_gpon *gpon,
				     const struct pon_gpon_ploam_down *msg,
				     bool first)
{
	if (!first || gpon->ploam.sn_requested)
		return 0;

	econet_gpon_hw_burst_length_set(gpon,
					msg->burst_length.preranged_bytes,
					msg->burst_length.ranged_bytes);

	return 0;
}

static int ploam_assign_onu_id_handle(struct econet_gpon *gpon,
				      const struct pon_gpon_ploam_down *msg,
				      bool first)
{
	u8 onu_id = msg->assign_onu_id.onu_id;
	int ret;

	if (!ploam_serial_match(gpon, msg->assign_onu_id.sn))
		return 0;

	if (!pon_gpon_ploam_onu_id_is_assignable(onu_id))
		return 0;

	ret = econet_gpon_alloc_default_set(gpon, onu_id);
	if (ret) {
		dev_warn_ratelimited(gpon->dev,
				     "default Alloc-ID %u not bound: %d\n",
				     onu_id, ret);
		econet_gpon_restart(gpon);
		return ret;
	}

	WRITE_ONCE(gpon->ploam.onu_id, onu_id);
	ploam_state_set(gpon, PON_PLOAM_STATE_O4);
	econet_gpon_hw_onu_id_set(gpon, onu_id);

	return 0;
}

static int ploam_ranging_time_handle(struct econet_gpon *gpon,
				     const struct pon_gpon_ploam_down *msg,
				     bool first)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	u32 eqd = msg->ranging_time.eqd;

	if (!first || msg->ranging_time.protection)
		return 0;

	if (ploam->state == PON_PLOAM_STATE_O5) {
		econet_gpon_hw_eqd_adjust(gpon, ploam->eqd, eqd);
		ploam->eqd = eqd;
		return 0;
	}

	econet_gpon_hw_eqd_set(gpon, eqd);
	ploam->eqd = eqd;
	econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_TO1);
	ploam_operation_enter(gpon);

	return 0;
}

static int ploam_deactivate_handle(struct econet_gpon *gpon,
				   const struct pon_gpon_ploam_down *msg,
				   bool first)
{
	ploam_standby_enter(gpon);

	return 0;
}

static int ploam_disable_handle(struct econet_gpon *gpon,
				const struct pon_gpon_ploam_down *msg,
				bool first)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	bool match = ploam_serial_match(gpon, msg->disable_sn.sn);
	u8 code = msg->disable_sn.code;

	if (ploam->state != PON_PLOAM_STATE_O7) {
		if (code == PON_GPON_PLOAM_DISABLE_DENY_ONE && match)
			ploam_emergency_enter(gpon);
		return 0;
	}

	if (code != PON_GPON_PLOAM_DISABLE_ALLOW_ALL &&
	    !(code == PON_GPON_PLOAM_DISABLE_ALLOW_ONE && match))
		return 0;

	ploam->disabled = false;
	ploam_standby_enter(gpon);

	return 0;
}

static int ploam_encrypted_port_handle(struct econet_gpon *gpon,
				       const struct pon_gpon_ploam_down *msg,
				       bool first)
{
	const struct pon_gpon_ploam_encrypted_port_id *port;

	port = &msg->encrypted_port_id;
	if (!port->valid)
		return -EINVAL;

	if (!first)
		return 0;

	return econet_gpon_port_encrypt(gpon, port->port_id, port->encrypted);
}

static int ploam_password_handle(struct econet_gpon *gpon,
				 const struct pon_gpon_ploam_down *msg,
				 bool first)
{
	struct pon_gpon_ploam_up up = {
		.msg_id = PON_GPON_PLOAM_UP_PASSWORD,
	};

	memcpy(up.password.password, gpon->ploam.password,
	       sizeof(up.password.password));

	return ploam_send(gpon, &up, ECONET_GPON_PLOAM_REPEAT);
}

static int ploam_alloc_change(struct econet_gpon *gpon, u16 alloc_id,
			      u8 type)
{
	if (alloc_id == gpon->ploam.onu_id)
		return 0;

	if (!pon_gpon_alloc_is_assignable(alloc_id))
		return -EINVAL;

	if (type == PON_GPON_PLOAM_ALLOC_GEM)
		return econet_gpon_alloc_assign(gpon, alloc_id);

	econet_gpon_alloc_release(gpon, alloc_id);

	return 0;
}

static int ploam_assign_alloc_handle(struct econet_gpon *gpon,
				     const struct pon_gpon_ploam_down *msg,
				     bool first)
{
	const struct pon_gpon_ploam_assign_alloc_id *alloc;

	alloc = &msg->assign_alloc_id;
	if (alloc->type != PON_GPON_PLOAM_ALLOC_GEM &&
	    alloc->type != PON_GPON_PLOAM_ALLOC_DEALLOCATE)
		return -EINVAL;

	if (!first)
		return 0;

	return ploam_alloc_change(gpon, alloc->alloc_id, alloc->type);
}

static int ploam_omcc_change(struct econet_gpon *gpon, u16 port,
			     bool activate)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	if (!activate && (!ploam->omcc_valid || ploam->omcc != port))
		return 0;

	if (ploam->omcc_valid && (!activate || ploam->omcc != port)) {
		ret = econet_gpon_omcc_set(gpon, ploam->omcc, false);
		if (ret)
			return ret;

		ploam->omcc_valid = false;
	}

	if (!activate)
		return 0;

	ret = econet_gpon_omcc_set(gpon, port, true);
	if (ret)
		return ret;

	ploam->omcc = port;
	ploam->omcc_valid = true;

	return 0;
}

static int ploam_configure_port_handle(struct econet_gpon *gpon,
				       const struct pon_gpon_ploam_down *msg,
				       bool first)
{
	int ret;

	if (!first)
		return 0;

	ret = ploam_omcc_change(gpon, msg->configure_port_id.port_id,
				msg->configure_port_id.activate);
	econet_gpon_omcc_report(gpon);

	return ret;
}

static int ploam_request_key_handle(struct econet_gpon *gpon,
				    const struct pon_gpon_ploam_down *msg,
				    bool first)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	ret = get_random_bytes_wait(ploam->key, sizeof(ploam->key));
	if (ret)
		return ret;

	econet_gpon_hw_key_load(gpon, ploam->key);
	ploam_tx_purge(ploam, PON_GPON_PLOAM_UP_ENCRYPTION_KEY);
	ret = ploam_key_send(gpon, PON_GPON_PLOAM_KEY_FRAG_FIRST);
	if (!ret)
		ret = ploam_key_send(gpon, PON_GPON_PLOAM_KEY_FRAG_SECOND);

	ploam->key_index++;
	ploam->key_sent = !ret;

	return ret;
}

static int ploam_key_switch_handle(struct econet_gpon *gpon,
				   const struct pon_gpon_ploam_down *msg,
				   bool first)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (!first || !ploam->key_sent || ploam_key_unsent(ploam))
		return 0;

	econet_gpon_hw_key_switch_set(gpon,
				      msg->key_switching_time.superframe);

	return 0;
}

static int ploam_ber_interval_handle(struct econet_gpon *gpon,
				     const struct pon_gpon_ploam_down *msg,
				     bool first)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	int ret;

	if (!first)
		return 0;

	ploam->ber_interval_ms = DIV_ROUND_UP_POW2(msg->ber_interval.interval,
						   ECONET_GPON_FRAMES_PER_MS);
	ret = ploam_ber_start(gpon);
	if (ret)
		ploam->ber_interval_ms = 0;

	return ret;
}

static int ploam_popup_handle(struct econet_gpon *gpon,
			      const struct pon_gpon_ploam_down *msg,
			      bool first)
{
	econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_TO2);

	if (pon_gpon_ploam_onu_id_is_broadcast(msg->onu_id)) {
		econet_gpon_hw_eqd_set(gpon, 0);
		econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_TO1,
					PON_GPON_PLOAM_TO1_MS);
		ploam_state_set(gpon, PON_PLOAM_STATE_O4);
		econet_gpon_hw_tx_set(gpon, true);
		return 0;
	}

	ploam_operation_enter(gpon);
	econet_gpon_hw_tx_set(gpon, true);

	return 0;
}

static int ploam_pon_id_handle(struct econet_gpon *gpon,
			       const struct pon_gpon_ploam_down *msg,
			       bool first)
{
	return 0;
}

static int ploam_pee_handle(struct econet_gpon *gpon,
			    const struct pon_gpon_ploam_down *msg,
			    bool first)
{
	econet_gpon_alarm_set(gpon, PON_ALARM_PEE, true);
	econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_PEE,
				ECONET_GPON_PEE_MS);

	return 0;
}

#define PLOAM_ST(state)		BIT(PON_PLOAM_STATE_##state)
#define PLOAM_ST_RANGED		(PLOAM_ST(O4) | PLOAM_ST(O5) | PLOAM_ST(O6))
#define PLOAM_ST_ANY		GENMASK(PON_PLOAM_STATE_O7, PON_PLOAM_STATE_O1)

static const struct ploam_handler ploam_handlers[] = {
	{
		.msg_id = PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD,
		.handle = ploam_overhead_handle,
		.states = PLOAM_ST(O2),
		.broadcast = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_EXTENDED_BURST_LENGTH,
		.handle = ploam_burst_length_handle,
		.states = PLOAM_ST(O3),
		.broadcast = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID,
		.handle = ploam_assign_onu_id_handle,
		.states = PLOAM_ST(O3),
		.broadcast = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_RANGING_TIME,
		.handle = ploam_ranging_time_handle,
		.states = PLOAM_ST(O4) | PLOAM_ST(O5),
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_DEACTIVATE,
		.handle = ploam_deactivate_handle,
		.states = PLOAM_ST_RANGED,
		.broadcast = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_DISABLE_SN,
		.handle = ploam_disable_handle,
		.states = PLOAM_ST_ANY,
		.broadcast = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
		.handle = ploam_encrypted_port_handle,
		.states = PLOAM_ST(O5),
		.acknowledged = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD,
		.handle = ploam_password_handle,
		.states = PLOAM_ST(O5),
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID,
		.handle = ploam_assign_alloc_handle,
		.states = PLOAM_ST(O5),
		.acknowledged = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
		.handle = ploam_configure_port_handle,
		.states = PLOAM_ST(O5),
		.acknowledged = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_REQUEST_KEY,
		.handle = ploam_request_key_handle,
		.states = PLOAM_ST(O5),
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME,
		.handle = ploam_key_switch_handle,
		.states = PLOAM_ST(O5),
		.acknowledged = true,
		.broadcast = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_BER_INTERVAL,
		.handle = ploam_ber_interval_handle,
		.states = PLOAM_ST(O5),
		.acknowledged = true,
		.broadcast = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_POPUP,
		.handle = ploam_popup_handle,
		.states = PLOAM_ST(O6),
		.broadcast = true,
		.directed = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_PON_ID,
		.handle = ploam_pon_id_handle,
		.states = PLOAM_ST_ANY,
		.broadcast = true,
	}, {
		.msg_id = PON_GPON_PLOAM_DOWN_PEE,
		.handle = ploam_pee_handle,
		.states = PLOAM_ST(O5),
		.broadcast = true,
	},
};

static const struct ploam_handler *ploam_handler_get(u8 msg_id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ploam_handlers); i++) {
		if (ploam_handlers[i].msg_id == msg_id)
			return &ploam_handlers[i];
	}

	return NULL;
}

static bool ploam_onu_id_match(const struct econet_gpon *gpon, u8 onu_id)
{
	return pon_gpon_ploam_onu_id_is_broadcast(onu_id) ||
	       onu_id == gpon->ploam.onu_id;
}

static bool ploam_addressed(const struct ploam_handler *handler, u8 onu_id)
{
	if (pon_gpon_ploam_onu_id_is_broadcast(onu_id))
		return handler->broadcast;

	return handler->directed;
}

static void ploam_rx_count(struct econet_gpon *gpon,
			   const struct pon_gpon_ploam_down *msg)
{
	struct econet_gpon_ploam_stats *stats = &gpon->ploam.stats;

	stats->rx_ploam++;

	switch (msg->msg_id) {
	case PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD:
	case PON_GPON_PLOAM_DOWN_EXTENDED_BURST_LENGTH:
		stats->rx_burst_profile++;
		break;
	case PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID:
		stats->rx_assign_onu_id++;
		break;
	case PON_GPON_PLOAM_DOWN_RANGING_TIME:
		stats->rx_ranging_time++;
		break;
	case PON_GPON_PLOAM_DOWN_DEACTIVATE:
		stats->rx_deactivate_onu_id++;
		break;
	case PON_GPON_PLOAM_DOWN_DISABLE_SN:
		if (ploam_serial_match(gpon, msg->disable_sn.sn))
			stats->rx_disable_serial_number++;
		break;
	case PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD:
		stats->rx_request_registration++;
		break;
	case PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID:
		stats->rx_assign_alloc_id++;
		break;
	case PON_GPON_PLOAM_DOWN_REQUEST_KEY:
		stats->rx_key_control++;
		break;
	case PON_GPON_PLOAM_DOWN_PON_ID:
		stats->rx_pon_id++;
		break;
	default:
		break;
	}
}

static bool ploam_repeated(const struct pon_gpon_ploam_down *msg)
{
	switch (msg->msg_id) {
	case PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD:
	case PON_GPON_PLOAM_DOWN_REQUEST_KEY:
	case PON_GPON_PLOAM_DOWN_PEE:
	case PON_GPON_PLOAM_DOWN_PON_ID:
		return false;
	default:
		return true;
	}
}

static bool ploam_copy_first(struct econet_gpon_ploam *ploam,
			     const struct pon_gpon_ploam_down *msg,
			     ktime_t rx_time)
{
	s64 age = ktime_ms_delta(rx_time, ploam->last_time);

	if (!ploam_repeated(msg))
		return true;

	if (ploam->repeats && ploam->repeats < ECONET_GPON_PLOAM_REPEAT &&
	    age < ECONET_GPON_PLOAM_COPY_MS &&
	    !memcmp(&ploam->last, msg, sizeof(*msg))) {
		ploam->repeats++;
		return false;
	}

	ploam->last = *msg;
	ploam->last_time = rx_time;
	ploam->repeats = 1;

	return true;
}

void econet_gpon_ploam_rx(struct econet_gpon *gpon, const u8 *body,
			  ktime_t rx_time)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;
	const struct ploam_handler *handler;
	struct pon_gpon_ploam_down msg;
	bool first;
	int err;

	if (!ploam->running)
		return;

	err = pon_gpon_ploam_down_parse(body, PON_GPON_PLOAM_BODY_LEN, &msg);
	if (err && err != -EOPNOTSUPP)
		return;

	if (!ploam_onu_id_match(gpon, msg.onu_id))
		return;

	ploam_rx_count(gpon, &msg);
	if (err) {
		ploam->stats.rx_unknown++;
		return;
	}

	handler = ploam_handler_get(msg.msg_id);
	if (!handler || !ploam_addressed(handler, msg.onu_id))
		return;

	if (!(handler->states & BIT(ploam->state)))
		return;

	first = ploam_copy_first(ploam, &msg, rx_time);
	if (handler->handle(gpon, &msg, first)) {
		ploam->repeats = 0;
		return;
	}

	if (handler->acknowledged)
		ploam_ack_send(gpon, body);
}

void econet_gpon_ploam_sn_request(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (ploam->running && ploam->state == PON_PLOAM_STATE_O3)
		ploam->sn_requested = true;
}

void econet_gpon_ploam_queue_run(struct econet_gpon *gpon)
{
	struct econet_gpon_msg msg;

	while (kfifo_get(&gpon->rx_fifo, &msg)) {
		if (msg.sn_request)
			econet_gpon_ploam_sn_request(gpon);
		else
			econet_gpon_ploam_rx(gpon, msg.body, msg.rx_time);
	}
}

void econet_gpon_ploam_timeout(struct econet_gpon *gpon,
			       enum econet_gpon_timer timer)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (!ploam->running)
		return;

	switch (timer) {
	case ECONET_GPON_TIMER_TO1:
		if (ploam->state != PON_PLOAM_STATE_O3 &&
		    ploam->state != PON_PLOAM_STATE_O4)
			break;

		econet_gpon_alarm_set(gpon, PON_ALARM_SUF, true);
		ploam_standby_enter(gpon);
		if (++ploam->to1_count < ECONET_GPON_TO1_MAX)
			break;

		ploam->to1_count = 0;
		econet_gpon_restart(gpon);
		break;
	case ECONET_GPON_TIMER_TO2:
		if (ploam->state != PON_PLOAM_STATE_O6)
			break;

		ploam_initial_enter(gpon);
		econet_gpon_restart(gpon);
		break;
	case ECONET_GPON_TIMER_BER:
		if (ploam->state != PON_PLOAM_STATE_O5)
			break;

		ploam_rei_send(gpon);
		ploam_ber_next(gpon);
		break;
	case ECONET_GPON_TIMER_PEE:
		econet_gpon_alarm_set(gpon, PON_ALARM_PEE, false);
		break;
	case ECONET_GPON_TIMER_PEE_TX:
		if (ploam->state != PON_PLOAM_STATE_O5)
			break;

		ploam_pee_send(gpon);
		econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_PEE_TX,
					ECONET_GPON_PEE_TX_MS);
		break;
	case ECONET_GPON_TIMER_TX:
		ploam_tx_resume(gpon);
		break;
	default:
		break;
	}
}

void econet_gpon_ploam_link(struct econet_gpon *gpon, bool up)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	if (!ploam->running)
		return;

	ploam->link = up;

	switch (ploam->state) {
	case PON_PLOAM_STATE_O1:
		if (up)
			ploam_state_set(gpon, PON_PLOAM_STATE_O2);
		break;
	case PON_PLOAM_STATE_O2:
	case PON_PLOAM_STATE_O3:
	case PON_PLOAM_STATE_O4:
		if (!up)
			ploam_initial_enter(gpon);
		break;
	case PON_PLOAM_STATE_O5:
		if (up)
			break;

		econet_gpon_hw_tx_set(gpon, false);
		ploam_tx_drop(gpon);
		econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_BER);
		econet_gpon_timer_stop(gpon, ECONET_GPON_TIMER_PEE_TX);
		econet_gpon_timer_start(gpon, ECONET_GPON_TIMER_TO2,
					PON_GPON_PLOAM_TO2_MS);
		ploam_state_set(gpon, PON_PLOAM_STATE_O6);
		break;
	default:
		break;
	}
}

void econet_gpon_ploam_disable(struct econet_gpon *gpon)
{
	gpon->ploam.disabled = true;
	WRITE_ONCE(gpon->ploam.state, PON_PLOAM_STATE_O7);
	econet_gpon_state_report(gpon, PON_PLOAM_STATE_O7);
}

void econet_gpon_ploam_start(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	ploam->running = true;
	ploam->link = false;
	ploam->to1_count = 0;
	ploam->repeats = 0;

	if (ploam->disabled)
		ploam_state_set(gpon, PON_PLOAM_STATE_O7);
	else
		ploam_state_set(gpon, PON_PLOAM_STATE_O1);
}

void econet_gpon_ploam_stop(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	ploam->link = false;

	switch (ploam->state) {
	case PON_PLOAM_STATE_O2:
	case PON_PLOAM_STATE_O3:
	case PON_PLOAM_STATE_O4:
		ploam_initial_enter(gpon);
		break;
	case PON_PLOAM_STATE_O5:
	case PON_PLOAM_STATE_O6:
		ploam_standby_enter(gpon);
		break;
	default:
		break;
	}

	ploam->running = false;
}

void econet_gpon_ploam_stats_get(struct econet_gpon *gpon,
				 struct pon_tc_stats *stats)
{
	const struct econet_gpon_ploam_stats *src = &gpon->ploam.stats;
	struct pon_ploam_ds_stats *ds = &stats->ploam_ds;
	struct pon_ploam_us_stats *us = &stats->ploam_us;

	ds->rx_ploam = src->rx_ploam;
	ds->rx_burst_profile = src->rx_burst_profile;
	ds->rx_ranging_time = src->rx_ranging_time;
	ds->rx_deactivate_onu_id = src->rx_deactivate_onu_id;
	ds->rx_disable_serial_number = src->rx_disable_serial_number;
	ds->rx_request_registration = src->rx_request_registration;
	ds->rx_assign_alloc_id = src->rx_assign_alloc_id;
	ds->rx_key_control = src->rx_key_control;
	ds->rx_assign_onu_id = src->rx_assign_onu_id;

	us->tx_ploam = src->tx_ploam +
		       (u32)atomic_read(&src->tx_dying_gasp);
	us->tx_registration = src->tx_registration;
	us->tx_key_report = src->tx_key_report;
	us->tx_acknowledge = src->tx_acknowledge;

	stats->gtc.rx_unknown_ploam = src->rx_unknown;
	stats->gtc.tx_ploam_unsent = src->tx_unsent;
}

void econet_gpon_ploam_init(struct econet_gpon *gpon)
{
	struct econet_gpon_ploam *ploam = &gpon->ploam;

	ploam->state = PON_PLOAM_STATE_O1;
	ploam->onu_id = PON_GPON_PLOAM_ONU_ID_UNASSIGNED;
}
