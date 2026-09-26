// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 AIROHA Inc
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * The XG(S)-PON key machinery: the integrity key indices; the master
 * session key and the keys the MAC derives from it; the master session key
 * of an OMCI authentication; the broadcast data keys; the unicast data key
 * exchange with its TK4 and TK5 timers. Everything here runs in the
 * context net/pon lends the driver, so the key state is never touched from
 * two contexts at once.
 */

#include <crypto/aes.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/types.h>

#include <net/pon.h>

#include "airoha_pon.h"

#define SECURITY_KEY_LEN		AIROHA_PON_KEY_LEN
#define SECURITY_CONFIRM_MSG_LEN	(2 * SECURITY_KEY_LEN)
#define SECURITY_CMAC_RESULT_LEN	(SECURITY_KEY_LEN + 1)
#define SECURITY_KEY_OMCI		BIT(0)
#define SECURITY_KEY_PLOAM		BIT(1)
#define SECURITY_KEY_KEK		BIT(2)
#define SECURITY_KEYS_ALL		GENMASK(2, 0)

/**
 * enum security_key_group - the two integrity key groups of the MAC
 * @SECURITY_GROUP0: the keys derived from the ONU's registration id, key
 *	index 0
 * @SECURITY_GROUP1: the keys derived from the default registration id, with
 *	the default PLOAM_IK, key index 1
 */
enum security_key_group {
	SECURITY_GROUP0,
	SECURITY_GROUP1,
};

/**
 * enum security_key_state - the ONU key exchange states
 * @SECURITY_KN0: Key Inactive
 * @SECURITY_KN1: Key Generating
 * @SECURITY_KN2: Key Ack Waiting
 * @SECURITY_KN3: Key Ack
 * @SECURITY_KN4: Key Active
 *
 * ITU-T G.9807.1 clause C.15.5.3.3.
 */
enum security_key_state {
	SECURITY_KN0,
	SECURITY_KN1,
	SECURITY_KN2,
	SECURITY_KN3,
	SECURITY_KN4,
};

/**
 * enum security_confirm_action - the answer to a Key_Control(Confirm)
 * @SECURITY_CONFIRM_IGNORE: no state transition; the key slots, their valid
 *	bits and the timers stay as they are
 * @SECURITY_CONFIRM_CHECK: Key_Report(ExistingKey) for the active key, no
 *	state transition
 * @SECURITY_CONFIRM_SWITCH: the key in exchange becomes the transmit key,
 *	through KN3 to KN4
 *
 * ITU-T G.9807.1 clause C.15.5.3.3.
 */
enum security_confirm_action {
	SECURITY_CONFIRM_IGNORE,
	SECURITY_CONFIRM_CHECK,
	SECURITY_CONFIRM_SWITCH,
};

/**
 * enum security_generate_action - the answer to a Key_Control(Generate)
 * @SECURITY_GENERATE_NEW: a new key for an index that holds no key in use
 * @SECURITY_GENERATE_RESEND: Key_Report(NewKey) again for the key in
 *	exchange
 * @SECURITY_GENERATE_REVOKE: the active key stops; a new key for its index
 *
 * In KN2 a new key replaces the key in exchange, which is discarded. See
 * ITU-T G.9807.1 clauses C.15.5.3.1 and C.15.5.3.3.
 */
enum security_generate_action {
	SECURITY_GENERATE_NEW,
	SECURITY_GENERATE_RESEND,
	SECURITY_GENERATE_REVOKE,
};

static const u8 security_default_msk[SECURITY_KEY_LEN] =
	PON_PLOAM_DEFAULT_MSK;

/**
 * airoha_pon_security_ploam_ik_idx_get() - read the PLOAM key index in use
 * @pon: the PON MAC
 *
 * Reads CUR_KIDX, which the MAC maintains; its reset value is 1, the group of
 * the default PLOAM_IK (ITU-T G.9807.1 clause C.15.8.1). The guide does not
 * say when the field changes. The driver assumes what the vendor driver
 * does: the MAC switches it to key group 0 in O4, where it sends the
 * Registration. It also assumes that the MAC reset of a deactivation
 * returns it to group 1.
 *
 * Context: Any context.
 * Return: the index, 0 or 1.
 */
u8 airoha_pon_security_ploam_ik_idx_get(struct airoha_pon *pon)
{
	return airoha_pon_key_index_get(pon, false);
}

/**
 * airoha_pon_security_omci_ik_idx_get() - read the OMCI key index in use
 * @pon: the PON MAC
 *
 * Reads CUR_KIDX, which the MAC switches as for the PLOAM key.
 *
 * Context: Any context.
 * Return: the index, 0 or 1.
 */
u8 airoha_pon_security_omci_ik_idx_get(struct airoha_pon *pon)
{
	return airoha_pon_key_index_get(pon, true);
}

/**
 * security_kek_group() - the key group of the KEK in use
 * @pon: the PON MAC
 *
 * The KEK changes group together with the PLOAM integrity key: without a
 * secure mutual association (ITU-T G.9807.1 clause C.15.3) and with one,
 * whose Registration commits both (clause C.15.8.2).
 *
 * Context: Any context.
 * Return: SECURITY_GROUP0 or SECURITY_GROUP1.
 */
static int security_kek_group(struct airoha_pon *pon)
{
	return airoha_pon_security_ploam_ik_idx_get(pon);
}

/**
 * security_key_install() - derive one key and write it to its slot
 * @pon: the PON MAC
 * @cmd: the derivation, an AIROHA_PON_KEYGEN_* value
 * @slot: the key slot, an enum airoha_pon_key_slot value
 * @key: filled with the sixteen key bytes, or NULL when no copy is kept
 *
 * The key passes through a stack buffer, which is cleared afterwards.
 *
 * Context: The instance's context.
 * Return: 0, -ETIMEDOUT if the derivation does not finish, or -EINVAL for an
 * unknown slot.
 */
static int security_key_install(struct airoha_pon *pon, u32 cmd, int slot,
				u8 *key)
{
	u8 buf[SECURITY_KEY_LEN];
	int ret;

	ret = airoha_pon_keygen_run(pon, cmd);
	if (!ret)
		ret = airoha_pon_keygen_read(pon, AIROHA_PON_KEY_OUT_HW, buf);
	if (!ret)
		ret = airoha_pon_key_write(pon, slot, buf);
	if (!ret && key)
		memcpy(key, buf, SECURITY_KEY_LEN);

	memzero_explicit(buf, sizeof(buf));
	return ret;
}

/**
 * security_keys_install() - derive keys of one group from the loaded SK
 * @pon: the PON MAC
 * @group: SECURITY_GROUP0 or SECURITY_GROUP1
 * @keys: the keys to derive, SECURITY_KEY_* bits
 *
 * Derives the OMCI_IK, the PLOAM_IK and the KEK that @keys names from the
 * SK the MAC holds (formulas C.15-4 to C.15-6 of ITU-T G.9807.1 clause
 * C.15.3.3) into the slots of @group. Only the KEK keeps a driver copy, for
 * the key wrap.
 *
 * Context: The instance's context.
 * Return: 0, or -ETIMEDOUT if a derivation does not finish.
 */
static int security_keys_install(struct airoha_pon *pon, int group,
				 unsigned int keys)
{
	int ret = 0;

	if (keys & SECURITY_KEY_OMCI)
		ret = security_key_install(pon, AIROHA_PON_KEYGEN_OMCI_IK,
					   AIROHA_PON_KEY_OMCI_IK0 + group,
					   NULL);
	if (!ret && (keys & SECURITY_KEY_PLOAM))
		ret = security_key_install(pon, AIROHA_PON_KEYGEN_PLOAM_IK,
					   AIROHA_PON_KEY_PLOAM_IK0 + group,
					   NULL);
	if (!ret && (keys & SECURITY_KEY_KEK))
		ret = security_key_install(pon, AIROHA_PON_KEYGEN_KEK,
					   AIROHA_PON_KEY_KEK0 + group,
					   pon->security.kek[group]);
	return ret;
}

static int security_default_ploam_ik_write(struct airoha_pon *pon)
{
	u8 ploam_ik[SECURITY_KEY_LEN];

	memset(ploam_ik, PON_PLOAM_DEFAULT_PLOAM_IK_BYTE, sizeof(ploam_ik));

	return airoha_pon_key_write(pon, AIROHA_PON_KEY_PLOAM_IK1, ploam_ik);
}

/**
 * security_default_keys_derive() - derive key group 1
 * @pon: the PON MAC
 * @keys: the keys of the group to derive, SECURITY_KEY_* bits; the others
 *	keep their slots
 *
 * Loads the MSK of the default registration id, then derives the SK, the
 * OMCI_IK and the KEK from it (formulas C.15-3, C.15-4 and C.15-6 of ITU-T
 * G.9807.1 clause C.15.3.3). The PLOAM_IK of the group is the default key of
 * clause C.15.8.1: the byte PON_PLOAM_DEFAULT_PLOAM_IK_BYTE (0x55) repeated
 * sixteen times. Only the KEK keeps a driver copy, for the key wrap; the SK
 * stays in the MAC, which derives the other keys from it.
 *
 * The default registration id is thirty-six zero bytes (Table C.11.25). Its
 * MSK is formula C.15-2 of clause C.15.3.2: AES-CMAC(default PLOAM_IK,
 * Registration_ID). security_default_msk holds this MSK, the
 * PON_PLOAM_DEFAULT_MSK of net/pon, as a constant because the MAC derives
 * an MSK only from the registration id programmed into it, which is the
 * ONU's own.
 *
 * Context: The instance's context.
 * Return: 0, or -ETIMEDOUT if a derivation does not finish.
 */
static int security_default_keys_derive(struct airoha_pon *pon,
					unsigned int keys)
{
	int ret;

	if (!keys)
		return 0;
	ret = airoha_pon_key_write(pon, AIROHA_PON_KEY_MSK,
				   security_default_msk);
	if (ret)
		return ret;

	ret = airoha_pon_keygen_run(pon, AIROHA_PON_KEYGEN_SK);
	if (ret)
		return ret;

	ret = security_keys_install(pon, SECURITY_GROUP1,
				    keys & ~SECURITY_KEY_PLOAM);
	if (ret || !(keys & SECURITY_KEY_PLOAM))
		return ret;

	return security_default_ploam_ik_write(pon);
}

/**
 * security_reg_id_keys_derive() - derive key group 0
 * @pon: the PON MAC
 * @keys: the keys of the group to derive, SECURITY_KEY_* bits; the others
 *	keep their slots
 *
 * Derives the MSK from the registration id programmed into the MAC (formula
 * C.15-2 of ITU-T G.9807.1 clause C.15.3.2). Then derives the SK, the
 * OMCI_IK, the PLOAM_IK and the KEK from it (formulas C.15-3 to C.15-6 of
 * clause C.15.3.3). Only the KEK keeps a driver copy, for the key wrap.
 *
 * Context: The instance's context.
 * Return: 0, or -ETIMEDOUT if a derivation does not finish.
 */
static int security_reg_id_keys_derive(struct airoha_pon *pon,
				       unsigned int keys)
{
	u8 msk[SECURITY_KEY_LEN];
	int ret;

	if (!keys)
		return 0;
	ret = airoha_pon_keygen_run(pon, AIROHA_PON_KEYGEN_REG_MSK);
	if (!ret)
		ret = airoha_pon_keygen_read(pon, AIROHA_PON_KEY_OUT_REG_MSK,
					     msk);
	if (!ret)
		ret = airoha_pon_key_write(pon, AIROHA_PON_KEY_MSK, msk);
	memzero_explicit(msk, sizeof(msk));
	if (ret)
		return ret;

	ret = airoha_pon_keygen_run(pon, AIROHA_PON_KEYGEN_SK);
	if (ret)
		return ret;

	return security_keys_install(pon, SECURITY_GROUP0, keys);
}

/**
 * security_sma_keys_derive() - derive the keys of an OMCI authentication
 * @pon: the PON MAC
 * @msk: the master session key of the authentication
 * @omci_group: the key group the OMCI_IK goes into
 * @ploam_group: the key group the PLOAM_IK and the KEK go into
 *
 * Loads @msk, then derives the SK and from it the OMCI_IK, the PLOAM_IK
 * and the KEK (formulas C.15-3 to C.15-6 of ITU-T G.9807.1 clause
 * C.15.3.3), as for the MSK of an OMCI authentication (clause C.15.3.2).
 * The KEK goes into the group of the PLOAM_IK, which it follows.
 *
 * Context: The instance's context.
 * Return: 0, or -ETIMEDOUT if a derivation does not finish.
 */
static int security_sma_keys_derive(struct airoha_pon *pon, const u8 *msk,
				    int omci_group, int ploam_group)
{
	int ret;

	ret = airoha_pon_key_write(pon, AIROHA_PON_KEY_MSK, msk);
	if (!ret)
		ret = airoha_pon_keygen_run(pon, AIROHA_PON_KEYGEN_SK);
	if (!ret)
		ret = security_keys_install(pon, omci_group, SECURITY_KEY_OMCI);
	if (!ret)
		ret = security_keys_install(pon, ploam_group,
					    SECURITY_KEY_PLOAM |
					    SECURITY_KEY_KEK);
	return ret;
}

/**
 * security_sma_keys() - the keys of a group that hold association keys
 * @sec: the key machinery
 * @group: SECURITY_GROUP0 or SECURITY_GROUP1
 *
 * Return: the SECURITY_KEY_* bits of the keys of @group that the OMCI
 * authentication derived, none without an association.
 */
static unsigned int security_sma_keys(const struct airoha_pon_security *sec,
				      int group)
{
	unsigned int keys = 0;

	if (!sec->sma_valid)
		return 0;
	if (sec->sma_omci_group == group)
		keys |= SECURITY_KEY_OMCI;
	if (sec->sma_ploam_group == group)
		keys |= SECURITY_KEY_PLOAM | SECURITY_KEY_KEK;
	return keys;
}

/**
 * security_key_wrap() - encrypt one 16-byte block under a KEK
 * @kek: the key encryption key, SECURITY_KEY_LEN bytes
 * @key: the block, SECURITY_KEY_LEN bytes
 * @out: filled with the encrypted block
 *
 * The AES-ECB of ITU-T G.9807.1 clause C.15.5.2, which makes the
 * KEK_Encrypted_key of Table C.11.26 from a data key.
 *
 * Context: Any context.
 * Return: 0, or the error of aes_expandkey(), which leaves @out alone.
 */
static int security_key_wrap(const u8 *kek, const u8 *key, u8 *out)
{
	struct crypto_aes_ctx ctx;
	int ret;

	ret = aes_expandkey(&ctx, kek, SECURITY_KEY_LEN);
	if (!ret)
		aes_encrypt(&ctx, out, key);

	memzero_explicit(&ctx, sizeof(ctx));
	return ret;
}

/**
 * security_uc_key_create() - generate a unicast data key and wrap it
 * @pon: the PON MAC
 * @group: the key pair entry, SECURITY_GROUP0 or SECURITY_GROUP1
 *
 * Draws a random key, writes it to the unicast key slot of @group and
 * encrypts it under the active KEK into @pon->security.wrapped_key with
 * security_key_wrap(). The draw waits for the random number generator to
 * be seeded, as ITU-T G.9807.1 clause C.15.5.3.1 asks for a generator
 * suitable for cryptographic purposes.
 *
 * Context: The instance's context. Sleeps.
 * Return: 0, the error of get_random_bytes_wait(), which leaves the slot
 * alone, or the error of security_key_wrap().
 */
static int security_uc_key_create(struct airoha_pon *pon, int group)
{
	struct airoha_pon_security *sec = &pon->security;
	u8 key[SECURITY_KEY_LEN];
	int ret;

	ret = get_random_bytes_wait(key, sizeof(key));
	if (ret) {
		memzero_explicit(key, sizeof(key));
		return ret;
	}

	memcpy(sec->uc_key[group], key, sizeof(key));
	airoha_pon_key_write(pon, AIROHA_PON_KEY_AES_UC0 + group, key);

	ret = security_key_wrap(sec->kek[security_kek_group(pon)], key,
				sec->wrapped_key);

	memzero_explicit(key, sizeof(key));
	return ret;
}

/**
 * security_timer_start() - start or restart a key exchange timer
 * @pon: the PON MAC
 * @dwork: the timer, @pon->security.tk4 or @pon->security.tk5
 * @ms: the timeout in milliseconds
 *
 * Context: Any context.
 */
static void security_timer_start(struct airoha_pon *pon,
				 struct pon_delayed_work *dwork, u32 ms)
{
	pon_delayed_work_queue(pon->pdev, dwork, msecs_to_jiffies(ms));
}

/**
 * security_timer_stop() - stop a key exchange timer
 * @pon: the PON MAC
 * @dwork: the timer, @pon->security.tk4 or @pon->security.tk5
 *
 * Context: Called with the net/pon instance lock held.
 */
static void security_timer_stop(struct airoha_pon *pon,
				struct pon_delayed_work *dwork)
{
	pon_delayed_work_cancel(pon->pdev, dwork);
}

/**
 * security_data_keys_drop() - make data keys invalid and optionally clear them
 * @pon: the PON MAC
 * @last: the last slot, AIROHA_PON_KEY_AES_UC1 for the two unicast keys or
 *	AIROHA_PON_KEY_AES_BC1 for all four data keys
 * @clear: also clear the key bytes of the slots
 *
 * Makes the transmit key invalid first, so that no slot is cleared while
 * the MAC encrypts with it. Then makes the slots from AIROHA_PON_KEY_AES_UC0
 * to @last invalid to receive. Without a valid key the ONU transmits
 * unencrypted (ITU-T G.9807.1 clause C.15.5.1).
 *
 * Context: Any context.
 */
static void security_data_keys_drop(struct airoha_pon *pon, int last,
				    bool clear)
{
	int slot;

	airoha_pon_tx_key_invalidate(pon);
	for (slot = AIROHA_PON_KEY_AES_UC0; slot <= last; slot++) {
		airoha_pon_rx_key_valid(pon, slot, false);
		if (clear)
			airoha_pon_key_write(pon, slot, NULL);
	}
}

/**
 * security_uc_key_clear() - clear one unicast data key slot and its copy
 * @pon: the PON MAC
 * @group: the key pair entry, SECURITY_GROUP0 or SECURITY_GROUP1
 *
 * Clears the slot of the MAC and the driver copy together, so that no copy
 * outlives its slot. The caller makes the slot invalid to receive first.
 *
 * Context: Any context.
 */
static void security_uc_key_clear(struct airoha_pon *pon, int group)
{
	airoha_pon_key_write(pon, AIROHA_PON_KEY_AES_UC0 + group, NULL);
	memzero_explicit(pon->security.uc_key[group], SECURITY_KEY_LEN);
}

/**
 * security_key_abort() - abort the key exchange
 * @pon: the PON MAC
 *
 * Stops TK4 and TK5 and returns to KN0, where no key is active (ITU-T
 * G.9807.1 clause C.15.5.3.3). Makes the transmit key and both unicast data
 * keys invalid. Clears both keys, their driver copies and the wrapped key.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void security_key_abort(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	security_timer_stop(pon, &sec->tk4);
	security_timer_stop(pon, &sec->tk5);
	sec->state = SECURITY_KN0;
	sec->active_index = 0;

	security_data_keys_drop(pon, AIROHA_PON_KEY_AES_UC1, false);
	security_uc_key_clear(pon, SECURITY_GROUP0);
	security_uc_key_clear(pon, SECURITY_GROUP1);
	memzero_explicit(sec->wrapped_key, sizeof(sec->wrapped_key));
}

/**
 * security_key_discard() - drop the key in exchange
 * @pon: the PON MAC
 * @index: the key index of the key in exchange
 *
 * Stops TK5, makes the key invalid to receive and clears its slot, the
 * driver copy and the wrapped key. ITU-T G.9807.1 clause C.15.5.3.3 knows an
 * old key and a new key only; a key in exchange that a new key replaces is
 * neither.
 *
 * Context: Called with the net/pon instance lock held.
 */
static void security_key_discard(struct airoha_pon *pon, u8 index)
{
	struct airoha_pon_security *sec = &pon->security;
	int group = index - PON_PLOAM_KEY_INDEX_FIRST;

	security_timer_stop(pon, &sec->tk5);
	airoha_pon_rx_key_valid(pon, AIROHA_PON_KEY_AES_UC0 + group, false);
	security_uc_key_clear(pon, group);
	memzero_explicit(sec->wrapped_key, sizeof(sec->wrapped_key));
}

/**
 * security_key_revoke() - stop the active key before its slot is rewritten
 * @pon: the PON MAC
 *
 * Makes the transmit key invalid and forgets the active key. Until the next
 * Confirm the ONU transmits unencrypted (ITU-T G.9807.1 clause C.15.5.1).
 *
 * Context: The instance's context.
 */
static void security_key_revoke(struct airoha_pon *pon)
{
	airoha_pon_tx_key_invalidate(pon);
	pon->security.active_index = 0;
}

/**
 * security_key_new() - enter Key Generating and make a new key
 * @pon: the PON MAC
 * @index: the key index of the new key
 * @action: SECURITY_GENERATE_NEW, or SECURITY_GENERATE_REVOKE when @index
 *	names the active key
 *
 * In KN2 discards the key in exchange first. For SECURITY_GENERATE_REVOKE
 * stops the active key. Starts TK4 on the entry from KN0 or KN4: TK4 bounds
 * the whole stay in KN1, KN2 and KN3. Moves to KN1 and makes the slot of the
 * new key invalid to receive, so no slot is written while the MAC may use
 * it. Moves to KN2 once the key is made and wrapped. See ITU-T G.9807.1
 * clauses C.15.5.3.1 and C.15.5.3.3.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Sleeps.
 * Return: 0, or the error of security_uc_key_create(), which leaves the
 * state in KN1.
 */
static int security_key_new(struct airoha_pon *pon, u8 index,
			    enum security_generate_action action)
{
	struct airoha_pon_security *sec = &pon->security;
	int group = index - PON_PLOAM_KEY_INDEX_FIRST;
	int ret;

	if (sec->state == SECURITY_KN2)
		security_key_discard(pon, sec->report_index);
	if (action == SECURITY_GENERATE_REVOKE)
		security_key_revoke(pon);
	if (sec->state == SECURITY_KN0 || sec->state == SECURITY_KN4)
		security_timer_start(pon, &sec->tk4, PON_PLOAM_TK4_MS);

	sec->state = SECURITY_KN1;
	airoha_pon_rx_key_valid(pon, AIROHA_PON_KEY_AES_UC0 + group, false);

	ret = security_uc_key_create(pon, group);
	if (ret)
		return ret;

	sec->state = SECURITY_KN2;
	return 0;
}

/**
 * security_generate_action() - choose the answer to a Key_Control(Generate)
 * @sec: the key machinery
 * @index: the key index the OLT names, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 *
 * A Generate for the key in exchange sends it again, in KN2 only. A Generate
 * for the active key revokes it: the OLT sends one only to recover from a
 * key mismatch. Any other Generate makes a new key; in KN2 that is the
 * ONU's choice the text allows. See ITU-T G.9807.1 clauses C.15.5.3.1 and
 * C.15.5.3.3.
 *
 * Context: Any context.
 * Return: the action.
 */
static enum security_generate_action
security_generate_action(const struct airoha_pon_security *sec, u8 index)
{
	if (sec->state == SECURITY_KN2 && index == sec->report_index)
		return SECURITY_GENERATE_RESEND;
	if (index == sec->active_index)
		return SECURITY_GENERATE_REVOKE;
	return SECURITY_GENERATE_NEW;
}

/**
 * security_key_generate() - answer Key_Control(Generate)
 * @pon: the PON MAC
 * @index: the key index the OLT names, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 * @seq_no: the sequence number to echo
 *
 * An exchange in KN1 or KN2 whose TK4 expired, with the expiry still queued,
 * is aborted first. Makes a new key unless the exchange is in KN2 and the OLT
 * names the key in exchange, which is sent again. Sends Key_Report(NewKey),
 * makes the key valid to receive and starts TK5. See ITU-T G.9807.1 clause
 * C.15.5.3.3 and Table C.11.26.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Sleeps.
 * Return: 0, or the error of security_key_new(), which sends nothing.
 */
static int security_key_generate(struct airoha_pon *pon, u8 index, u8 seq_no)
{
	struct airoha_pon_security *sec = &pon->security;
	int group = index - PON_PLOAM_KEY_INDEX_FIRST;
	enum security_generate_action action;
	int ret;

	if ((sec->state == SECURITY_KN1 || sec->state == SECURITY_KN2) &&
	    !timer_pending(&sec->tk4.timer))
		security_key_abort(pon);

	action = security_generate_action(sec, index);
	if (action != SECURITY_GENERATE_RESEND) {
		ret = security_key_new(pon, index, action);
		if (ret) {
			dev_warn_ratelimited(pon->dev,
					     "data key creation failed: %d\n",
					     ret);
			return ret;
		}
	}

	sec->report_index = index;
	sec->report_seq_no = seq_no;

	airoha_pon_ploam_send_key_report(pon, seq_no,
					 PON_PLOAM_KEY_REPORT_TYPE_NEW,
					 index, PON_PLOAM_KEY_FRAGMENT_FIRST,
					 sec->wrapped_key, SECURITY_KEY_LEN);
	airoha_pon_rx_key_valid(pon, AIROHA_PON_KEY_AES_UC0 + group, true);
	security_timer_start(pon, &sec->tk5, PON_PLOAM_TK5_MS);
	return 0;
}

/**
 * security_confirm_action() - choose the answer to a Key_Control(Confirm)
 * @sec: the key machinery
 * @index: the key index the OLT names, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 *
 * A Confirm for the active key is a key check, in KN2 and in KN4. A Confirm
 * for the key in exchange switches to it, in KN2 only. Any other Confirm
 * names a slot that holds no key the OLT knows: no state transition. See
 * ITU-T G.9807.1 clauses C.15.5.3.1 and C.15.5.3.3.
 *
 * Context: Any context.
 * Return: the action.
 */
static enum security_confirm_action
security_confirm_action(const struct airoha_pon_security *sec, u8 index)
{
	if (sec->state != SECURITY_KN2 && sec->state != SECURITY_KN4)
		return SECURITY_CONFIRM_IGNORE;
	if (index == sec->active_index)
		return SECURITY_CONFIRM_CHECK;
	if (sec->state == SECURITY_KN2 && index == sec->report_index)
		return SECURITY_CONFIRM_SWITCH;
	return SECURITY_CONFIRM_IGNORE;
}

/**
 * security_key_name_get() - compute the Key_Name of a unicast data key
 * @pon: the PON MAC
 * @index: the key index, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 * @hash: SECURITY_CMAC_RESULT_LEN bytes, filled with the engine result; the
 *	first SECURITY_KEY_LEN bytes are the Key_Name
 *
 * The Key_Name is AES-CMAC(KEK, encryption_key |
 * 0x33313431353932363533353839373933) of ITU-T G.9807.1 clause C.11.3.4.3;
 * PON_PLOAM_KEY_NAME_CONSTANT holds the constant.
 *
 * Context: The instance's context. Sleeps.
 * Return: 0, or the error of airoha_pon_cmac_hash().
 */
static int security_key_name_get(struct airoha_pon *pon, u8 index, u8 *hash)
{
	u8 kek = AIROHA_PON_CMAC_KEY_KEK + security_kek_group(pon);
	struct airoha_pon_security *sec = &pon->security;
	int group = index - PON_PLOAM_KEY_INDEX_FIRST;
	u8 msg[SECURITY_CONFIRM_MSG_LEN];
	int ret;

	memcpy(msg, sec->uc_key[group], SECURITY_KEY_LEN);
	memcpy(msg + SECURITY_KEY_LEN, PON_PLOAM_KEY_NAME_CONSTANT,
	       PON_PLOAM_KEY_NAME_CONSTANT_LEN);

	ret = airoha_pon_cmac_hash(pon, kek,
				   AIROHA_PON_CMAC_DIR_NORMAL, msg, sizeof(msg),
				   hash, SECURITY_CMAC_RESULT_LEN);
	memzero_explicit(msg, sizeof(msg));
	if (ret)
		dev_warn_ratelimited(pon->dev,
				     "data key confirm hash failed: %d\n", ret);

	return ret;
}

/**
 * security_key_check() - answer a Key_Control(Confirm) for the active key
 * @pon: the PON MAC
 * @index: the key index of the active key
 * @seq_no: the sequence number to echo
 *
 * Sends Key_Report(ExistingKey) with the Key_Name of the active key. The
 * state, the timers, the key slots and the transmit key stay as they are:
 * ITU-T G.9807.1 clause C.15.5.3.3 makes the key check no state transition.
 * See also Table C.11.26.
 *
 * Context: The instance's context. Sleeps.
 * Return: 0, or the error of security_key_name_get(), which sends nothing.
 */
static int security_key_check(struct airoha_pon *pon, u8 index, u8 seq_no)
{
	u8 hash[SECURITY_CMAC_RESULT_LEN] = {};
	int ret;

	ret = security_key_name_get(pon, index, hash);
	if (ret)
		return ret;

	airoha_pon_ploam_send_key_report(pon, seq_no,
					 PON_PLOAM_KEY_REPORT_TYPE_EXISTING,
					 index, PON_PLOAM_KEY_FRAGMENT_FIRST,
					 hash, SECURITY_KEY_LEN);
	return 0;
}

/**
 * security_key_switch() - make the key in exchange the transmit key
 * @pon: the PON MAC
 * @index: the key index of the key in exchange
 * @seq_no: the sequence number to echo
 *
 * Stops TK5, computes the Key_Name of the key, moves to KN3, makes the key
 * valid to transmit, clears the other key with its driver copy and the
 * wrapped key, sends Key_Report(ExistingKey) with the Key_Name, stops TK4
 * and moves to KN4 with the key active. See ITU-T G.9807.1 clause
 * C.15.5.3.3 and Table C.11.26.
 *
 * The confirmation hash is computed before the keys are switched, so a hash
 * the engine cannot produce leaves the keys as they were, with TK5 stopped
 * and TK4 running on: the OLT sees no report rather than one with an empty
 * digest.
 *
 * Context: The instance's context. Sleeps.
 * Return: 0, or the error of security_key_name_get(), which sends nothing.
 */
static int security_key_switch(struct airoha_pon *pon, u8 index, u8 seq_no)
{
	struct airoha_pon_security *sec = &pon->security;
	int group = index - PON_PLOAM_KEY_INDEX_FIRST;
	int old_slot = AIROHA_PON_KEY_AES_UC0 + !group;
	u8 hash[SECURITY_CMAC_RESULT_LEN] = {};
	int ret;

	security_timer_stop(pon, &sec->tk5);

	ret = security_key_name_get(pon, index, hash);
	if (ret)
		return ret;

	sec->state = SECURITY_KN3;

	airoha_pon_tx_key_set(pon, group == SECURITY_GROUP1, true);
	airoha_pon_rx_key_valid(pon, old_slot, false);
	security_uc_key_clear(pon, !group);
	memzero_explicit(sec->wrapped_key, sizeof(sec->wrapped_key));

	airoha_pon_ploam_send_key_report(pon, seq_no,
					 PON_PLOAM_KEY_REPORT_TYPE_EXISTING,
					 index, PON_PLOAM_KEY_FRAGMENT_FIRST,
					 hash, SECURITY_KEY_LEN);

	security_timer_stop(pon, &sec->tk4);
	sec->state = SECURITY_KN4;
	sec->active_index = index;
	return 0;
}

/**
 * security_key_confirm() - answer Key_Control(Confirm)
 * @pon: the PON MAC
 * @index: the key index the OLT names, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 * @seq_no: the sequence number to echo
 *
 * Checks the active key, switches to the key in exchange, or changes
 * nothing, as security_confirm_action() chooses.
 *
 * Context: The instance's context. Sleeps.
 * Return: 0 after a Key_Report, -ENOKEY for a Confirm that names no key the
 * ONU can confirm, or the error of the key hash.
 */
static int security_key_confirm(struct airoha_pon *pon, u8 index, u8 seq_no)
{
	switch (security_confirm_action(&pon->security, index)) {
	case SECURITY_CONFIRM_CHECK:
		return security_key_check(pon, index, seq_no);
	case SECURITY_CONFIRM_SWITCH:
		return security_key_switch(pon, index, seq_no);
	case SECURITY_CONFIRM_IGNORE:
		break;
	}

	return -ENOKEY;
}

/**
 * security_tk4_expire() - abort the key exchange when TK4 expires
 * @pdev: the net/pon device
 * @work: the work item of the instance's security.tk4 timer
 *
 * TK4 is the ONU key exchange waiting timer of ITU-T G.9807.1 clause
 * C.15.5.3.3.
 *
 * Context: The instance's context, with @pdev->lock held.
 */
static void security_tk4_expire(struct pon_dev *pdev, struct pon_work *work)
{
	security_key_abort(pdev->drv_priv);
}

/**
 * security_tk5_expire() - send Key_Report(NewKey) again when TK5 expires
 * @pdev: the net/pon device
 * @work: the work item of the instance's security.tk5 timer
 *
 * Resends the wrapped key with the index and the sequence number last
 * reported. Restarts TK5, the Key Ack waiting timer of ITU-T G.9807.1
 * clause C.15.5.3.3.
 *
 * Context: The instance's context, with @pdev->lock held.
 */
static void security_tk5_expire(struct pon_dev *pdev, struct pon_work *work)
{
	struct airoha_pon *pon = pdev->drv_priv;
	struct airoha_pon_security *sec = &pon->security;

	airoha_pon_ploam_send_key_report(pon, sec->report_seq_no,
					 PON_PLOAM_KEY_REPORT_TYPE_NEW,
					 sec->report_index,
					 PON_PLOAM_KEY_FRAGMENT_FIRST,
					 sec->wrapped_key, SECURITY_KEY_LEN);
	security_timer_start(pon, &sec->tk5, PON_PLOAM_TK5_MS);
}

/**
 * airoha_pon_security_keys_derive() - derive the integrity keys and the KEK
 * @pon: the PON MAC
 *
 * The Burst_Profile handler calls it in O2-3, O4 and O5, where the MAC runs,
 * when the inputs of the derivation changed. Derives group 1 first, then
 * group 0, in place; the key indices and the data keys stay as they are.
 * With a secure mutual association the slots that hold its keys are left
 * out of both and derived again from its MSK, since the SK binds the
 * PON-TAG too; so no slot of the association holds another key meanwhile.
 * Records the PON-TAG the MAC holds and clears keys_stale once all succeed.
 * Warns if a derivation fails. The derivation is done before the next
 * downstream message is handled, so a Key_Control that follows the
 * Burst_Profile wraps its key under the new KEK. See ITU-T G.9807.1 clauses
 * C.15.3 and C.15.3.3.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 */
void airoha_pon_security_keys_derive(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;
	unsigned int keys;
	int ret;

	keys = SECURITY_KEYS_ALL & ~security_sma_keys(sec, SECURITY_GROUP1);
	ret = security_default_keys_derive(pon, keys);
	keys = SECURITY_KEYS_ALL & ~security_sma_keys(sec, SECURITY_GROUP0);
	if (!ret)
		ret = security_reg_id_keys_derive(pon, keys);
	if (!ret && sec->sma_valid)
		ret = security_sma_keys_derive(pon, sec->sma_msk,
					       sec->sma_omci_group,
					       sec->sma_ploam_group);
	if (ret) {
		dev_warn_ratelimited(pon->dev,
				     "integrity key derivation failed: %d\n",
				     ret);
		return;
	}

	memcpy(pon->security.pon_tag, pon->onu.pon_tag, PON_PLOAM_PON_TAG_LEN);
	pon->security.keys_stale = false;
}

/**
 * airoha_pon_security_key_request() - answer a Key_Control message
 * @pon: the PON MAC
 * @index: the key index the OLT names, PON_PLOAM_KEY_INDEX_FIRST or
 *	PON_PLOAM_KEY_INDEX_SECOND
 * @control: generate a new key, or confirm one
 * @seq_no: the downstream sequence number to echo
 *
 * Generates or confirms the key and sends the Key_Report before the next
 * downstream message is handled. The Key_Control handler refuses a key index
 * that ITU-T G.9807.1 Table C.11.12 does not define. The codec reads the
 * control flag as one bit. The exchange follows clause C.15.5.3. A request
 * that sends no Key_Report returns an error, so that the handler answers it
 * with an Acknowledgment: clause C.11.1.3 asks for a response to every
 * Key_Control, broadcast too.
 *
 * Context: The instance's context, from the Key_Control handler, with the
 * net/pon instance lock held. May sleep.
 * Return: 0 after a Key_Report, -ENOKEY for a Confirm that names no key the
 * ONU can confirm, -ENODEV without a net/pon device, or the error of the key
 * creation or of the key hash.
 */
int airoha_pon_security_key_request(struct airoha_pon *pon, u8 index,
				    u8 control, u8 seq_no)
{
	struct pon_dev *pdev = READ_ONCE(pon->pdev);

	if (!pdev)
		return -ENODEV;

	if (control == PON_PLOAM_KEY_CONTROL_GENERATE)
		return security_key_generate(pon, index, seq_no);

	return security_key_confirm(pon, index, seq_no);
}

/**
 * airoha_pon_security_registration() - switch the keys of an authentication
 * @pon: the PON MAC
 *
 * Called when Request_Registration arrives in O5, before the Registration
 * message goes out. After an OMCI authentication, the first one sets the
 * PLOAM_IK, and with it the KEK, to the group of the association keys
 * (ITU-T G.9807.1 clause C.15.8.2); a repeated one changes nothing while
 * the association holds, as the OLT keeps the association keys (clause
 * C.15.3). Without an association nothing changes: the MAC switched to the
 * keys of the Registration_ID in O4.
 *
 * Context: The instance's context.
 */
void airoha_pon_security_registration(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	if (!sec->sma_switch_pending)
		return;

	sec->sma_switch_pending = false;
	airoha_pon_key_index_set(pon, false, sec->sma_ploam_group);
}

/**
 * airoha_pon_security_msk_set() - take the MSK of an OMCI authentication
 * @pon: the PON MAC
 * @msk: the AIROHA_PON_KEY_LEN bytes of the master session key
 *
 * Derives the SK, then the OMCI_IK into the key group the OMCI index does
 * not use and the PLOAM_IK and the KEK into the one the PLOAM index does
 * not use (security_sma_keys_derive()), as the vendor driver's
 * gponDevKeySetOmciBasedMSK() does; so a second authentication before the
 * Registration overwrites no key in use. The OMCI_IK switches at once, so
 * the next OMCI message, the status change of the authentication, carries
 * the new MIC. The PLOAM_IK and the KEK switch once, when the Registration
 * answers the next Request_Registration
 * (airoha_pon_security_registration()). See ITU-T G.9807.1 clause
 * C.15.8.2. A derivation that fails leaves the indices and the association
 * as they were and marks the keys stale, as the idle slots may hold part of
 * the new keys.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Return: 0, -ENETDOWN while the MAC reset is held, or -ETIMEDOUT if a
 * derivation does not finish.
 */
int airoha_pon_security_msk_set(struct airoha_pon *pon, const u8 *msk)
{
	struct airoha_pon_security *sec = &pon->security;
	int ploam_group;
	int omci_group;
	int ret;

	if (airoha_pon_mac_held(pon))
		return -ENETDOWN;

	omci_group = !airoha_pon_security_omci_ik_idx_get(pon);
	ploam_group = !airoha_pon_security_ploam_ik_idx_get(pon);
	ret = security_sma_keys_derive(pon, msk, omci_group, ploam_group);
	if (ret) {
		sec->keys_stale = true;
		return ret;
	}

	memcpy(sec->sma_msk, msk, SECURITY_KEY_LEN);
	sec->sma_omci_group = omci_group;
	sec->sma_ploam_group = ploam_group;
	sec->sma_valid = true;
	sec->sma_switch_pending = true;
	airoha_pon_key_index_set(pon, true, omci_group);
	return 0;
}

/**
 * airoha_pon_security_bcast_key_set() - install or clear a broadcast data key
 * @pon: the PON MAC
 * @index: the key index of the multicast GEM frames, 1 or 2
 * @wrapped: the AIROHA_PON_KEY_LEN bytes of the key encrypted with the KEK,
 *	or NULL to clear the index
 *
 * The OLT encrypts a broadcast key with AES-ECB under the KEK (ITU-T
 * G.9807.1 clause C.15.5.4). The key is decrypted with the KEK in use and
 * written to the broadcast slot of its index, which is made invalid to
 * receive while it is written; key index 1 takes AES_BC_IDX0, index 2
 * AES_BC_IDX1, as the vendor driver's xmcs_set_omci_broadcast_key() does.
 *
 * Context: The instance's context, with the net/pon instance lock held.
 * Return: 0, -EINVAL for another index, or the error of aes_expandkey().
 */
int airoha_pon_security_bcast_key_set(struct airoha_pon *pon, u8 index,
				      const u8 *wrapped)
{
	struct airoha_pon_security *sec = &pon->security;
	struct crypto_aes_ctx kek_ctx;
	u8 key[SECURITY_KEY_LEN];
	int slot;
	int ret;

	if (index != PON_PLOAM_KEY_INDEX_FIRST &&
	    index != PON_PLOAM_KEY_INDEX_SECOND)
		return -EINVAL;
	slot = AIROHA_PON_KEY_AES_BC0 + index - PON_PLOAM_KEY_INDEX_FIRST;

	airoha_pon_rx_key_valid(pon, slot, false);
	if (!wrapped)
		return airoha_pon_key_write(pon, slot, NULL);

	ret = aes_expandkey(&kek_ctx, sec->kek[security_kek_group(pon)],
			    SECURITY_KEY_LEN);
	if (!ret) {
		aes_decrypt(&kek_ctx, key, wrapped);
		airoha_pon_key_write(pon, slot, key);
		airoha_pon_rx_key_valid(pon, slot, true);
	}

	memzero_explicit(&kek_ctx, sizeof(kek_ctx));
	memzero_explicit(key, sizeof(key));
	return ret;
}

static void security_sma_discard(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	airoha_pon_key_write(pon, AIROHA_PON_KEY_MSK, NULL);
	airoha_pon_key_write(pon, AIROHA_PON_KEY_OMCI_IK0, NULL);
	airoha_pon_key_write(pon, AIROHA_PON_KEY_OMCI_IK1, NULL);
	airoha_pon_key_write(pon, AIROHA_PON_KEY_KEK0, NULL);
	airoha_pon_key_write(pon, AIROHA_PON_KEY_KEK1, NULL);
	airoha_pon_key_write(pon, AIROHA_PON_KEY_PLOAM_IK0, NULL);
	security_default_ploam_ik_write(pon);
	memzero_explicit(sec->kek, sizeof(sec->kek));

	sec->sma_valid = false;
	sec->sma_switch_pending = false;
	memzero_explicit(sec->sma_msk, sizeof(sec->sma_msk));
	sec->keys_stale = true;
}

/**
 * airoha_pon_security_reset() - discard the key state on a deactivation
 * @pon: the PON MAC
 *
 * Stops TK4 and TK5, returns the data key exchange to KN0 and clears the
 * unicast data keys the driver holds. Makes the four data key slots of the
 * MAC and the transmit key invalid and clears the slots: the exchange runs
 * in O5 only; the data keys are invalidated when the ONU is activated again
 * (ITU-T G.9807.1 clause C.15.5.3). The integrity key indices are the
 * MAC's: its reset returns them to key group 1, the group of the default
 * PLOAM_IK used at the start of ONU activation (clause C.15.8.1). The MSK
 * of an OMCI authentication, the keys derived from it and the association
 * go too: clause C.15.2.2 discards them at the start of the activation
 * cycle. A second authentication uses the other key group, so both groups
 * can hold such keys: the MSK register, both groups and the driver copies of
 * the KEKs are cleared, and the PLOAM_IK slot of group 1 gets the default
 * PLOAM_IK again. An association marks the keys stale, so the next
 * Burst_Profile in O2-3 derives both groups again.
 *
 * Context: Called with the net/pon instance lock held.
 */
void airoha_pon_security_reset(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	if (sec->sma_valid)
		security_sma_discard(pon);

	airoha_pon_security_stop(pon);
	sec->state = SECURITY_KN0;
	sec->active_index = 0;
	memzero_explicit(sec->uc_key, sizeof(sec->uc_key));
	memzero_explicit(sec->wrapped_key, sizeof(sec->wrapped_key));
	security_data_keys_drop(pon, AIROHA_PON_KEY_AES_BC1, true);
}

/**
 * airoha_pon_security_data_keys_invalidate() - mark every data key invalid
 * @pon: the PON MAC
 *
 * Clears the four receive data key valid bits and the transmit key valid
 * bit; the key slots themselves are left alone. ITU-T G.9807.1 clause
 * C.15.5.3 invalidates the data encryption keys when the ONU is activated
 * or reactivated.
 *
 * Context: Any context.
 */
void airoha_pon_security_data_keys_invalidate(struct airoha_pon *pon)
{
	security_data_keys_drop(pon, AIROHA_PON_KEY_AES_BC1, false);
}

/**
 * airoha_pon_security_stop() - stop the data key exchange
 * @pon: the PON MAC
 *
 * Stops TK4 and TK5. An exchange in progress (KN1, KN2 or KN3) is abandoned:
 * it returns to KN4 when a confirmed key exists, to KN0 otherwise. KN0 and
 * KN4 stay. The data keys and their slots are left alone. ITU-T G.9807.1
 * clause C.15.5.3 runs the exchange in O5 only. Does nothing before the
 * net/pon device exists.
 *
 * Context: Called with the net/pon instance lock held, from the enable op,
 * from the O6 entry or from airoha_pon_security_reset().
 */
void airoha_pon_security_stop(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	if (!pon->pdev)
		return;

	security_timer_stop(pon, &sec->tk4);
	security_timer_stop(pon, &sec->tk5);

	sec->state = sec->active_index ? SECURITY_KN4 : SECURITY_KN0;
}

/**
 * airoha_pon_security_init() - set the key machinery up once
 * @pon: the PON MAC
 *
 * Initializes the timers and marks the keys as not derived yet.
 *
 * Context: Process context, at probe.
 */
void airoha_pon_security_init(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	pon_delayed_work_init(&sec->tk4, security_tk4_expire);
	pon_delayed_work_init(&sec->tk5, security_tk5_expire);
	sec->keys_stale = true;
}

/**
 * airoha_pon_security_start() - start the key machinery
 * @pon: the PON MAC
 *
 * Sets the integrity key indices of the MAC to key group 1, the group of the
 * default PLOAM_IK (ITU-T G.9807.1 clause C.15.8.1). Puts the data key
 * exchange in KN0.
 *
 * Context: Process context, at probe.
 */
void airoha_pon_security_start(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	sec->state = SECURITY_KN0;
	sec->active_index = 0;

	airoha_pon_key_index_set(pon, false, SECURITY_GROUP1);
	airoha_pon_key_index_set(pon, true, SECURITY_GROUP1);
}

/**
 * airoha_pon_security_exit() - stop the key machinery with the activation core
 * @pon: the PON MAC
 *
 * Shuts the timers down. Clears the registration id and the keys the driver
 * holds; the work items that were queued went when the net/pon
 * device unregistered.
 *
 * Context: Process context. Sleeps.
 */
void airoha_pon_security_exit(struct airoha_pon *pon)
{
	struct airoha_pon_security *sec = &pon->security;

	pon_delayed_work_shutdown(&sec->tk4);
	pon_delayed_work_shutdown(&sec->tk5);

	memzero_explicit(pon->onu.reg_id, sizeof(pon->onu.reg_id));
	memzero_explicit(sec->kek, sizeof(sec->kek));
	memzero_explicit(sec->uc_key, sizeof(sec->uc_key));
	memzero_explicit(sec->wrapped_key, sizeof(sec->wrapped_key));
	memzero_explicit(sec->sma_msk, sizeof(sec->sma_msk));
}

#if IS_ENABLED(CONFIG_NET_AIROHA_PON_KUNIT_TEST)
#include "airoha_pon_security_test.c"
#endif
