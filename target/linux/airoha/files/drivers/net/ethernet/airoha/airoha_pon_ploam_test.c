// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 John Crispin <john@phrozen.org> */

#include <kunit/test.h>

#define T_ONU_ID		5
#define T_SEQ_NO		7
#define T_PROFILE_FLAGS_XGSPON	BIT(2)
#define T_DELIMITER_LEN_BAD	(PON_PLOAM_BURST_DELIMITER_LEN_MAX + 1)
#define T_EQD			1000
#define T_EQD_CUR		5000
#define T_OTHER_ONU_ID		6
#define T_BCAST			0x3ff
#define T_PROFILE_BCAST		0x3fe
#define T_UNKNOWN_TYPE		0x1f

/**
 * pon_ploam_init_state_test() - the activation state at probe
 * @test: the test case
 *
 * The ONU enters O1 when it powers up, ITU-T G.9807.1 Table C.12.1.
 */
static void pon_ploam_init_state_test(struct kunit *test)
{
	struct airoha_pon *pon;

	pon = kunit_kzalloc(test, sizeof(*pon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pon);

	airoha_pon_ploam_init(pon);

	KUNIT_EXPECT_EQ(test, pon->onu.state, AIROHA_PON_STATE_O1);
	KUNIT_EXPECT_EQ(test, pon->onu.onu_id, PON_PLOAM_ONU_ID_UNASSIGNED);
}

/**
 * pon_ploam_parse_refused_test() - the header of a refused Burst_Profile
 * @test: the test case
 *
 * A delimiter length of 9 is outside ITU-T G.9807.1 Table C.11.4. The
 * codec refuses the content; ploam_parse() returns its -EINVAL with the
 * header filled, so that the message is counted and refused with a
 * parameter error.
 */
static void pon_ploam_parse_refused_test(struct kunit *test)
{
	__be32 msg[PLOAM_DOWN_WORDS] = {};
	struct pon_ploam_down down;
	u8 *body = (u8 *)msg;

	body[0] = T_ONU_ID >> 8;
	body[1] = T_ONU_ID & 0xff;
	body[2] = PON_PLOAM_DOWN_BURST_PROFILE;
	body[3] = T_SEQ_NO;
	body[4] = T_PROFILE_FLAGS_XGSPON;
	body[6] = T_DELIMITER_LEN_BAD;
	body[15] = PON_PLOAM_BURST_PREAMBLE_LEN_MIN;

	KUNIT_EXPECT_EQ(test, ploam_parse(msg, &down), -EINVAL);
	KUNIT_EXPECT_EQ(test, down.onu_id, T_ONU_ID);
	KUNIT_EXPECT_EQ(test, down.msg_id, PON_PLOAM_DOWN_BURST_PROFILE);
	KUNIT_EXPECT_EQ(test, down.seq_no, T_SEQ_NO);

	body[6] = PON_PLOAM_BURST_DELIMITER_LEN_MAX;
	KUNIT_EXPECT_EQ(test, ploam_parse(msg, &down), 0);
}

/**
 * pon_ploam_key_control_ack_test() - the code for a Key_Control without a
 *	Key_Report
 * @test: the test case
 */
static void pon_ploam_key_control_ack_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, ploam_key_control_ack(-ENOKEY),
			PON_PLOAM_ACK_PARAM_ERR);
	KUNIT_EXPECT_EQ(test, ploam_key_control_ack(-ETIMEDOUT),
			PON_PLOAM_ACK_PROCESS_ERR);
	KUNIT_EXPECT_EQ(test, ploam_key_control_ack(-ERESTARTSYS),
			PON_PLOAM_ACK_PROCESS_ERR);
}

/**
 * pon_ploam_eqd_next_test() - the delay a Ranging_Time asks for
 * @test: the test case
 *
 * An absolute delay replaces the delay in use, a relative one adjusts it,
 * ITU-T G.9807.1 Table C.11.7. A delay below 0 or above the register limit
 * is refused and leaves the result as it was.
 */
static void pon_ploam_eqd_next_test(struct kunit *test)
{
	struct pon_ploam_ranging_time rt = { .eqd = T_EQD, .absolute = true };
	u32 next = 0;

	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), 0);
	KUNIT_EXPECT_EQ(test, next, T_EQD);

	rt.eqd = PLOAM_EQD_MAX;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), 0);
	KUNIT_EXPECT_EQ(test, next, PLOAM_EQD_MAX);
	KUNIT_EXPECT_EQ(test, next << 2 >> 2, next);

	rt.eqd = PLOAM_EQD_MAX + 1;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), -ERANGE);
	KUNIT_EXPECT_EQ(test, next, PLOAM_EQD_MAX);

	rt.absolute = false;
	rt.positive = true;
	rt.eqd = T_EQD;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), 0);
	KUNIT_EXPECT_EQ(test, next, T_EQD_CUR + T_EQD);

	rt.eqd = U32_MAX;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), -ERANGE);
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(PLOAM_EQD_MAX, &rt, &next),
			-ERANGE);

	rt.positive = false;
	rt.eqd = T_EQD_CUR;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), 0);
	KUNIT_EXPECT_EQ(test, next, 0);

	rt.eqd = T_EQD_CUR + 1;
	KUNIT_EXPECT_EQ(test, ploam_eqd_next(T_EQD_CUR, &rt, &next), -ERANGE);
	KUNIT_EXPECT_EQ(test, next, 0);
}

/**
 * pon_ploam_reboot_valid_test() - the reserved values of a Reboot_ONU
 * @test: the test case
 *
 * The image field is ignored for depth 0, ITU-T G.9807.1 Table C.11.23A.
 */
static void pon_ploam_reboot_valid_test(struct kunit *test)
{
	struct pon_ploam_reboot rb = {
		.image = PON_PLOAM_REBOOT_IMAGE_MAX + 1,
	};

	KUNIT_EXPECT_TRUE(test, ploam_reboot_valid(&rb));

	rb.depth = PON_PLOAM_REBOOT_DEPTH_MAX;
	KUNIT_EXPECT_FALSE(test, ploam_reboot_valid(&rb));

	rb.image = PON_PLOAM_REBOOT_IMAGE_MAX;
	KUNIT_EXPECT_TRUE(test, ploam_reboot_valid(&rb));

	rb.depth = PON_PLOAM_REBOOT_DEPTH_MAX + 1;
	KUNIT_EXPECT_FALSE(test, ploam_reboot_valid(&rb));

	rb.depth = 0;
	rb.state = PON_PLOAM_REBOOT_STATE_INACTIVE_ONLY + 1;
	KUNIT_EXPECT_FALSE(test, ploam_reboot_valid(&rb));

	rb.state = PON_PLOAM_REBOOT_STATE_INACTIVE_ONLY;
	rb.flags = PON_PLOAM_REBOOT_CALLS_MASK;
	KUNIT_EXPECT_FALSE(test, ploam_reboot_valid(&rb));
}

/**
 * struct t_rx_case - one downstream message against one activation state
 * @desc: the case name
 * @msg_id: the message type identifier
 * @state: the activation state, enum airoha_pon_state
 * @dest: the ONU-ID field of the message
 * @handle: the handler the dispatch must call, or NULL for none
 *
 * The ONU-ID of the ONU is T_ONU_ID; in O2-3 it is
 * PON_PLOAM_ONU_ID_UNASSIGNED, as in the engine.
 */
struct t_rx_case {
	const char *desc;
	u8 msg_id;
	u8 state;
	u16 dest;
	void (*handle)(struct airoha_pon *pon,
		       const struct pon_ploam_down *down);
};

static const struct t_rx_case t_rx_cases[] = {
	{ "profile broadcast O2-3", PON_PLOAM_DOWN_BURST_PROFILE,
	  AIROHA_PON_STATE_O2_3, T_BCAST, ploam_recv_profile },
	{ "profile 0x3fe O2-3", PON_PLOAM_DOWN_BURST_PROFILE,
	  AIROHA_PON_STATE_O2_3, T_PROFILE_BCAST, ploam_recv_profile },
	{ "profile directed O4", PON_PLOAM_DOWN_BURST_PROFILE,
	  AIROHA_PON_STATE_O4, T_ONU_ID, ploam_recv_profile },
	{ "profile other ONU O5", PON_PLOAM_DOWN_BURST_PROFILE,
	  AIROHA_PON_STATE_O5, T_OTHER_ONU_ID, NULL },
	{ "profile broadcast O7", PON_PLOAM_DOWN_BURST_PROFILE,
	  AIROHA_PON_STATE_O7, T_BCAST, NULL },
	{ "assign ONU-ID broadcast O2-3", PON_PLOAM_DOWN_ASSIGN_ONU_ID,
	  AIROHA_PON_STATE_O2_3, T_BCAST, ploam_recv_assign_onu_id },
	{ "assign ONU-ID directed O5", PON_PLOAM_DOWN_ASSIGN_ONU_ID,
	  AIROHA_PON_STATE_O5, T_ONU_ID, NULL },
	{ "assign ONU-ID 0x3fe O5", PON_PLOAM_DOWN_ASSIGN_ONU_ID,
	  AIROHA_PON_STATE_O5, T_PROFILE_BCAST, NULL },
	{ "assign ONU-ID broadcast O7", PON_PLOAM_DOWN_ASSIGN_ONU_ID,
	  AIROHA_PON_STATE_O7, T_BCAST, NULL },
	{ "ranging directed O4", PON_PLOAM_DOWN_RANGING_TIME,
	  AIROHA_PON_STATE_O4, T_ONU_ID, ploam_recv_ranging_time },
	{ "ranging broadcast O5", PON_PLOAM_DOWN_RANGING_TIME,
	  AIROHA_PON_STATE_O5, T_BCAST, ploam_recv_ranging_time },
	{ "ranging broadcast O2-3", PON_PLOAM_DOWN_RANGING_TIME,
	  AIROHA_PON_STATE_O2_3, T_BCAST, NULL },
	{ "deactivate directed O5", PON_PLOAM_DOWN_DEACTIVATE,
	  AIROHA_PON_STATE_O5, T_ONU_ID, ploam_recv_deactivate },
	{ "deactivate broadcast O2-3", PON_PLOAM_DOWN_DEACTIVATE,
	  AIROHA_PON_STATE_O2_3, T_BCAST, ploam_recv_deactivate },
	{ "deactivate broadcast O7", PON_PLOAM_DOWN_DEACTIVATE,
	  AIROHA_PON_STATE_O7, T_BCAST, NULL },
	{ "disable SN broadcast O7", PON_PLOAM_DOWN_DISABLE_SN,
	  AIROHA_PON_STATE_O7, T_BCAST, ploam_recv_disable_sn },
	{ "disable SN broadcast O5", PON_PLOAM_DOWN_DISABLE_SN,
	  AIROHA_PON_STATE_O5, T_BCAST, ploam_recv_disable_sn },
	{ "disable SN directed O5", PON_PLOAM_DOWN_DISABLE_SN,
	  AIROHA_PON_STATE_O5, T_ONU_ID, NULL },
	{ "disable SN broadcast O6", PON_PLOAM_DOWN_DISABLE_SN,
	  AIROHA_PON_STATE_O6, T_BCAST, NULL },
	{ "request registration directed O5", PON_PLOAM_DOWN_REQUEST_REG,
	  AIROHA_PON_STATE_O5, T_ONU_ID, ploam_recv_request_reg },
	{ "request registration broadcast O5", PON_PLOAM_DOWN_REQUEST_REG,
	  AIROHA_PON_STATE_O5, T_BCAST, NULL },
	{ "request registration directed O4", PON_PLOAM_DOWN_REQUEST_REG,
	  AIROHA_PON_STATE_O4, T_ONU_ID, NULL },
	{ "assign alloc-id directed O5", PON_PLOAM_DOWN_ASSIGN_ALLOC_ID,
	  AIROHA_PON_STATE_O5, T_ONU_ID, ploam_recv_assign_alloc_id },
	{ "assign alloc-id directed O4", PON_PLOAM_DOWN_ASSIGN_ALLOC_ID,
	  AIROHA_PON_STATE_O4, T_ONU_ID, NULL },
	{ "key control broadcast O5", PON_PLOAM_DOWN_KEY_CONTROL,
	  AIROHA_PON_STATE_O5, T_BCAST, ploam_recv_key_control },
	{ "key control directed O5", PON_PLOAM_DOWN_KEY_CONTROL,
	  AIROHA_PON_STATE_O5, T_ONU_ID, ploam_recv_key_control },
	{ "key control 0x3fe O5", PON_PLOAM_DOWN_KEY_CONTROL,
	  AIROHA_PON_STATE_O5, T_PROFILE_BCAST, NULL },
	{ "key control directed O4", PON_PLOAM_DOWN_KEY_CONTROL,
	  AIROHA_PON_STATE_O4, T_ONU_ID, NULL },
	{ "sleep allow directed O5", PON_PLOAM_DOWN_SLEEP_ALLOW,
	  AIROHA_PON_STATE_O5, T_ONU_ID, NULL },
	{ "reboot broadcast O1", PON_PLOAM_DOWN_REBOOT_ONU,
	  AIROHA_PON_STATE_O1, T_BCAST, ploam_recv_reboot },
	{ "reboot directed O6", PON_PLOAM_DOWN_REBOOT_ONU,
	  AIROHA_PON_STATE_O6, T_ONU_ID, ploam_recv_reboot },
	{ "reboot other ONU O5", PON_PLOAM_DOWN_REBOOT_ONU,
	  AIROHA_PON_STATE_O5, T_OTHER_ONU_ID, NULL },
	{ "unknown type directed O5", T_UNKNOWN_TYPE,
	  AIROHA_PON_STATE_O5, T_ONU_ID, ploam_recv_unknown },
	{ "unknown type broadcast O5", T_UNKNOWN_TYPE,
	  AIROHA_PON_STATE_O5, T_BCAST, NULL },
	{ "unknown type directed O4", T_UNKNOWN_TYPE,
	  AIROHA_PON_STATE_O4, T_ONU_ID, NULL },
};

/**
 * t_rx_case_desc() - name a parameter of the dispatch table
 * @param: the case
 * @desc: the buffer of KUNIT_PARAM_DESC_SIZE bytes for the name
 */
static void t_rx_case_desc(const struct t_rx_case *param, char *desc)
{
	strscpy(desc, param->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(t_rx, t_rx_cases, t_rx_case_desc);

/**
 * pon_ploam_dispatch_test() - the handler per message type, state and
 *	destination
 * @test: the test case
 *
 * Holds the rules against ITU-T G.9807.1 Table C.12.4 and clause C.11.2.1.
 */
static void pon_ploam_dispatch_test(struct kunit *test)
{
	const struct t_rx_case *param = test->param_value;
	const struct ploam_rx_rule *rule = ploam_rx_rule_find(param->msg_id);
	u16 onu_id = T_ONU_ID;

	if (param->state == AIROHA_PON_STATE_O2_3)
		onu_id = PON_PLOAM_ONU_ID_UNASSIGNED;

	if (!param->handle) {
		KUNIT_EXPECT_FALSE(test, ploam_rx_accepts(rule, param->state,
							  param->dest, onu_id));
		return;
	}

	KUNIT_EXPECT_TRUE(test, ploam_rx_accepts(rule, param->state,
						 param->dest, onu_id));
	KUNIT_EXPECT_TRUE(test, rule->handle == param->handle);
}

/**
 * pon_ploam_profile_acked_test() - which Burst_Profile is acknowledged
 * @test: the test case
 *
 * Only a directed profile in O5, ITU-T G.9807.1 Table C.11.2. The same test
 * decides the parameter error for a directed profile of another upstream
 * line rate.
 */
static void pon_ploam_profile_acked_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ploam_profile_acked(AIROHA_PON_STATE_O5,
						    T_ONU_ID));
	KUNIT_EXPECT_FALSE(test, ploam_profile_acked(AIROHA_PON_STATE_O5,
						     T_BCAST));
	KUNIT_EXPECT_FALSE(test, ploam_profile_acked(AIROHA_PON_STATE_O5,
						     T_PROFILE_BCAST));
	KUNIT_EXPECT_FALSE(test, ploam_profile_acked(AIROHA_PON_STATE_O4,
						     T_ONU_ID));
	KUNIT_EXPECT_FALSE(test, ploam_profile_acked(AIROHA_PON_STATE_O2_3,
						     T_BCAST));
}

/**
 * pon_ploam_exit_names_test() - every cause of leaving O5 has a name
 * @test: the test case
 */
static void pon_ploam_exit_names_test(struct kunit *test)
{
	int cause;

	for (cause = 0; cause < AIROHA_PON_EXIT_COUNT; cause++)
		KUNIT_EXPECT_NOT_NULL(test, ploam_exit_names[cause]);
}

/**
 * pon_ploam_entry_names_test() - every way into O5 has a name
 * @test: the test case
 */
static void pon_ploam_entry_names_test(struct kunit *test)
{
	int how;

	for (how = 0; how < PLOAM_ENTRY_COUNT; how++)
		KUNIT_EXPECT_NOT_NULL(test, ploam_entry_names[how]);
}

static struct kunit_case airoha_pon_ploam_test_cases[] = {
	KUNIT_CASE(pon_ploam_init_state_test),
	KUNIT_CASE(pon_ploam_parse_refused_test),
	KUNIT_CASE(pon_ploam_key_control_ack_test),
	KUNIT_CASE(pon_ploam_eqd_next_test),
	KUNIT_CASE(pon_ploam_reboot_valid_test),
	KUNIT_CASE_PARAM(pon_ploam_dispatch_test, t_rx_gen_params),
	KUNIT_CASE(pon_ploam_profile_acked_test),
	KUNIT_CASE(pon_ploam_exit_names_test),
	KUNIT_CASE(pon_ploam_entry_names_test),
	{}
};

static struct kunit_suite airoha_pon_ploam_test_suite = {
	.name = "airoha_pon_ploam",
	.test_cases = airoha_pon_ploam_test_cases,
};

kunit_test_suite(airoha_pon_ploam_test_suite);
