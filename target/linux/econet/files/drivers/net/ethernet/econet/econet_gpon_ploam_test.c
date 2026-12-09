// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 */

#include <kunit/test.h>
#include <linux/module.h>
#include <linux/dev_printk.h>
#include <linux/ktime.h>
#include <linux/random.h>
#include <linux/unaligned.h>
#include <net/pon.h>

#include "econet_gpon.h"

static ktime_t t_now(void);

#define ktime_get()	t_now()

#include "econet_gpon_gtc.c"
#include "econet_gpon_ploam.c"

#define T_ONU_ID		5
#define T_OTHER_ONU_ID		6
#define T_EQD			0x00012345
#define T_EQD_NEXT		0x00012355
#define T_ALLOC_ID		0x400
#define T_ALLOC_ID_OTHER_ONU	200
#define T_PORT_ID		0x123
#define T_PORT_SHIFT		4
#define T_ALLOC_TYPE_DBA	2
#define T_SUPERFRAME		0x00100000
#define T_BER_FRAMES		8000
#define T_BER_MS		1000
#define T_BER_SHORT_FRAMES	4
#define T_BER_LATE_MS		3
#define T_BER_MISSED_MS		2500
#define T_BIP_FIRST		100
#define T_BIP_SECOND		130
#define T_BIP_THIRD		145
#define T_GTC_LAST		0xfffffff0
#define T_GTC_STEP		0x20
#define T_GTC_WRAP		BIT_ULL(32)
#define T_PRERANGED		0x20
#define T_RANGED		0x10
#define T_MAX_UP		32
#define T_MAX_REPORTS		16
#define T_DATA			2
#define T_FRAME_US		(USEC_PER_MSEC / ECONET_GPON_FRAMES_PER_MS)
#define T_COPY_US		(ECONET_GPON_PLOAM_COPY_MS * USEC_PER_MSEC)
#define T_CONSOLE_STALL_US	6000
#define T_MSG_UNDECODED		0x02
#define T_ACTIVATION_MSGS	(3 * ECONET_GPON_PLOAM_REPEAT)

struct t_up {
	u8 body[PON_GPON_PLOAM_BODY_LEN];
	unsigned int copies;
};

struct t_fake {
	enum pon_ploam_state reports[T_MAX_REPORTS];
	unsigned int timer_ms[ECONET_GPON_NUM_TIMERS];
	bool timer_on[ECONET_GPON_NUM_TIMERS];
	u8 key[PON_GPON_PLOAM_KEY_LEN];
	struct t_up up[T_MAX_UP];
	u32 gtc[ECONET_GPON_NUM_GTC];
	enum pon_ploam_state hw_state;
	enum pon_ploam_state tx_state;
	ktime_t now;
	unsigned int num_reports;
	unsigned int bip_reads;
	unsigned int num_up;
	unsigned int send_room;
	unsigned int overheads;
	bool tx_unsupported;
	unsigned int burst_lengths;
	unsigned int eqd_sets;
	unsigned int eqd_adjusts;
	unsigned int flushes;
	unsigned int resets;
	unsigned int restarts;
	unsigned int assigns;
	unsigned int releases;
	unsigned int encrypts;
	unsigned int encrypt_flushes;
	unsigned int key_loads;
	u32 superframe;
	u32 bip_errors;
	u32 eqd_from;
	u32 eqd;
	int omcc_err;
	int bip_err;
	int alloc_err;
	int default_err;
	u16 default_alloc;
	u16 alloc_id;
	unsigned int omcc_reports;
	unsigned int omcc_sets;
	unsigned int omcc_clears;
	u16 omcc_port;
	u32 alarms;
	u16 port;
	u8 onu_id;
	bool encrypted;
	bool gems_on_encrypted;
	bool omcc_reported;
	bool omcc_on;
	bool gems_on;
	bool send_full;
	bool tx_on;
};

static struct t_fake *t_fake;

static ktime_t t_now(void)
{
	return t_fake->now;
}

static const u8 t_serial[PON_GPON_PLOAM_SN_LEN] = {
	'E', 'C', 'N', 'T', 0x12, 0x34, 0x56, 0x78,
};

static const u8 t_other_serial[PON_GPON_PLOAM_SN_LEN] = {
	'E', 'C', 'N', 'T', 0x12, 0x34, 0x56, 0x79,
};

static const u8 t_password[PON_GPON_PLOAM_PASSWORD_LEN] = {
	'0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
};

void econet_gpon_state_report(struct econet_gpon *gpon,
			      enum pon_ploam_state state)
{
	if (t_fake->num_reports < T_MAX_REPORTS)
		t_fake->reports[t_fake->num_reports++] = state;
}

void econet_gpon_omcc_report(struct econet_gpon *gpon)
{
	t_fake->omcc_reports++;
	t_fake->omcc_reported = t_fake->omcc_on;
}

void econet_gpon_alarm_set(struct econet_gpon *gpon, enum pon_alarm alarm,
			   bool raised)
{
	if (raised)
		t_fake->alarms |= BIT(alarm);
	else
		t_fake->alarms &= ~BIT(alarm);
}

void econet_gpon_timer_start(struct econet_gpon *gpon,
			     enum econet_gpon_timer timer, unsigned int ms)
{
	t_fake->timer_on[timer] = true;
	t_fake->timer_ms[timer] = ms;
}

void econet_gpon_timer_stop(struct econet_gpon *gpon,
			    enum econet_gpon_timer timer)
{
	t_fake->timer_on[timer] = false;
}

int econet_gpon_bip_errors_get(struct econet_gpon *gpon, u32 *errors)
{
	t_fake->bip_reads++;

	if (t_fake->bip_err)
		return t_fake->bip_err;

	*errors = t_fake->bip_errors;

	return 0;
}

u32 econet_gpon_hw_gtc_count_get(struct econet_gpon *gpon,
				 enum econet_gpon_gtc_id id)
{
	return t_fake->gtc[id];
}

void econet_gpon_restart(struct econet_gpon *gpon)
{
	t_fake->restarts++;
}

unsigned int econet_gpon_hw_ploam_send(struct econet_gpon *gpon,
				       const u8 *body, unsigned int copies)
{
	unsigned int room = copies;
	struct t_up *up;

	if (t_fake->send_full)
		room = min(t_fake->send_room, copies);

	if (!room || t_fake->num_up == T_MAX_UP)
		return 0;

	if (t_fake->send_full)
		t_fake->send_room -= room;

	up = &t_fake->up[t_fake->num_up++];
	memcpy(up->body, body, sizeof(up->body));
	up->copies = room;

	return room;
}

void econet_gpon_hw_activation_reset(struct econet_gpon *gpon)
{
	t_fake->resets++;
	t_fake->onu_id = PON_GPON_PLOAM_ONU_ID_UNASSIGNED;
}

void econet_gpon_hw_state_set(struct econet_gpon *gpon,
			      enum pon_ploam_state state)
{
	t_fake->hw_state = state;
}

void econet_gpon_hw_tx_set(struct econet_gpon *gpon, bool on)
{
	if (on)
		gpon->tx_unsupported = t_fake->tx_unsupported;

	t_fake->tx_on = on && !gpon->tx_unsupported;
	t_fake->tx_state = t_fake->hw_state;
}

void econet_gpon_hw_onu_id_set(struct econet_gpon *gpon, u8 onu_id)
{
	t_fake->onu_id = onu_id;
}

void econet_gpon_hw_overhead_set(struct econet_gpon *gpon,
				 const struct pon_gpon_ploam_overhead *msg)
{
	t_fake->overheads++;
}

void econet_gpon_hw_burst_length_set(struct econet_gpon *gpon, u8 preranged,
				     u8 ranged)
{
	t_fake->burst_lengths++;
}

void econet_gpon_hw_eqd_set(struct econet_gpon *gpon, u32 eqd)
{
	t_fake->eqd_sets++;
	t_fake->eqd = eqd;
}

void econet_gpon_hw_eqd_adjust(struct econet_gpon *gpon, u32 from, u32 to)
{
	t_fake->eqd_adjusts++;
	t_fake->eqd_from = from;
	t_fake->eqd = to;
}

void econet_gpon_hw_key_load(struct econet_gpon *gpon, const u8 *key)
{
	t_fake->key_loads++;
	memcpy(t_fake->key, key, sizeof(t_fake->key));
}

void econet_gpon_hw_key_switch_set(struct econet_gpon *gpon, u32 superframe)
{
	t_fake->superframe = superframe;
}

int econet_gpon_alloc_assign(struct econet_gpon *gpon, u16 alloc_id)
{
	t_fake->assigns++;
	t_fake->alloc_id = alloc_id;

	return t_fake->alloc_err;
}

void econet_gpon_alloc_release(struct econet_gpon *gpon, u16 alloc_id)
{
	t_fake->releases++;
	t_fake->alloc_id = alloc_id;
}

int econet_gpon_alloc_default_set(struct econet_gpon *gpon, u8 onu_id)
{
	if (t_fake->default_err)
		return t_fake->default_err;

	t_fake->default_alloc = onu_id;

	return 0;
}

void econet_gpon_alloc_flush(struct econet_gpon *gpon)
{
	t_fake->flushes++;
}

int econet_gpon_port_encrypt(struct econet_gpon *gpon, u16 port,
			     bool encrypted)
{
	t_fake->encrypts++;
	t_fake->port = port;
	t_fake->encrypted = encrypted;

	return 0;
}

void econet_gpon_encrypt_flush(struct econet_gpon *gpon)
{
	t_fake->gems_on_encrypted = t_fake->gems_on;
	t_fake->encrypt_flushes++;
}

int econet_gpon_omcc_set(struct econet_gpon *gpon, u16 port, bool on)
{
	if (t_fake->omcc_err)
		return t_fake->omcc_err;

	if (on)
		t_fake->omcc_sets++;
	else
		t_fake->omcc_clears++;
	t_fake->omcc_port = port;
	t_fake->omcc_on = on;

	return 0;
}

void econet_gpon_gem_ports_set(struct econet_gpon *gpon, bool on)
{
	t_fake->gems_on = on;
}

static struct econet_gpon *t_gpon_get(struct kunit *test)
{
	struct econet_gpon *gpon;

	t_fake = kunit_kzalloc(test, sizeof(*t_fake), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t_fake);
	t_fake->onu_id = PON_GPON_PLOAM_ONU_ID_UNASSIGNED;

	gpon = kunit_kzalloc(test, sizeof(*gpon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gpon);

	econet_gpon_ploam_init(gpon);
	memcpy(gpon->ploam.serial, t_serial, sizeof(t_serial));
	memcpy(gpon->ploam.password, t_password, sizeof(t_password));
	gpon->ploam.serial_set = true;

	return gpon;
}

static void t_wait(unsigned int us)
{
	t_fake->now = ktime_add_us(t_fake->now, us);
}

static void t_rx(struct econet_gpon *gpon, u8 onu_id, u8 msg_id,
		 const u8 *data, size_t len, unsigned int copies)
{
	u8 body[PON_GPON_PLOAM_BODY_LEN] = { onu_id, msg_id };

	if (len)
		memcpy(body + T_DATA, data, len);

	while (copies--) {
		econet_gpon_ploam_rx(gpon, body, t_fake->now);
		t_wait(T_FRAME_US);
	}
}

static void t_rx_sn(struct econet_gpon *gpon, u8 msg_id, u8 first,
		    const u8 *serial)
{
	u8 data[PON_GPON_PLOAM_SN_LEN + 1] = { first };

	memcpy(data + 1, serial, PON_GPON_PLOAM_SN_LEN);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST, msg_id, data, sizeof(data),
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_ranging_time(struct econet_gpon *gpon, u32 eqd)
{
	u8 data[sizeof(u8) + sizeof(u32)] = {};

	put_unaligned_be32(eqd, data + 1);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_RANGING_TIME, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_port_copies(struct econet_gpon *gpon, u8 msg_id, u8 flags,
			     unsigned int copies)
{
	u8 data[sizeof(u8) + sizeof(u16)] = { flags };

	put_unaligned_be16(T_PORT_ID << T_PORT_SHIFT, data + 1);
	t_rx(gpon, T_ONU_ID, msg_id, data, sizeof(data), copies);
}

static void t_rx_port(struct econet_gpon *gpon, u8 msg_id, u8 flags)
{
	t_rx_port_copies(gpon, msg_id, flags, ECONET_GPON_PLOAM_REPEAT);
}

static void t_rx_pon_id(struct econet_gpon *gpon, u8 onu_id)
{
	t_rx(gpon, onu_id, PON_GPON_PLOAM_DOWN_PON_ID, NULL, 0, 1);
}

static void t_standby_reach(struct econet_gpon *gpon)
{
	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
}

static void t_serial_number_reach(struct econet_gpon *gpon)
{
	t_standby_reach(gpon);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
}

static void t_ranging_reach(struct econet_gpon *gpon)
{
	t_serial_number_reach(gpon);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID, t_serial);
}

static void t_operation_reach(struct econet_gpon *gpon)
{
	t_ranging_reach(gpon);
	t_rx_ranging_time(gpon, T_EQD);
	t_fake->num_reports = 0;
	t_fake->num_up = 0;
}

static void t_acks_expect(struct kunit *test, const struct econet_gpon *gpon,
			  u8 msg_id)
{
	unsigned int i;

	KUNIT_ASSERT_EQ(test, t_fake->num_up, ECONET_GPON_PLOAM_REPEAT);

	for (i = 0; i < ECONET_GPON_PLOAM_REPEAT; i++) {
		const u8 *body = t_fake->up[i].body;

		KUNIT_EXPECT_EQ(test, t_fake->up[i].copies, 1);
		KUNIT_EXPECT_EQ(test, body[0], T_ONU_ID);
		KUNIT_EXPECT_EQ(test, body[1], PON_GPON_PLOAM_UP_ACKNOWLEDGE);
		KUNIT_EXPECT_EQ(test, body[2], msg_id);
		KUNIT_EXPECT_EQ(test, body[3], T_ONU_ID);
		KUNIT_EXPECT_EQ(test, body[4], msg_id);
	}
}

static void t_stats_get(struct econet_gpon *gpon, struct pon_tc_stats *stats)
{
	memset(stats, 0xff, sizeof(*stats));
	econet_gpon_ploam_stats_get(gpon, stats);
}

static void gpon_ploam_activation_test(struct kunit *test)
{
	static const enum pon_ploam_state want[] = {
		PON_PLOAM_STATE_O1, PON_PLOAM_STATE_O2, PON_PLOAM_STATE_O3,
		PON_PLOAM_STATE_O4, PON_PLOAM_STATE_O5,
	};
	const u8 burst[] = { T_PRERANGED, T_RANGED };
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_serial_number_reach(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_fake->overheads, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->tx_on);
	KUNIT_EXPECT_EQ(test, t_fake->tx_state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_TO1],
			PON_GPON_PLOAM_TO1_MS);

	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_EXTENDED_BURST_LENGTH, burst, sizeof(burst),
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->burst_lengths, 1);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_EQ(test, t_fake->onu_id, T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->default_alloc, T_ONU_ID);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);

	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->hw_state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_sets, 1);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_adjusts, 0);
	KUNIT_EXPECT_EQ(test, t_fake->eqd, T_EQD);
	KUNIT_EXPECT_TRUE(test, t_fake->gems_on);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	KUNIT_ASSERT_EQ(test, t_fake->num_reports, ARRAY_SIZE(want));
	for (i = 0; i < ARRAY_SIZE(want); i++)
		KUNIT_EXPECT_EQ(test, t_fake->reports[i], want[i]);
}

static void gpon_ploam_default_alloc_refused_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_serial_number_reach(gpon);
	t_fake->default_err = -EBUSY;
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, gpon->ploam.onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_EQ(test, t_fake->onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, ECONET_GPON_PLOAM_REPEAT);

	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_sets, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);

	t_fake->default_err = 0;
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_EQ(test, t_fake->default_alloc, T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_foreign_serial_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_serial_number_reach(gpon);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID,
		t_other_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID,
		PON_GPON_PLOAM_ONU_ID_RESERVED, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_fake->onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
}

static void gpon_ploam_burst_length_late_test(struct kunit *test)
{
	const u8 burst[] = { T_PRERANGED, T_RANGED };
	struct econet_gpon *gpon = t_gpon_get(test);

	t_serial_number_reach(gpon);
	econet_gpon_ploam_sn_request(gpon);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_EXTENDED_BURST_LENGTH, burst, sizeof(burst),
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->burst_lengths, 0);
}

static void gpon_ploam_to1_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_ranging_reach(gpon);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_EQ(test, t_fake->onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);
	KUNIT_EXPECT_EQ(test, t_fake->flushes, 1);

	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
}

static void t_to1_expire(struct econet_gpon *gpon, unsigned int count)
{
	while (count--) {
		t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
		     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0,
		     ECONET_GPON_PLOAM_REPEAT);
		econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	}
}

static void gpon_ploam_tx_unsupported_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_standby_reach(gpon);
	t_fake->tx_unsupported = true;
	t_fake->num_reports = 0;
	t_to1_expire(gpon, ECONET_GPON_TO1_MAX);

	KUNIT_ASSERT_EQ(test, t_fake->num_reports, 2);
	KUNIT_EXPECT_EQ(test, t_fake->reports[0], PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_fake->reports[1], PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->overheads, 1);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
}

static void gpon_ploam_to1_restart_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_standby_reach(gpon);
	t_to1_expire(gpon, ECONET_GPON_TO1_MAX - 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);

	t_to1_expire(gpon, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 1);

	t_to1_expire(gpon, ECONET_GPON_TO1_MAX - 1);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 1);

	t_to1_expire(gpon, 1);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 2);
}

static void gpon_ploam_to1_clear_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_standby_reach(gpon);
	t_to1_expire(gpon, ECONET_GPON_TO1_MAX - 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.to1_count, ECONET_GPON_TO1_MAX - 1);

	econet_gpon_ploam_stop(gpon);
	econet_gpon_ploam_start(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.to1_count, 0);

	econet_gpon_ploam_link(gpon, true);
	t_to1_expire(gpon, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.to1_count, 1);

	t_operation_reach(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, gpon->ploam.to1_count, 0);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
}

static void gpon_ploam_suf_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_standby_reach(gpon);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);

	t_to1_expire(gpon, 1);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_SUF));

	econet_gpon_ploam_stop(gpon);
	econet_gpon_ploam_start(gpon);
	econet_gpon_ploam_link(gpon, true);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_SUF));

	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ONU_ID, T_ONU_ID, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_SUF));

	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO1);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);
}

static void t_rx_pee(struct econet_gpon *gpon, u8 onu_id)
{
	t_rx(gpon, onu_id, PON_GPON_PLOAM_DOWN_PEE, NULL, 0, 1);
}

static void gpon_ploam_pee_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_ranging_reach(gpon);
	t_rx_pee(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);

	t_rx_ranging_time(gpon, T_EQD);
	t_rx_pee(gpon, T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);

	t_rx_pee(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_PEE));
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_PEE],
			ECONET_GPON_PEE_MS);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_fake->timer_on[ECONET_GPON_TIMER_PEE] = false;
	t_rx_pee(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE]);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_PEE);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);
}

static void t_pee_up_expect(struct kunit *test, struct econet_gpon *gpon,
			    unsigned int want)
{
	t_fake->num_up = 0;
	t_fake->timer_on[ECONET_GPON_TIMER_PEE_TX] = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_PEE_TX);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE_TX]);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, want);
	if (!want)
		return;

	KUNIT_EXPECT_EQ(test, t_fake->up[0].copies, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[0], T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[1], PON_GPON_PLOAM_UP_PEE);
}

static void gpon_ploam_pee_up_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	atomic_set(&gpon->tx_refused, 1);
	t_operation_reach(gpon);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE_TX]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_PEE_TX],
			ECONET_GPON_PEE_TX_MS);
	t_pee_up_expect(test, gpon, 0);

	atomic_set(&gpon->tx_refused, 1);
	t_pee_up_expect(test, gpon, 1);
	t_pee_up_expect(test, gpon, 0);

	atomic_set(&gpon->tx_refused, 1);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE_TX]);
	t_fake->num_up = 0;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_PEE_TX);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE_TX]);
}

static void gpon_ploam_pee_drop_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_pee(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_PEE));

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_EQ(test, t_fake->alarms, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_PEE]);
}

static void gpon_ploam_los_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_serial_number_reach(gpon);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);

	econet_gpon_ploam_link(gpon, true);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
}

static void gpon_ploam_popup_directed_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_TO2],
			PON_GPON_PLOAM_TO2_MS);
	KUNIT_EXPECT_EQ(test, t_fake->flushes, 0);
	KUNIT_EXPECT_TRUE(test, t_fake->gems_on);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);

	econet_gpon_ploam_link(gpon, true);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);

	t_rx(gpon, T_OTHER_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_TRUE(test, t_fake->tx_on);
	KUNIT_EXPECT_EQ(test, t_fake->tx_state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_EQ(test, gpon->ploam.onu_id, T_ONU_ID);
	KUNIT_EXPECT_TRUE(test, t_fake->gems_on);
}

static void gpon_ploam_popup_broadcast_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	econet_gpon_ploam_link(gpon, false);
	econet_gpon_ploam_link(gpon, true);

	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST, PON_GPON_PLOAM_DOWN_POPUP,
	     NULL, 0, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO2]);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TO1]);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_sets, 2);
	KUNIT_EXPECT_EQ(test, t_fake->eqd, 0);
	KUNIT_EXPECT_TRUE(test, t_fake->tx_on);
	KUNIT_EXPECT_EQ(test, t_fake->tx_state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_TRUE(test, t_fake->gems_on);

	t_rx_ranging_time(gpon, T_EQD_NEXT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->eqd, T_EQD_NEXT);
}

static void gpon_ploam_to2_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	econet_gpon_ploam_link(gpon, false);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TO2);

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.onu_id,
			PON_GPON_PLOAM_ONU_ID_UNASSIGNED);
	KUNIT_EXPECT_EQ(test, t_fake->flushes, 1);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 1);
	KUNIT_ASSERT_EQ(test, t_fake->num_reports, 2);
	KUNIT_EXPECT_EQ(test, t_fake->reports[0], PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_EQ(test, t_fake->reports[1], PON_PLOAM_STATE_O1);
}

static void gpon_ploam_eqd_update_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_ranging_time(gpon, T_EQD_NEXT);

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_sets, 1);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_adjusts, 1);
	KUNIT_EXPECT_EQ(test, t_fake->eqd_from, T_EQD);
	KUNIT_EXPECT_EQ(test, t_fake->eqd, T_EQD_NEXT);
}

static void gpon_ploam_deactivate_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx(gpon, T_OTHER_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->flushes, 1);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);
	KUNIT_ASSERT_EQ(test, t_fake->num_reports, 1);
	KUNIT_EXPECT_EQ(test, t_fake->reports[0], PON_PLOAM_STATE_O2);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
}

static void gpon_ploam_encryption_reset_test(struct kunit *test)
{
	static const u8 zero_key[PON_GPON_PLOAM_KEY_LEN];
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
		  BIT(1) | BIT(0));
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.key_index, 1);

	econet_gpon_ploam_link(gpon, false);
	econet_gpon_ploam_link(gpon, true);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->encrypt_flushes, 0);
	KUNIT_EXPECT_EQ(test, gpon->ploam.key_index, 1);
	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 1);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0,
	     ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->encrypt_flushes, 1);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on_encrypted);
	KUNIT_EXPECT_EQ(test, gpon->ploam.key_index, 0);
	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 2);
	KUNIT_EXPECT_MEMEQ(test, gpon->ploam.key, zero_key, sizeof(zero_key));
	KUNIT_EXPECT_MEMEQ(test, t_fake->key, zero_key, sizeof(zero_key));
}

static void gpon_ploam_disable_initial_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_other_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);
	KUNIT_EXPECT_TRUE(test, gpon->ploam.disabled);

	econet_gpon_ploam_link(gpon, true);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_ALLOW_ONE, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_FALSE(test, gpon->ploam.disabled);
}

static void gpon_ploam_disable_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_other_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);
	KUNIT_EXPECT_TRUE(test, gpon->ploam.disabled);
	KUNIT_EXPECT_FALSE(test, t_fake->tx_on);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);

	econet_gpon_ploam_stop(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);
	t_standby_reach(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_ALLOW_ONE, t_other_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_ALLOW_ONE, t_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_FALSE(test, gpon->ploam.disabled);
	KUNIT_EXPECT_EQ(test, t_fake->restarts, 0);
}

static void gpon_ploam_enable_all_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_disable(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);

	t_standby_reach(gpon);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O7);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_ALLOW_ALL, t_other_serial);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);
}

static void gpon_ploam_stop_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	econet_gpon_ploam_stop(gpon);

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
	KUNIT_EXPECT_FALSE(test, t_fake->gems_on);
	KUNIT_ASSERT_EQ(test, t_fake->num_reports, 2);
	KUNIT_EXPECT_EQ(test, t_fake->reports[0], PON_PLOAM_STATE_O2);
	KUNIT_EXPECT_EQ(test, t_fake->reports[1], PON_PLOAM_STATE_O1);

	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O1);
}

static void gpon_ploam_alloc_test(struct kunit *test)
{
	u8 data[sizeof(u16) + sizeof(u8)] = {};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	put_unaligned_be16(T_ALLOC_ID << T_PORT_SHIFT, data);
	data[sizeof(u16)] = PON_GPON_PLOAM_ALLOC_GEM;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	KUNIT_EXPECT_EQ(test, t_fake->assigns, 1);
	KUNIT_EXPECT_EQ(test, t_fake->alloc_id, T_ALLOC_ID);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID);

	t_fake->num_up = 0;
	data[sizeof(u16)] = PON_GPON_PLOAM_ALLOC_DEALLOCATE;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	KUNIT_EXPECT_EQ(test, t_fake->releases, 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID);
}

static void gpon_ploam_alloc_refused_test(struct kunit *test)
{
	u8 data[sizeof(u16) + sizeof(u8)] = {};
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	put_unaligned_be16(T_ALLOC_ID << T_PORT_SHIFT, data);
	data[sizeof(u16)] = T_ALLOC_TYPE_DBA;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->assigns, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_fake->alloc_err = -ENOSPC;
	data[sizeof(u16)] = PON_GPON_PLOAM_ALLOC_GEM;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->assigns, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_fake->alloc_err = 0;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->assigns, ECONET_GPON_PLOAM_REPEAT + 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID);
}

static void t_rx_alloc(struct econet_gpon *gpon, u16 alloc_id, u8 type)
{
	u8 data[sizeof(u16) + sizeof(u8)] = {};

	put_unaligned_be16(alloc_id << T_PORT_SHIFT, data);
	data[sizeof(u16)] = type;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_alloc_default_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_alloc(gpon, T_ALLOC_ID_OTHER_ONU, PON_GPON_PLOAM_ALLOC_GEM);
	t_rx_alloc(gpon, PON_GPON_ALLOC_ID_SN_REQUEST,
		   PON_GPON_PLOAM_ALLOC_GEM);
	t_rx_alloc(gpon, PON_GPON_ALLOC_ID_UNASSIGNED,
		   PON_GPON_PLOAM_ALLOC_DEALLOCATE);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_rx_alloc(gpon, T_ONU_ID, PON_GPON_PLOAM_ALLOC_GEM);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID);

	t_fake->num_up = 0;
	t_rx_alloc(gpon, T_ONU_ID, PON_GPON_PLOAM_ALLOC_DEALLOCATE);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID);
	KUNIT_EXPECT_EQ(test, t_fake->assigns, 0);
	KUNIT_EXPECT_EQ(test, t_fake->releases, 0);
}

static void gpon_ploam_omcc_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0));

	KUNIT_EXPECT_TRUE(test, t_fake->omcc_on);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_port, T_PORT_ID);
	KUNIT_EXPECT_TRUE(test, gpon->ploam.omcc_valid);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->omcc_reported);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);

	t_fake->num_up = 0;
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->omcc_on);
	KUNIT_EXPECT_FALSE(test, gpon->ploam.omcc_valid);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 2);
	KUNIT_EXPECT_FALSE(test, t_fake->omcc_reported);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);
}

static void gpon_ploam_omcc_repeat_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0));
	KUNIT_EXPECT_EQ(test, t_fake->omcc_sets, 1);

	t_fake->num_up = 0;
	t_wait(T_COPY_US);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0));
	KUNIT_EXPECT_EQ(test, t_fake->omcc_sets, 2);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_clears, 0);
	KUNIT_EXPECT_TRUE(test, t_fake->omcc_on);
	KUNIT_EXPECT_TRUE(test, gpon->ploam.omcc_valid);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);
}

static void gpon_ploam_omcc_refused_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_fake->omcc_err = -EIO;
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0));

	KUNIT_EXPECT_FALSE(test, gpon->ploam.omcc_valid);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_FALSE(test, t_fake->omcc_reported);

	t_fake->omcc_err = 0;
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0));
	KUNIT_EXPECT_TRUE(test, gpon->ploam.omcc_valid);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);
}

static void gpon_ploam_encrypted_port_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
		  BIT(1) | BIT(0));

	KUNIT_EXPECT_EQ(test, t_fake->encrypts, 1);
	KUNIT_EXPECT_EQ(test, t_fake->port, T_PORT_ID);
	KUNIT_EXPECT_TRUE(test, t_fake->encrypted);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID);
}

static void gpon_ploam_password_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);

	KUNIT_ASSERT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].copies, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[0], T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[1],
			PON_GPON_PLOAM_UP_PASSWORD);
	KUNIT_EXPECT_MEMEQ(test, t_fake->up[0].body + T_DATA, t_password,
			   sizeof(t_password));

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, 2);
	KUNIT_EXPECT_EQ(test, t_fake->up[1].body[1],
			PON_GPON_PLOAM_UP_PASSWORD);
}

static void gpon_ploam_copy_window_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	t_wait(T_CONSOLE_STALL_US);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_sets, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 2);

	t_wait(T_COPY_US);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_sets, 2);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 3);
}

static void gpon_ploam_request_once_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 2);
	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 2);
	KUNIT_ASSERT_EQ(test, t_fake->num_up,
			2 * PON_GPON_PLOAM_KEY_FRAGMENTS);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[2], 0);
	KUNIT_EXPECT_EQ(test,
			t_fake->up[PON_GPON_PLOAM_KEY_FRAGMENTS].body[2], 1);

	t_fake->num_up = 0;
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 2);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
			 ECONET_GPON_PLOAM_REPEAT - 1);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_sets, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 2 + ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_copy_refused_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_gpon_ploam_down last;
	u8 repeats;

	t_ranging_reach(gpon);
	last = gpon->ploam.last;
	repeats = gpon->ploam.repeats;
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	KUNIT_EXPECT_MEMEQ(test, &gpon->ploam.last, &last, sizeof(last));
	KUNIT_EXPECT_EQ(test, gpon->ploam.repeats, repeats);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_rx_ranging_time(gpon, T_EQD);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
			 ECONET_GPON_PLOAM_REPEAT - 1);

	KUNIT_EXPECT_TRUE(test, gpon->ploam.omcc_valid);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_port, T_PORT_ID);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, ECONET_GPON_PLOAM_REPEAT - 1);
}

static void gpon_ploam_copy_interleave_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_UPSTREAM_OVERHEAD, NULL, 0, 1);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
			 ECONET_GPON_PLOAM_REPEAT - 1);

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_TRUE(test, gpon->ploam.omcc_valid);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);

	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 2);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, ECONET_GPON_PLOAM_REPEAT + 1);
}

static void gpon_ploam_pon_id_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_standby_reach(gpon);
	t_rx_pon_id(gpon, T_ONU_ID);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.rx_pon_id, 0);

	t_rx_pon_id(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.rx_pon_id, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O2);

	t_operation_reach(gpon);
	t_rx_pon_id(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	KUNIT_EXPECT_EQ(test, gpon->ploam.stats.rx_pon_id, 2);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_EQ(test, t_fake->num_reports, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
}

static void gpon_ploam_pon_id_interleave_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	t_rx_pon_id(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
			 ECONET_GPON_PLOAM_REPEAT - 1);

	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);
}

static void gpon_ploam_pee_interleave_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID,
			 BIT(0), 1);
	t_rx_pee(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID, BIT(0),
			 ECONET_GPON_PLOAM_REPEAT - 1);

	KUNIT_EXPECT_EQ(test, t_fake->alarms, BIT(PON_ALARM_PEE));
	KUNIT_EXPECT_EQ(test, t_fake->omcc_reports, 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_CONFIGURE_PORT_ID);
}

static void gpon_ploam_key_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];
	unsigned int i;

	t_operation_reach(gpon);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);

	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 1);
	KUNIT_EXPECT_MEMEQ(test, t_fake->key, gpon->ploam.key,
			   sizeof(t_fake->key));
	KUNIT_ASSERT_EQ(test, t_fake->num_up, PON_GPON_PLOAM_KEY_FRAGMENTS);

	for (i = 0; i < PON_GPON_PLOAM_KEY_FRAGMENTS; i++) {
		const struct t_up *up = &t_fake->up[i];

		KUNIT_EXPECT_EQ(test, up->copies, ECONET_GPON_PLOAM_REPEAT);
		KUNIT_EXPECT_EQ(test, up->body[1],
				PON_GPON_PLOAM_UP_ENCRYPTION_KEY);
		KUNIT_EXPECT_EQ(test, up->body[2], 0);
		KUNIT_EXPECT_EQ(test, up->body[3], i);
		KUNIT_EXPECT_MEMEQ(test, up->body + 4,
				   gpon->ploam.key +
				   i * PON_GPON_PLOAM_KEY_FRAGMENT_LEN,
				   PON_GPON_PLOAM_KEY_FRAGMENT_LEN);
	}

	t_fake->num_up = 0;
	put_unaligned_be32(T_SUPERFRAME, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, T_SUPERFRAME);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME);

	t_fake->num_up = 0;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 2);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, PON_GPON_PLOAM_KEY_FRAGMENTS);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[2], 1);
}

static void t_rx_key_switch(struct econet_gpon *gpon, u8 onu_id,
			    u32 superframe)
{
	u8 data[sizeof(u32)];

	put_unaligned_be32(superframe, data);
	t_rx(gpon, onu_id, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_key_switch_no_key_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, 0);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME);

	t_fake->num_up = 0;
	t_rx_key_switch(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST, T_SUPERFRAME);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, 0);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[0], T_ONU_ID);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[1],
			PON_GPON_PLOAM_UP_ACKNOWLEDGE);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[3],
			PON_GPON_PLOAM_ONU_ID_BROADCAST);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	t_rx_key_switch(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
			T_SUPERFRAME + 1);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, T_SUPERFRAME + 1);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0, 1);
	t_operation_reach(gpon);
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME + 2);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, T_SUPERFRAME + 1);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME);
}

static void gpon_ploam_key_switch_queued_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_fake->send_full = true;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued,
			PON_GPON_PLOAM_KEY_FRAGMENTS + ECONET_GPON_PLOAM_REPEAT);

	t_fake->send_room = 1;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME + 1);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, 0);

	t_fake->send_room = ECONET_GPON_PLOAM_REPEAT;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued,
			1 + 2 * ECONET_GPON_PLOAM_REPEAT);
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME + 2);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, T_SUPERFRAME + 2);

	t_fake->num_up = 0;
	t_fake->send_full = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 1 + 3 * ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_key_lost_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(gpon);
	t_fake->send_full = true;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	for (i = 0; i < ECONET_GPON_TX_TRIES; i++)
		econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);

	t_fake->send_full = false;
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, 0);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME);
}

static void gpon_ploam_key_copies_lost_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(gpon);
	t_fake->send_full = true;
	t_fake->send_room = PON_GPON_PLOAM_KEY_FRAGMENTS *
			    ECONET_GPON_PLOAM_REPEAT - 1;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 1);
	for (i = 0; i < ECONET_GPON_TX_TRIES; i++)
		econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);

	t_fake->num_up = 0;
	t_fake->send_full = false;
	t_rx_key_switch(gpon, T_ONU_ID, T_SUPERFRAME);
	KUNIT_EXPECT_EQ(test, t_fake->superframe, T_SUPERFRAME);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_KEY_SWITCHING_TIME);
}

static void gpon_ploam_rei_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	t_fake->bip_errors = T_BIP_FIRST;
	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_BER_INTERVAL);

	t_fake->num_up = 0;
	t_fake->bip_errors = T_BIP_SECOND;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);

	KUNIT_ASSERT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].copies, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[1], PON_GPON_PLOAM_UP_REI);
	KUNIT_EXPECT_EQ(test, get_unaligned_be32(t_fake->up[0].body + T_DATA),
			T_BIP_SECOND - T_BIP_FIRST);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[6], 0);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, 2);
	KUNIT_EXPECT_EQ(test, get_unaligned_be32(t_fake->up[1].body + T_DATA),
			0);
	KUNIT_EXPECT_EQ(test, t_fake->up[1].body[6], 1);

	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
}

static void gpon_ploam_ber_interval_round_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	put_unaligned_be32(T_BER_SHORT_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER], 1);

	put_unaligned_be32(T_BER_FRAMES + 1, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS + 1);

	put_unaligned_be32(U32_MAX, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			U32_MAX / ECONET_GPON_FRAMES_PER_MS + 1);
}

static void gpon_ploam_ber_period_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), 1);

	t_wait((T_BER_MS + T_BER_LATE_MS) * USEC_PER_MSEC - T_FRAME_US);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS - T_BER_LATE_MS);

	t_wait((T_BER_MS - T_BER_LATE_MS) * USEC_PER_MSEC);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS);

	t_wait(T_BER_MISSED_MS * USEC_PER_MSEC);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 4);
}

static void gpon_ploam_ber_refused_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	t_fake->bip_reads = 0;
	t_fake->bip_err = -EIO;
	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, t_fake->bip_reads, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
	KUNIT_EXPECT_EQ(test, gpon->ploam.ber_interval_ms, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);

	t_fake->bip_err = 0;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
	KUNIT_EXPECT_EQ(test, gpon->ploam.ber_interval_ms, T_BER_MS);
	t_acks_expect(test, gpon, PON_GPON_PLOAM_DOWN_BER_INTERVAL);
}

static void gpon_ploam_rei_rerange_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	t_fake->bip_errors = T_BIP_FIRST;
	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	econet_gpon_ploam_link(gpon, false);
	econet_gpon_ploam_link(gpon, true);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST, PON_GPON_PLOAM_DOWN_POPUP,
	     NULL, 0, ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O4);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);

	t_fake->bip_errors = T_BIP_SECOND;
	t_rx_ranging_time(gpon, T_EQD_NEXT);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O5);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_BER],
			T_BER_MS);

	t_fake->num_up = 0;
	t_fake->bip_errors = T_BIP_THIRD;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].body[1], PON_GPON_PLOAM_UP_REI);
	KUNIT_EXPECT_EQ(test, get_unaligned_be32(t_fake->up[0].body + T_DATA),
			T_BIP_THIRD - T_BIP_SECOND);
}

static void gpon_ploam_rei_lost_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	u8 data[sizeof(u32)];
	unsigned int i;
	const u8 *rei;

	t_operation_reach(gpon);
	t_fake->bip_errors = T_BIP_FIRST;
	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	t_fake->send_full = true;
	for (i = 0; i < ECONET_GPON_TX_QUEUE_LEN; i++)
		t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD,
		     NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, ECONET_GPON_TX_QUEUE_LEN);

	t_fake->num_up = 0;
	t_fake->bip_errors = T_BIP_SECOND;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, ECONET_GPON_TX_QUEUE_LEN);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_BER]);

	t_fake->send_full = false;
	t_fake->bip_errors = T_BIP_THIRD;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, ECONET_GPON_TX_QUEUE_LEN + 1);
	rei = t_fake->up[ECONET_GPON_TX_QUEUE_LEN].body;
	KUNIT_EXPECT_EQ(test, rei[1], PON_GPON_PLOAM_UP_REI);
	KUNIT_EXPECT_EQ(test, get_unaligned_be32(rei + T_DATA),
			T_BIP_THIRD - T_BIP_FIRST);
	KUNIT_EXPECT_EQ(test, rei[6], 0);
}

static void t_tx_stall(struct econet_gpon *gpon, unsigned int room)
{
	t_fake->num_up = 0;
	t_fake->send_full = true;
	t_fake->send_room = room;
}

static void gpon_ploam_tx_queue_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_tc_stats stats;

	t_operation_reach(gpon);
	t_tx_stall(gpon, 1);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	t_rx_port_copies(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
			 BIT(1) | BIT(0), 1);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[0].copies, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 2);
	KUNIT_EXPECT_EQ(test, t_fake->encrypts, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);
	KUNIT_EXPECT_EQ(test, t_fake->timer_ms[ECONET_GPON_TIMER_TX],
			ECONET_GPON_TX_RETRY_MS);
	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_registration, 1);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge, 0);

	t_fake->timer_on[ECONET_GPON_TIMER_TX] = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);

	t_fake->timer_on[ECONET_GPON_TIMER_TX] = false;
	t_fake->send_full = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, 3);
	KUNIT_EXPECT_EQ(test, t_fake->up[1].body[1],
			PON_GPON_PLOAM_UP_PASSWORD);
	KUNIT_EXPECT_EQ(test, t_fake->up[1].copies,
			ECONET_GPON_PLOAM_REPEAT - 1);
	KUNIT_EXPECT_EQ(test, t_fake->up[2].body[1],
			PON_GPON_PLOAM_UP_ACKNOWLEDGE);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);
	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge, 1);
}

static void gpon_ploam_tx_give_up_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(gpon);
	t_tx_stall(gpon, 0);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	for (i = 1; i < ECONET_GPON_TX_TRIES; i++)
		econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 1);
	KUNIT_EXPECT_TRUE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);

	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 1);
	econet_gpon_ploam_link(gpon, false);
	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O6);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 0);
	KUNIT_EXPECT_FALSE(test, t_fake->timer_on[ECONET_GPON_TIMER_TX]);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
}

static void gpon_ploam_tx_key_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int i;

	t_operation_reach(gpon);
	t_tx_stall(gpon, ECONET_GPON_PLOAM_REPEAT);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued, 1);

	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 1);
	KUNIT_EXPECT_EQ(test, gpon->ploam.tx_queued,
			PON_GPON_PLOAM_KEY_FRAGMENTS);

	t_fake->num_up = 0;
	t_fake->send_full = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	KUNIT_ASSERT_EQ(test, t_fake->num_up, PON_GPON_PLOAM_KEY_FRAGMENTS);
	for (i = 0; i < PON_GPON_PLOAM_KEY_FRAGMENTS; i++) {
		const struct t_up *up = &t_fake->up[i];

		KUNIT_EXPECT_EQ(test, up->copies, ECONET_GPON_PLOAM_REPEAT);
		KUNIT_EXPECT_EQ(test, up->body[2], 1);
		KUNIT_EXPECT_EQ(test, up->body[3], i);
		KUNIT_EXPECT_MEMEQ(test, up->body + 4,
				   gpon->ploam.key +
				   i * PON_GPON_PLOAM_KEY_FRAGMENT_LEN,
				   PON_GPON_PLOAM_KEY_FRAGMENT_LEN);
	}
}

static void gpon_ploam_state_filter_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_serial_number_reach(gpon);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0, 1);
	t_rx(gpon, PON_GPON_PLOAM_ONU_ID_BROADCAST,
	     PON_GPON_PLOAM_DOWN_NO_MESSAGE, NULL, 0, 1);

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, PON_PLOAM_STATE_O3);
	KUNIT_EXPECT_EQ(test, t_fake->key_loads, 0);
	KUNIT_EXPECT_EQ(test, t_fake->num_up, 0);
}

static void t_gtc_stats_get(struct econet_gpon *gpon,
			    struct pon_tc_stats *stats)
{
	memset(stats, 0xff, sizeof(*stats));
	econet_gpon_gtc_stats_get(gpon, stats);
}

static void t_gtc_set(u32 count)
{
	unsigned int id;

	for (id = 0; id < ECONET_GPON_NUM_GTC; id++)
		t_fake->gtc[id] = count;
	t_fake->bip_errors = count;
}

static void t_gtc_expect(struct kunit *test, struct econet_gpon *gpon,
			 u64 want)
{
	struct pon_tc_stats stats;

	t_gtc_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.gtc.rx_frames, want);
	KUNIT_EXPECT_EQ(test, stats.gtc.bip_errors, want);
	KUNIT_EXPECT_EQ(test, stats.gtc.gem_hec_corrected, 2 * want);
	KUNIT_EXPECT_EQ(test, stats.gtc.gem_hec_uncorrectable, want);
}

static void gpon_gtc_wrap_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_gtc_set(T_GTC_LAST);
	econet_gpon_gtc_sync(gpon);
	t_operation_reach(gpon);
	t_gtc_expect(test, gpon, 0);

	t_gtc_set(T_GTC_LAST + T_GTC_STEP);
	t_gtc_expect(test, gpon, T_GTC_STEP);
	t_fake->bip_reads = 0;
	t_gtc_expect(test, gpon, T_GTC_STEP);
	KUNIT_EXPECT_EQ(test, t_fake->bip_reads, 1);

	t_gtc_set(T_GTC_LAST);
	econet_gpon_gtc_fold(gpon);
	t_gtc_expect(test, gpon, T_GTC_WRAP);
}

static void gpon_gtc_reset_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_gtc_set(T_GTC_STEP);
	econet_gpon_gtc_fold(gpon);
	econet_gpon_ploam_stop(gpon);

	t_gtc_set(0);
	t_gtc_expect(test, gpon, T_GTC_STEP);

	econet_gpon_gtc_sync(gpon);
	t_operation_reach(gpon);
	t_gtc_set(1);
	t_gtc_expect(test, gpon, T_GTC_STEP + 1);
}

static void t_bip_expect(struct kunit *test, struct econet_gpon *gpon,
			 enum pon_ploam_state state, u64 want)
{
	struct pon_tc_stats stats;

	KUNIT_EXPECT_EQ(test, gpon->ploam.state, state);
	t_fake->bip_errors += T_GTC_STEP;
	t_gtc_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.gtc.bip_errors, want);
}

static void gpon_gtc_bip_activation_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	econet_gpon_ploam_start(gpon);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O1, 0);
	t_standby_reach(gpon);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O2, 0);
	t_serial_number_reach(gpon);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O3, 0);
	t_ranging_reach(gpon);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O4, 0);

	t_fake->bip_errors += T_GTC_STEP;
	t_rx_ranging_time(gpon, T_EQD);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O5, T_GTC_STEP);
}

static void gpon_gtc_bip_session_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);

	t_operation_reach(gpon);
	t_fake->bip_errors += T_GTC_STEP;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0, 1);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O2, T_GTC_STEP);

	t_fake->bip_errors += T_GTC_STEP;
	t_operation_reach(gpon);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O5, 2 * T_GTC_STEP);

	t_fake->bip_errors += T_GTC_STEP;
	econet_gpon_ploam_link(gpon, false);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O6, 3 * T_GTC_STEP);

	t_fake->bip_errors += T_GTC_STEP;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_POPUP, NULL, 0, 1);
	t_bip_expect(test, gpon, PON_PLOAM_STATE_O5, 4 * T_GTC_STEP);
}

static void gpon_gtc_no_bip_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_tc_stats stats;

	t_fake->bip_err = -EOPNOTSUPP;
	econet_gpon_ploam_start(gpon);
	t_gtc_set(T_GTC_STEP);
	t_gtc_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.gtc.rx_frames, T_GTC_STEP);
	KUNIT_EXPECT_EQ(test, stats.gtc.bip_errors, PON_STAT_NOT_SET);
}

static void gpon_ploam_stats_rx_test(struct kunit *test)
{
	u8 data[sizeof(u16) + sizeof(u8)] = {};
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_tc_stats stats;

	t_operation_reach(gpon);
	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_ploam, T_ACTIVATION_MSGS);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_burst_profile,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_assign_onu_id,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_ranging_time,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_assign_alloc_id, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.ploam_mic_errors,
			PON_STAT_NOT_SET);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_sleep_allow, PON_STAT_NOT_SET);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_serial_number_onu,
			PON_STAT_NOT_SET);
	KUNIT_EXPECT_EQ(test, stats.xgtc.psbd_hec_errors, PON_STAT_NOT_SET);

	t_rx(gpon, T_OTHER_ONU_ID, PON_GPON_PLOAM_DOWN_DEACTIVATE, NULL, 0, 1);
	t_rx(gpon, T_ONU_ID, T_MSG_UNDECODED, NULL, 0, 1);
	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_other_serial);
	put_unaligned_be16(T_ALLOC_ID << T_PORT_SHIFT, data);
	data[sizeof(u16)] = PON_GPON_PLOAM_ALLOC_GEM;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_ASSIGN_ALLOC_ID, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);

	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_ploam,
			T_ACTIVATION_MSGS + 1 + 2 * ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_deactivate_onu_id, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_disable_serial_number, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_assign_alloc_id,
			ECONET_GPON_PLOAM_REPEAT);

	t_rx_sn(gpon, PON_GPON_PLOAM_DOWN_DISABLE_SN,
		PON_GPON_PLOAM_DISABLE_DENY_ONE, t_serial);
	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_disable_serial_number,
			ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_stats_ack_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_tc_stats stats;

	t_operation_reach(gpon);
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
		  BIT(1) | BIT(0));

	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_ploam, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_ds.rx_ploam,
			T_ACTIVATION_MSGS + ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_stats_send_err_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	struct pon_tc_stats stats;

	t_operation_reach(gpon);
	t_fake->send_full = true;
	t_rx_port(gpon, PON_GPON_PLOAM_DOWN_ENCRYPTED_PORT_ID,
		  BIT(1) | BIT(0));
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);

	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_registration, 0);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_ploam, 0);

	t_fake->send_full = false;
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_TX);
	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_ploam,
			ECONET_GPON_PLOAM_REPEAT);
}

static void gpon_ploam_stats_tx_test(struct kunit *test)
{
	struct econet_gpon *gpon = t_gpon_get(test);
	unsigned int tx = 0;
	struct pon_tc_stats stats;
	u8 data[sizeof(u32)];

	t_operation_reach(gpon);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_PASSWORD, NULL, 0, 1);
	tx += ECONET_GPON_PLOAM_REPEAT;
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_REQUEST_KEY, NULL, 0, 1);
	tx += PON_GPON_PLOAM_KEY_FRAGMENTS * ECONET_GPON_PLOAM_REPEAT;

	put_unaligned_be32(T_BER_FRAMES, data);
	t_rx(gpon, T_ONU_ID, PON_GPON_PLOAM_DOWN_BER_INTERVAL, data,
	     sizeof(data), ECONET_GPON_PLOAM_REPEAT);
	econet_gpon_ploam_timeout(gpon, ECONET_GPON_TIMER_BER);
	tx++;
	atomic_add(ECONET_GPON_PLOAM_REPEAT, &gpon->ploam.stats.tx_dying_gasp);
	tx += ECONET_GPON_PLOAM_REPEAT;

	t_stats_get(gpon, &stats);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_registration,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_key_report,
			PON_GPON_PLOAM_KEY_FRAGMENTS * ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_acknowledge,
			ECONET_GPON_PLOAM_REPEAT);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_ploam, tx);
	KUNIT_EXPECT_EQ(test, stats.ploam_us.tx_sleep_request,
			PON_STAT_NOT_SET);
}

static struct kunit_case gpon_ploam_test_cases[] = {
	KUNIT_CASE(gpon_ploam_activation_test),
	KUNIT_CASE(gpon_ploam_default_alloc_refused_test),
	KUNIT_CASE(gpon_ploam_foreign_serial_test),
	KUNIT_CASE(gpon_ploam_burst_length_late_test),
	KUNIT_CASE(gpon_ploam_to1_test),
	KUNIT_CASE(gpon_ploam_to1_restart_test),
	KUNIT_CASE(gpon_ploam_tx_unsupported_test),
	KUNIT_CASE(gpon_ploam_to1_clear_test),
	KUNIT_CASE(gpon_ploam_suf_test),
	KUNIT_CASE(gpon_ploam_pee_test),
	KUNIT_CASE(gpon_ploam_pee_up_test),
	KUNIT_CASE(gpon_ploam_pee_drop_test),
	KUNIT_CASE(gpon_ploam_los_test),
	KUNIT_CASE(gpon_ploam_popup_directed_test),
	KUNIT_CASE(gpon_ploam_popup_broadcast_test),
	KUNIT_CASE(gpon_ploam_to2_test),
	KUNIT_CASE(gpon_ploam_eqd_update_test),
	KUNIT_CASE(gpon_ploam_deactivate_test),
	KUNIT_CASE(gpon_ploam_encryption_reset_test),
	KUNIT_CASE(gpon_ploam_disable_test),
	KUNIT_CASE(gpon_ploam_disable_initial_test),
	KUNIT_CASE(gpon_ploam_enable_all_test),
	KUNIT_CASE(gpon_ploam_stop_test),
	KUNIT_CASE(gpon_ploam_alloc_test),
	KUNIT_CASE(gpon_ploam_alloc_refused_test),
	KUNIT_CASE(gpon_ploam_alloc_default_test),
	KUNIT_CASE(gpon_ploam_omcc_test),
	KUNIT_CASE(gpon_ploam_omcc_repeat_test),
	KUNIT_CASE(gpon_ploam_omcc_refused_test),
	KUNIT_CASE(gpon_ploam_encrypted_port_test),
	KUNIT_CASE(gpon_ploam_password_test),
	KUNIT_CASE(gpon_ploam_copy_window_test),
	KUNIT_CASE(gpon_ploam_request_once_test),
	KUNIT_CASE(gpon_ploam_copy_refused_test),
	KUNIT_CASE(gpon_ploam_copy_interleave_test),
	KUNIT_CASE(gpon_ploam_pon_id_test),
	KUNIT_CASE(gpon_ploam_pon_id_interleave_test),
	KUNIT_CASE(gpon_ploam_pee_interleave_test),
	KUNIT_CASE(gpon_ploam_key_test),
	KUNIT_CASE(gpon_ploam_key_switch_no_key_test),
	KUNIT_CASE(gpon_ploam_key_switch_queued_test),
	KUNIT_CASE(gpon_ploam_key_lost_test),
	KUNIT_CASE(gpon_ploam_key_copies_lost_test),
	KUNIT_CASE(gpon_ploam_rei_test),
	KUNIT_CASE(gpon_ploam_ber_interval_round_test),
	KUNIT_CASE(gpon_ploam_ber_period_test),
	KUNIT_CASE(gpon_ploam_ber_refused_test),
	KUNIT_CASE(gpon_ploam_rei_rerange_test),
	KUNIT_CASE(gpon_ploam_rei_lost_test),
	KUNIT_CASE(gpon_ploam_tx_queue_test),
	KUNIT_CASE(gpon_ploam_tx_give_up_test),
	KUNIT_CASE(gpon_ploam_tx_key_test),
	KUNIT_CASE(gpon_ploam_state_filter_test),
	KUNIT_CASE(gpon_gtc_wrap_test),
	KUNIT_CASE(gpon_gtc_reset_test),
	KUNIT_CASE(gpon_gtc_bip_activation_test),
	KUNIT_CASE(gpon_gtc_bip_session_test),
	KUNIT_CASE(gpon_gtc_no_bip_test),
	KUNIT_CASE(gpon_ploam_stats_rx_test),
	KUNIT_CASE(gpon_ploam_stats_ack_test),
	KUNIT_CASE(gpon_ploam_stats_send_err_test),
	KUNIT_CASE(gpon_ploam_stats_tx_test),
	{}
};

static struct kunit_suite gpon_ploam_test_suite = {
	.name = "econet_gpon_ploam",
	.test_cases = gpon_ploam_test_cases,
};

kunit_test_suite(gpon_ploam_test_suite);

MODULE_DESCRIPTION("KUnit tests for the EcoNet EN751221 GPON PLOAM engine");
MODULE_LICENSE("GPL");
