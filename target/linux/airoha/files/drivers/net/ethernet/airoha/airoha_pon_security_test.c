// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 John Crispin <john@phrozen.org> */

#include <kunit/static_stub.h>
#include <kunit/test.h>

#define T_KEY_NONE	0
#define T_KEY_FIRST	PON_PLOAM_KEY_INDEX_FIRST
#define T_KEY_SECOND	PON_PLOAM_KEY_INDEX_SECOND
#define T_SLOTS		(AIROHA_PON_KEY_MSK + 1)
#define T_UNWRITTEN	0xa5
#define T_OLD		0x22
#define T_DERIVED	0x11
#define T_DERIVED2	0x33

#define T_CMAC_RB	0x87

static const u8 t_civ10_key[SECURITY_KEY_LEN] = {
	0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
	0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
};

static const u8 t_civ10_kek[SECURITY_KEY_LEN] = {
	0x6f, 0x9c, 0x99, 0xb8, 0x36, 0x17, 0x68, 0x93,
	0x7e, 0x45, 0x3b, 0x16, 0x5f, 0x60, 0x97, 0x10,
};

static const u8 t_civ10_wrapped[SECURITY_KEY_LEN] = {
	0x40, 0x18, 0x34, 0x0d, 0x53, 0x8b, 0xb3, 0xf5,
	0x0d, 0xf3, 0x18, 0x6c, 0xf0, 0x75, 0xf7, 0xb6,
};

static const u8 t_civ10_key_name[SECURITY_KEY_LEN] = {
	0x3c, 0xc5, 0x07, 0xbb, 0x17, 0x31, 0xc5, 0x69,
	0xed, 0x7b, 0x79, 0xf8, 0xbd, 0xc3, 0x76, 0xbe,
};

/**
 * struct t_confirm_case - one Key_Control(Confirm) against one key state
 * @desc: the case name
 * @state: the ONU key exchange state
 * @active_index: the key index of the confirmed key, T_KEY_NONE for none
 * @report_index: the key index of the last Key_Report(NewKey)
 * @index: the key index of the Confirm
 * @action: the expected answer
 */
struct t_confirm_case {
	const char *desc;
	u8 state;
	u8 active_index;
	u8 report_index;
	u8 index;
	enum security_confirm_action action;
};

static const struct t_confirm_case t_confirm_cases[] = {
	{ "KN0 first", SECURITY_KN0, T_KEY_NONE, T_KEY_NONE, T_KEY_FIRST,
	  SECURITY_CONFIRM_IGNORE },
	{ "KN0 second", SECURITY_KN0, T_KEY_NONE, T_KEY_NONE, T_KEY_SECOND,
	  SECURITY_CONFIRM_IGNORE },
	{ "KN0 after abort", SECURITY_KN0, T_KEY_NONE, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_CONFIRM_IGNORE },
	{ "KN1 old key", SECURITY_KN1, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_SECOND, SECURITY_CONFIRM_IGNORE },
	{ "KN2 first key", SECURITY_KN2, T_KEY_NONE, T_KEY_FIRST, T_KEY_FIRST,
	  SECURITY_CONFIRM_SWITCH },
	{ "KN2 first key idle index", SECURITY_KN2, T_KEY_NONE, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_CONFIRM_IGNORE },
	{ "KN2 new key", SECURITY_KN2, T_KEY_SECOND, T_KEY_FIRST, T_KEY_FIRST,
	  SECURITY_CONFIRM_SWITCH },
	{ "KN2 old key", SECURITY_KN2, T_KEY_SECOND, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_CONFIRM_CHECK },
	{ "KN3", SECURITY_KN3, T_KEY_SECOND, T_KEY_FIRST, T_KEY_FIRST,
	  SECURITY_CONFIRM_IGNORE },
	{ "KN4 active first", SECURITY_KN4, T_KEY_FIRST, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_CONFIRM_CHECK },
	{ "KN4 idle second", SECURITY_KN4, T_KEY_FIRST, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_CONFIRM_IGNORE },
	{ "KN4 active second", SECURITY_KN4, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_SECOND, SECURITY_CONFIRM_CHECK },
	{ "KN4 idle first", SECURITY_KN4, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_FIRST, SECURITY_CONFIRM_IGNORE },
	{ "KN4 abandoned exchange", SECURITY_KN4, T_KEY_SECOND, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_CONFIRM_IGNORE },
};

/**
 * t_confirm_case_desc() - name a parameter of the confirm table
 * @param: the case
 * @desc: the buffer of KUNIT_PARAM_DESC_SIZE bytes for the name
 */
static void t_confirm_case_desc(const struct t_confirm_case *param, char *desc)
{
	strscpy(desc, param->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(t_confirm, t_confirm_cases, t_confirm_case_desc);

/**
 * struct t_generate_case - one Key_Control(Generate) against one key state
 * @desc: the case name
 * @state: the ONU key exchange state
 * @active_index: the key index of the confirmed key, T_KEY_NONE for none
 * @report_index: the key index of the last Key_Report(NewKey)
 * @index: the key index of the Generate
 * @action: the expected answer
 */
struct t_generate_case {
	const char *desc;
	u8 state;
	u8 active_index;
	u8 report_index;
	u8 index;
	enum security_generate_action action;
};

static const struct t_generate_case t_generate_cases[] = {
	{ "KN0 first", SECURITY_KN0, T_KEY_NONE, T_KEY_NONE, T_KEY_FIRST,
	  SECURITY_GENERATE_NEW },
	{ "KN0 second", SECURITY_KN0, T_KEY_NONE, T_KEY_NONE, T_KEY_SECOND,
	  SECURITY_GENERATE_NEW },
	{ "KN1 idle index", SECURITY_KN1, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_FIRST, SECURITY_GENERATE_NEW },
	{ "KN1 active index", SECURITY_KN1, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_SECOND, SECURITY_GENERATE_REVOKE },
	{ "KN2 first key again", SECURITY_KN2, T_KEY_NONE, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_GENERATE_RESEND },
	{ "KN2 first key other index", SECURITY_KN2, T_KEY_NONE, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_GENERATE_NEW },
	{ "KN2 new key again", SECURITY_KN2, T_KEY_SECOND, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_GENERATE_RESEND },
	{ "KN2 old key", SECURITY_KN2, T_KEY_SECOND, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_GENERATE_REVOKE },
	{ "KN4 idle second", SECURITY_KN4, T_KEY_FIRST, T_KEY_FIRST,
	  T_KEY_SECOND, SECURITY_GENERATE_NEW },
	{ "KN4 active first", SECURITY_KN4, T_KEY_FIRST, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_GENERATE_REVOKE },
	{ "KN4 idle first", SECURITY_KN4, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_FIRST, SECURITY_GENERATE_NEW },
	{ "KN4 active second", SECURITY_KN4, T_KEY_SECOND, T_KEY_SECOND,
	  T_KEY_SECOND, SECURITY_GENERATE_REVOKE },
	{ "KN4 abandoned exchange", SECURITY_KN4, T_KEY_SECOND, T_KEY_FIRST,
	  T_KEY_FIRST, SECURITY_GENERATE_NEW },
};

/**
 * t_generate_case_desc() - name a parameter of the generate table
 * @param: the case
 * @desc: the buffer of KUNIT_PARAM_DESC_SIZE bytes for the name
 */
static void t_generate_case_desc(const struct t_generate_case *param,
				 char *desc)
{
	strscpy(desc, param->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(t_generate, t_generate_cases, t_generate_case_desc);

/**
 * pon_security_confirm_test() - the answer to a Confirm per key state
 * @test: the test case
 */
static void pon_security_confirm_test(struct kunit *test)
{
	const struct t_confirm_case *param = test->param_value;
	struct airoha_pon_security sec = {
		.state = param->state,
		.active_index = param->active_index,
		.report_index = param->report_index,
	};

	KUNIT_EXPECT_EQ(test, security_confirm_action(&sec, param->index),
			param->action);
}

/**
 * pon_security_confirm_nokey_test() - the result of a Confirm the ONU
 *	cannot serve
 * @test: the test case
 *
 * Every row of the confirm table that changes nothing makes
 * security_key_confirm() return -ENOKEY, which the Key_Control handler
 * answers with a parameter error. That path writes no register; the rows
 * that check or switch a key need the MAC and are left out.
 */
static void pon_security_confirm_nokey_test(struct kunit *test)
{
	const struct t_confirm_case *param = test->param_value;
	struct airoha_pon *pon;

	if (param->action != SECURITY_CONFIRM_IGNORE)
		kunit_skip(test, "needs the MAC");

	pon = kunit_kzalloc(test, sizeof(*pon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pon);
	pon->security.state = param->state;
	pon->security.active_index = param->active_index;
	pon->security.report_index = param->report_index;

	KUNIT_EXPECT_EQ(test, security_key_confirm(pon, param->index, 0),
			-ENOKEY);
}

/**
 * pon_security_generate_test() - the answer to a Generate per key state
 * @test: the test case
 */
static void pon_security_generate_test(struct kunit *test)
{
	const struct t_generate_case *param = test->param_value;
	struct airoha_pon_security sec = {
		.state = param->state,
		.active_index = param->active_index,
		.report_index = param->report_index,
	};

	KUNIT_EXPECT_EQ(test, security_generate_action(&sec, param->index),
			param->action);
}

/**
 * t_cmac_subkey() - double a block in GF(2^128), the CMAC subkey step
 * @block: the block, SECURITY_KEY_LEN bytes, doubled in place
 */
static void t_cmac_subkey(u8 *block)
{
	u8 carry = block[0] & 0x80;
	int i;

	for (i = 0; i < SECURITY_KEY_LEN - 1; i++)
		block[i] = (block[i] << 1) | (block[i + 1] >> 7);
	block[SECURITY_KEY_LEN - 1] <<= 1;
	if (carry)
		block[SECURITY_KEY_LEN - 1] ^= T_CMAC_RB;
}

/**
 * t_aes_cmac() - AES-CMAC of a message, built on security_key_wrap()
 * @key: the key, SECURITY_KEY_LEN bytes
 * @msg: the message
 * @len: the message length in bytes
 * @mac: filled with the SECURITY_KEY_LEN bytes of the MAC
 *
 * The AES-CMAC of ITU-T G.9807.1 clause C.15.3.1 (NIST SP 800-38B), so that
 * the tests can check the constants the key machinery hashes with.
 *
 * Return: 0, or the error of security_key_wrap().
 */
static int t_aes_cmac(const u8 *key, const u8 *msg, size_t len, u8 *mac)
{
	u8 subkey[SECURITY_KEY_LEN] = {}, state[SECURITY_KEY_LEN] = {};
	u8 block[SECURITY_KEY_LEN];
	size_t blocks, rest, i, j;
	int ret;

	ret = security_key_wrap(key, state, subkey);
	if (ret)
		return ret;
	t_cmac_subkey(subkey);

	blocks = len ? DIV_ROUND_UP(len, SECURITY_KEY_LEN) : 1;
	for (i = 0; i < blocks - 1; i++) {
		for (j = 0; j < SECURITY_KEY_LEN; j++)
			block[j] = state[j] ^ msg[i * SECURITY_KEY_LEN + j];
		ret = security_key_wrap(key, block, state);
		if (ret)
			return ret;
	}

	rest = len - (blocks - 1) * SECURITY_KEY_LEN;
	memset(block, 0, sizeof(block));
	memcpy(block, msg + (blocks - 1) * SECURITY_KEY_LEN, rest);
	if (rest < SECURITY_KEY_LEN) {
		block[rest] = 0x80;
		t_cmac_subkey(subkey);
	}

	for (j = 0; j < SECURITY_KEY_LEN; j++)
		block[j] ^= state[j] ^ subkey[j];

	return security_key_wrap(key, block, mac);
}

/**
 * pon_security_key_wrap_test() - the data key wrap against Appendix C.IV.10
 * @test: the test case
 */
static void pon_security_key_wrap_test(struct kunit *test)
{
	u8 wrapped[SECURITY_KEY_LEN] = {};

	KUNIT_ASSERT_EQ(test, security_key_wrap(t_civ10_kek, t_civ10_key,
						wrapped), 0);
	KUNIT_EXPECT_MEMEQ(test, wrapped, t_civ10_wrapped, SECURITY_KEY_LEN);
}

/**
 * pon_security_key_name_test() - the Key_Name input against Appendix C.IV.10
 * @test: the test case
 *
 * Lays the message out as security_key_name_get() does: the key, then
 * PON_PLOAM_KEY_NAME_CONSTANT. Hashes it under the KEK of the appendix.
 */
static void pon_security_key_name_test(struct kunit *test)
{
	u8 msg[SECURITY_CONFIRM_MSG_LEN], name[SECURITY_KEY_LEN] = {};

	memcpy(msg, t_civ10_key, SECURITY_KEY_LEN);
	memcpy(msg + SECURITY_KEY_LEN, PON_PLOAM_KEY_NAME_CONSTANT,
	       PON_PLOAM_KEY_NAME_CONSTANT_LEN);

	KUNIT_ASSERT_EQ(test, t_aes_cmac(t_civ10_kek, msg, sizeof(msg), name),
			0);
	KUNIT_EXPECT_MEMEQ(test, name, t_civ10_key_name, SECURITY_KEY_LEN);
}

/**
 * pon_security_default_msk_test() - the MSK of the default Registration_ID
 * @test: the test case
 *
 * Formula C.15-2 of ITU-T G.9807.1 clause C.15.3.2 over thirty-six zero
 * bytes, under the default PLOAM_IK.
 */
static void pon_security_default_msk_test(struct kunit *test)
{
	u8 ploam_ik[SECURITY_KEY_LEN], reg_id[PON_PLOAM_REG_ID_LEN] = {};
	u8 msk[SECURITY_KEY_LEN] = {};

	memset(ploam_ik, PON_PLOAM_DEFAULT_PLOAM_IK_BYTE, sizeof(ploam_ik));

	KUNIT_ASSERT_EQ(test, t_aes_cmac(ploam_ik, reg_id, sizeof(reg_id), msk),
			0);
	KUNIT_EXPECT_MEMEQ(test, msk, security_default_msk, SECURITY_KEY_LEN);
}

/**
 * struct t_hw - the key hardware of the PON MAC as the stubs below keep it
 * @slot: the key slots, by enum airoha_pon_key_slot
 * @genk: the output of every key derivation
 * @rx_valid: the receive valid bits of the data key slots
 * @omci_index: the OMCI integrity key index, set and read as CUR_KIDX
 * @ploam_index: the PLOAM integrity key index, set and read as CUR_KIDX
 */
struct t_hw {
	u8 slot[T_SLOTS][SECURITY_KEY_LEN];
	u8 genk[SECURITY_KEY_LEN];
	u32 rx_valid;
	int omci_index;
	int ploam_index;
};

static struct t_hw t_hw;

/**
 * t_key_write() - the stub of airoha_pon_key_write()
 * @pon: the PON MAC
 * @slot: the key slot
 * @key: the key, or NULL to clear the slot
 *
 * Return: 0, or -EINVAL for an unknown slot.
 */
static int t_key_write(struct airoha_pon *pon, int slot, const u8 *key)
{
	if (slot < 0 || slot >= T_SLOTS)
		return -EINVAL;
	if (key)
		memcpy(t_hw.slot[slot], key, SECURITY_KEY_LEN);
	else
		memset(t_hw.slot[slot], 0, SECURITY_KEY_LEN);
	return 0;
}

/**
 * t_key_index_set() - the stub of airoha_pon_key_index_set()
 * @pon: the PON MAC
 * @omci: the OMCI integrity key when true, the PLOAM one when false
 * @index: the key index
 */
static void t_key_index_set(struct airoha_pon *pon, bool omci, u8 index)
{
	if (omci)
		t_hw.omci_index = index;
	else
		t_hw.ploam_index = index;
}

/**
 * t_key_index_get() - the stub of airoha_pon_key_index_get()
 * @pon: the PON MAC
 * @omci: the OMCI integrity key when true, the PLOAM one when false
 *
 * Return: the index last set, as CUR_KIDX reads after SW_SET_KIDX.
 */
static u8 t_key_index_get(struct airoha_pon *pon, bool omci)
{
	return omci ? t_hw.omci_index : t_hw.ploam_index;
}

/**
 * t_keygen_run() - the stub of airoha_pon_keygen_run()
 * @pon: the PON MAC
 * @cmd: the derivation
 *
 * Return: 0.
 */
static int t_keygen_run(struct airoha_pon *pon, u32 cmd)
{
	return 0;
}

/**
 * t_keygen_read() - the stub of airoha_pon_keygen_read()
 * @pon: the PON MAC
 * @out: the output
 * @key: filled with the output of every derivation
 *
 * Return: 0.
 */
static int t_keygen_read(struct airoha_pon *pon, int out, u8 *key)
{
	memcpy(key, t_hw.genk, SECURITY_KEY_LEN);
	return 0;
}

/**
 * t_rx_key_valid() - the stub of airoha_pon_rx_key_valid()
 * @pon: the PON MAC
 * @slot: the data key slot
 * @valid: the new valid bit
 *
 * Return: 0.
 */
static int t_rx_key_valid(struct airoha_pon *pon, int slot, bool valid)
{
	if (valid)
		t_hw.rx_valid |= BIT(slot);
	else
		t_hw.rx_valid &= ~BIT(slot);
	return 0;
}

/**
 * t_tx_key_invalidate() - the stub of airoha_pon_tx_key_invalidate()
 * @pon: the PON MAC
 */
static void t_tx_key_invalidate(struct airoha_pon *pon)
{
}

/**
 * t_mac_held() - the stub of airoha_pon_mac_held()
 * @pon: the PON MAC
 *
 * Return: false, the MAC runs.
 */
static bool t_mac_held(struct airoha_pon *pon)
{
	return false;
}

/**
 * t_pon() - a PON MAC on the key hardware of struct t_hw
 * @test: the test case
 *
 * Every slot holds T_UNWRITTEN and every key derivation outputs T_DERIVED.
 * The key indices start at group 0, as after the Registration in O4.
 *
 * Return: the PON MAC.
 */
static struct airoha_pon *t_pon(struct kunit *test)
{
	struct airoha_pon *pon;

	pon = kunit_kzalloc(test, sizeof(*pon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pon);
	memset(&t_hw, 0, sizeof(t_hw));
	memset(t_hw.slot, T_UNWRITTEN, sizeof(t_hw.slot));
	memset(t_hw.genk, T_DERIVED, sizeof(t_hw.genk));
	kunit_activate_static_stub(test, airoha_pon_key_write, t_key_write);
	kunit_activate_static_stub(test, airoha_pon_key_index_set,
				   t_key_index_set);
	kunit_activate_static_stub(test, airoha_pon_key_index_get,
				   t_key_index_get);
	kunit_activate_static_stub(test, airoha_pon_keygen_run, t_keygen_run);
	kunit_activate_static_stub(test, airoha_pon_keygen_read,
				   t_keygen_read);
	kunit_activate_static_stub(test, airoha_pon_rx_key_valid,
				   t_rx_key_valid);
	kunit_activate_static_stub(test, airoha_pon_tx_key_invalidate,
				   t_tx_key_invalidate);
	kunit_activate_static_stub(test, airoha_pon_mac_held, t_mac_held);
	return pon;
}

/**
 * t_slot_is() - whether every byte of a key slot holds one value
 * @slot: an enum airoha_pon_key_slot value
 * @fill: the value
 *
 * Return: true when the 16 bytes all equal @fill.
 */
static bool t_slot_is(int slot, u8 fill)
{
	return !memchr_inv(t_hw.slot[slot], fill, SECURITY_KEY_LEN);
}

static void t_sma_keys_discarded(struct kunit *test,
				 const struct airoha_pon_security *sec)
{
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_MSK, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK0, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK1, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK0, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK1, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK0, 0));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK1,
					  PON_PLOAM_DEFAULT_PLOAM_IK_BYTE));
	KUNIT_EXPECT_FALSE(test, memchr_inv(sec->kek, 0, sizeof(sec->kek)));
}

/**
 * pon_security_msk_set_test() - an OMCI authentication switches the keys
 * @test: the test case
 *
 * The MSK goes into its register and the keys of the authentication into
 * the idle group; the keys in use stay. The OMCI index switches at once,
 * the PLOAM and KEK indices at the first Request_Registration only; a
 * repeated one keeps them. A reset ends the association, clears the MSK
 * and the keys derived from it, puts the default PLOAM_IK back into group 1
 * and marks the keys stale, so the next activation derives both groups
 * again.
 */
static void pon_security_msk_set_test(struct kunit *test)
{
	struct airoha_pon *pon = t_pon(test);
	struct airoha_pon_security *sec = &pon->security;
	u8 msk[SECURITY_KEY_LEN];

	memset(msk, 0x5a, sizeof(msk));
	KUNIT_ASSERT_EQ(test, airoha_pon_security_msk_set(pon, msk), 0);
	KUNIT_EXPECT_MEMEQ(test, t_hw.slot[AIROHA_PON_KEY_MSK], msk,
			   SECURITY_KEY_LEN);
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK1,
					  T_DERIVED));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK1,
					  T_DERIVED));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK1,
					  T_DERIVED));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK0,
					  T_UNWRITTEN));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK0,
					  T_UNWRITTEN));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK0,
					  T_UNWRITTEN));
	KUNIT_EXPECT_EQ(test, t_hw.omci_index, 1);
	KUNIT_EXPECT_EQ(test, t_hw.ploam_index, 0);
	KUNIT_EXPECT_EQ(test, security_kek_group(pon), 0);
	KUNIT_EXPECT_TRUE(test, sec->sma_valid);
	KUNIT_EXPECT_FALSE(test, sec->keys_stale);

	airoha_pon_security_registration(pon);
	KUNIT_EXPECT_EQ(test, t_hw.ploam_index, 1);
	KUNIT_EXPECT_EQ(test, security_kek_group(pon), 1);
	airoha_pon_security_registration(pon);
	KUNIT_EXPECT_EQ(test, t_hw.ploam_index, 1);
	KUNIT_EXPECT_EQ(test, security_kek_group(pon), 1);
	KUNIT_EXPECT_EQ(test, t_hw.omci_index, 1);

	airoha_pon_security_reset(pon);
	KUNIT_EXPECT_FALSE(test, sec->sma_valid);
	KUNIT_EXPECT_FALSE(test, sec->sma_switch_pending);
	KUNIT_EXPECT_FALSE(test, memchr_inv(sec->sma_msk, 0, SECURITY_KEY_LEN));
	KUNIT_EXPECT_TRUE(test, sec->keys_stale);
	t_sma_keys_discarded(test, sec);
}

static void pon_security_msk_again_test(struct kunit *test)
{
	struct airoha_pon *pon = t_pon(test);
	struct airoha_pon_security *sec = &pon->security;
	u8 msk[SECURITY_KEY_LEN];

	memset(msk, 0x5a, sizeof(msk));
	KUNIT_ASSERT_EQ(test, airoha_pon_security_msk_set(pon, msk), 0);
	airoha_pon_security_registration(pon);

	memset(msk, 0x6b, sizeof(msk));
	KUNIT_ASSERT_EQ(test, airoha_pon_security_msk_set(pon, msk), 0);
	airoha_pon_security_registration(pon);
	KUNIT_EXPECT_EQ(test, t_hw.ploam_index, 0);
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK1,
					  T_DERIVED));

	airoha_pon_security_reset(pon);
	KUNIT_EXPECT_TRUE(test, sec->keys_stale);
	t_sma_keys_discarded(test, sec);
}

static void pon_security_reset_no_sma_test(struct kunit *test)
{
	struct airoha_pon *pon = t_pon(test);

	airoha_pon_security_reset(pon);
	KUNIT_EXPECT_FALSE(test, pon->security.keys_stale);
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_MSK, T_UNWRITTEN));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK0,
					  T_UNWRITTEN));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK0,
					  T_UNWRITTEN));
}

/**
 * pon_security_msk_twice_test() - a second authentication before the
 * Registration of the first
 * @test: the test case
 *
 * The PLOAM_IK and the KEK in use stay; the second authentication
 * derives them again into the group the first one prepared, and its
 * OMCI_IK into the group the OMCI index left.
 */
static void pon_security_msk_twice_test(struct kunit *test)
{
	struct airoha_pon *pon = t_pon(test);
	u8 msk[SECURITY_KEY_LEN];

	memset(msk, 0x5a, sizeof(msk));
	KUNIT_ASSERT_EQ(test, airoha_pon_security_msk_set(pon, msk), 0);
	memset(t_hw.slot[AIROHA_PON_KEY_PLOAM_IK0], T_OLD, SECURITY_KEY_LEN);
	memset(t_hw.slot[AIROHA_PON_KEY_KEK0], T_OLD, SECURITY_KEY_LEN);
	memset(t_hw.genk, T_DERIVED2, SECURITY_KEY_LEN);

	memset(msk, 0x6b, sizeof(msk));
	KUNIT_ASSERT_EQ(test, airoha_pon_security_msk_set(pon, msk), 0);
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK0,
					  T_OLD));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK0, T_OLD));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_PLOAM_IK1,
					  T_DERIVED2));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_KEK1,
					  T_DERIVED2));
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_OMCI_IK0,
					  T_DERIVED2));
	KUNIT_EXPECT_EQ(test, t_hw.omci_index, 0);

	airoha_pon_security_registration(pon);
	KUNIT_EXPECT_EQ(test, t_hw.ploam_index, 1);
	KUNIT_EXPECT_EQ(test, security_kek_group(pon), 1);
}

/**
 * pon_security_sma_keys_test() - the slots a PON-TAG change leaves alone
 * @test: the test case
 *
 * Only the slots that hold keys of the association are taken out of the
 * default and the registration derivations; without an association none.
 */
static void pon_security_sma_keys_test(struct kunit *test)
{
	struct airoha_pon_security sec = {
		.sma_valid = true,
		.sma_omci_group = SECURITY_GROUP1,
		.sma_ploam_group = SECURITY_GROUP0,
	};

	KUNIT_EXPECT_EQ(test, security_sma_keys(&sec, SECURITY_GROUP1),
			SECURITY_KEY_OMCI);
	KUNIT_EXPECT_EQ(test, security_sma_keys(&sec, SECURITY_GROUP0),
			SECURITY_KEY_PLOAM | SECURITY_KEY_KEK);
	sec.sma_valid = false;
	KUNIT_EXPECT_EQ(test, security_sma_keys(&sec, SECURITY_GROUP0), 0);
	KUNIT_EXPECT_EQ(test, security_sma_keys(&sec, SECURITY_GROUP1), 0);
}

/**
 * pon_security_bcast_key_test() - a broadcast key reaches its slot
 * @test: the test case
 *
 * The key is decrypted under the KEK in use; the FIPS-197 example of
 * AES-128 is the wrapped key. Index 1 takes AES_BC_IDX0, index 2
 * AES_BC_IDX1, each valid to receive; a clear empties the slot.
 */
static void pon_security_bcast_key_test(struct kunit *test)
{
	static const u8 wrapped[SECURITY_KEY_LEN] = {
		0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
		0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a,
	};
	static const u8 plain[SECURITY_KEY_LEN] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
	};
	static const u8 kek[SECURITY_KEY_LEN] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	};
	struct airoha_pon *pon = t_pon(test);

	memcpy(pon->security.kek[security_kek_group(pon)], kek, sizeof(kek));
	KUNIT_EXPECT_EQ(test,
			airoha_pon_security_bcast_key_set(pon, 1, wrapped), 0);
	KUNIT_EXPECT_MEMEQ(test, t_hw.slot[AIROHA_PON_KEY_AES_BC0], plain,
			   SECURITY_KEY_LEN);
	KUNIT_EXPECT_EQ(test, t_hw.rx_valid, BIT(AIROHA_PON_KEY_AES_BC0));

	KUNIT_EXPECT_EQ(test,
			airoha_pon_security_bcast_key_set(pon, 2, wrapped), 0);
	KUNIT_EXPECT_MEMEQ(test, t_hw.slot[AIROHA_PON_KEY_AES_BC1], plain,
			   SECURITY_KEY_LEN);

	KUNIT_EXPECT_EQ(test, airoha_pon_security_bcast_key_set(pon, 1, NULL),
			0);
	KUNIT_EXPECT_TRUE(test, t_slot_is(AIROHA_PON_KEY_AES_BC0, 0));
	KUNIT_EXPECT_EQ(test, t_hw.rx_valid, BIT(AIROHA_PON_KEY_AES_BC1));
	KUNIT_EXPECT_EQ(test,
			airoha_pon_security_bcast_key_set(pon, 3, wrapped),
			-EINVAL);
}

static struct kunit_case airoha_pon_security_test_cases[] = {
	KUNIT_CASE_PARAM(pon_security_confirm_test,
			 t_confirm_gen_params),
	KUNIT_CASE_PARAM(pon_security_confirm_nokey_test,
			 t_confirm_gen_params),
	KUNIT_CASE_PARAM(pon_security_generate_test,
			 t_generate_gen_params),
	KUNIT_CASE(pon_security_key_wrap_test),
	KUNIT_CASE(pon_security_key_name_test),
	KUNIT_CASE(pon_security_default_msk_test),
	KUNIT_CASE(pon_security_msk_set_test),
	KUNIT_CASE(pon_security_msk_twice_test),
	KUNIT_CASE(pon_security_msk_again_test),
	KUNIT_CASE(pon_security_reset_no_sma_test),
	KUNIT_CASE(pon_security_sma_keys_test),
	KUNIT_CASE(pon_security_bcast_key_test),
	{}
};

static struct kunit_suite airoha_pon_security_test_suite = {
	.name = "airoha_pon_security",
	.test_cases = airoha_pon_security_test_cases,
};

kunit_test_suite(airoha_pon_security_test_suite);
