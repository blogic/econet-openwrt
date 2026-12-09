/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 John Crispin <john@phrozen.org>
 *
 * Based on airoha_xpon.h of https://github.com/cjdelisle/econet_xpon
 */

#ifndef ECONET_GPON_H
#define ECONET_GPON_H

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/netdevice.h>
#include <linux/phy/phy.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/xarray.h>
#include <net/pon.h>

#define ECONET_GPON_NUM_SLOTS		32
#define ECONET_GPON_NUM_QUEUES		8
#define ECONET_GPON_NUM_PORTS		4096
#define ECONET_GPON_BLOCK_PORTS		16
#define ECONET_GPON_NUM_BLOCKS		\
	(ECONET_GPON_NUM_PORTS / ECONET_GPON_BLOCK_PORTS)
#define ECONET_GPON_NUM_COUNTERS	256
#define ECONET_GPON_NUM_GEMS		(ECONET_GPON_NUM_COUNTERS - 1)
#define ECONET_GPON_DEFAULT_SLOT	0
#define ECONET_GPON_ALLOC_NONE		U16_MAX
#define ECONET_GPON_RX_FIFO_LEN		64
#define ECONET_GPON_PLOAM_REPEAT	3
#define ECONET_GPON_GTC_FOLD_MS		60000
#define ECONET_GPON_PLOAM_COPY_MS	10
#define ECONET_GPON_TX_QUEUE_LEN	16
#define ECONET_GPON_TX_RETRY_MS		4
#define ECONET_GPON_TX_TRIES		25
#define ECONET_GPON_FRAMES_PER_MS	8
#define ECONET_GPON_TO1_MAX		20
#define ECONET_GPON_PEE_MS		3000
#define ECONET_GPON_PEE_TX_MS		1000
#define ECONET_GPON_MAX_MTU		2000

enum econet_gpon_timer {
	ECONET_GPON_TIMER_TO1,
	ECONET_GPON_TIMER_TO2,
	ECONET_GPON_TIMER_BER,
	ECONET_GPON_TIMER_PEE,
	ECONET_GPON_TIMER_PEE_TX,
	ECONET_GPON_TIMER_TX,
	ECONET_GPON_NUM_TIMERS,
};

enum econet_gpon_gtc_id {
	ECONET_GPON_GTC_RX_FRAMES,
	ECONET_GPON_GTC_HEC_ONE_BIT,
	ECONET_GPON_GTC_HEC_TWO_BITS,
	ECONET_GPON_GTC_HEC_UNCORRECTABLE,
	ECONET_GPON_GTC_BIP_ERRORS,
	ECONET_GPON_NUM_GTC,
};

struct econet_gpon;

struct econet_gpon_gtc_count {
	u64 total;
	u32 last;
	bool valid;
};

struct econet_gpon_msg {
	u8 body[PON_GPON_PLOAM_BODY_LEN];
	ktime_t rx_time;
	bool sn_request;
};

struct econet_gpon_up {
	u8 body[PON_GPON_PLOAM_BODY_LEN];
	u8 copies;
};

struct econet_gpon_timer_work {
	struct pon_delayed_work dwork;
	struct econet_gpon *gpon;
	enum econet_gpon_timer id;
};

struct econet_gpon_gem {
	struct pon_gem_stats stats;
	struct rcu_head rcu;
	u16 alloc_id;
	u16 tcont_index;
	u8 queue;
	bool upstream;
};

struct econet_gpon_ploam_stats {
	u64 rx_ploam;
	u64 rx_burst_profile;
	u64 rx_ranging_time;
	u64 rx_deactivate_onu_id;
	u64 rx_disable_serial_number;
	u64 rx_request_registration;
	u64 rx_assign_alloc_id;
	u64 rx_key_control;
	u64 rx_assign_onu_id;
	u64 rx_pon_id;
	u64 rx_unknown;
	u64 tx_ploam;
	u64 tx_registration;
	u64 tx_key_report;
	u64 tx_acknowledge;
	u64 tx_unsent;
	atomic_t tx_dying_gasp;
};

struct econet_gpon_ploam {
	struct econet_gpon_up tx_queue[ECONET_GPON_TX_QUEUE_LEN];
	struct econet_gpon_ploam_stats stats;
	struct pon_gpon_ploam_down last;
	enum pon_ploam_state state;
	ktime_t last_time;
	ktime_t ber_end;
	u8 password[PON_GPON_PLOAM_PASSWORD_LEN];
	u8 serial[PON_GPON_PLOAM_SN_LEN];
	u8 key[PON_GPON_PLOAM_KEY_LEN];
	u32 ber_interval_ms;
	u32 bip_errors;
	u16 omcc;
	u32 eqd;
	u8 key_index;
	u8 rei_seq;
	u8 repeats;
	u8 onu_id;
	u8 to1_count;
	u8 tx_queued;
	u8 tx_tries;
	bool sn_requested;
	bool key_sent;
	bool omcc_valid;
	bool serial_set;
	bool disabled;
	bool running;
	bool link;
};

struct econet_gpon {
	DECLARE_KFIFO(rx_fifo, struct econet_gpon_msg, ECONET_GPON_RX_FIFO_LEN);
	DECLARE_BITMAP(encrypted, ECONET_GPON_NUM_PORTS);
	DECLARE_BITMAP(counted, ECONET_GPON_NUM_PORTS);
	struct econet_gpon_timer_work timers[ECONET_GPON_NUM_TIMERS];
	struct econet_gpon_gtc_count gtc[ECONET_GPON_NUM_GTC];
	struct phy_pon_gpon_overhead overhead;
	u16 block_base[ECONET_GPON_NUM_BLOCKS];
	u16 slot_alloc[ECONET_GPON_NUM_SLOTS];
	struct econet_gpon_ploam ploam;
	struct reset_control *rst;
	struct net_device *netdev;
	struct pon_delayed_work restart_work;
	struct pon_work report_work;
	struct pon_work irq_work;
	struct pon_delayed_work gtc_work;
	struct pon_dev *pdev;
	struct pon_pcs *pcs;
	struct regmap *scu;
	atomic_t tx_refused;
	struct device *dev;
	void __iomem *base;
	spinlock_t tx_lock;
	struct xarray gems;
	struct phy *phy;
	u32 byte_delay;
	int gasp_irq;
	u16 omcc_port;
	u8 bit_delay;
	bool omcc_on;
	bool gems_on;
	bool ploamd_overrun;
	bool tx_unsupported;
	int irq;
};

void econet_gpon_ploam_init(struct econet_gpon *gpon);
void econet_gpon_ploam_start(struct econet_gpon *gpon);
void econet_gpon_ploam_stop(struct econet_gpon *gpon);
void econet_gpon_ploam_disable(struct econet_gpon *gpon);
void econet_gpon_ploam_link(struct econet_gpon *gpon, bool up);
void econet_gpon_ploam_rx(struct econet_gpon *gpon, const u8 *body,
			  ktime_t rx_time);
void econet_gpon_ploam_sn_request(struct econet_gpon *gpon);
void econet_gpon_ploam_queue_run(struct econet_gpon *gpon);
void econet_gpon_ploam_timeout(struct econet_gpon *gpon,
			       enum econet_gpon_timer timer);
void econet_gpon_ploam_stats_get(struct econet_gpon *gpon,
				 struct pon_tc_stats *stats);

void econet_gpon_gtc_sync(struct econet_gpon *gpon);
void econet_gpon_gtc_fold(struct econet_gpon *gpon);
void econet_gpon_gtc_stats_get(struct econet_gpon *gpon,
			       struct pon_tc_stats *stats);

void econet_gpon_state_report(struct econet_gpon *gpon,
			      enum pon_ploam_state state);
void econet_gpon_omcc_report(struct econet_gpon *gpon);
void econet_gpon_alarm_set(struct econet_gpon *gpon, enum pon_alarm alarm,
			   bool raised);
void econet_gpon_timer_start(struct econet_gpon *gpon,
			     enum econet_gpon_timer timer, unsigned int ms);
void econet_gpon_timer_stop(struct econet_gpon *gpon,
			    enum econet_gpon_timer timer);
int econet_gpon_bip_errors_get(struct econet_gpon *gpon, u32 *errors);
void econet_gpon_restart(struct econet_gpon *gpon);

void econet_gpon_hw_irq_mask(struct econet_gpon *gpon);
void econet_gpon_hw_irq_unmask(struct econet_gpon *gpon);
u32 econet_gpon_hw_irq_ack(struct econet_gpon *gpon);
void econet_gpon_hw_events_queue(struct econet_gpon *gpon, u32 status);
unsigned int econet_gpon_hw_ploam_send(struct econet_gpon *gpon,
				       const u8 *body, unsigned int copies);
int econet_gpon_hw_start(struct econet_gpon *gpon);
void econet_gpon_hw_stop(struct econet_gpon *gpon);
int econet_gpon_hw_reset(struct econet_gpon *gpon);
void econet_gpon_hw_activation_reset(struct econet_gpon *gpon);
void econet_gpon_hw_serial_set(struct econet_gpon *gpon, const u8 *serial);
void econet_gpon_hw_state_set(struct econet_gpon *gpon,
			      enum pon_ploam_state state);
void econet_gpon_hw_tx_set(struct econet_gpon *gpon, bool on);
void econet_gpon_hw_onu_id_set(struct econet_gpon *gpon, u8 onu_id);
void econet_gpon_hw_overhead_set(struct econet_gpon *gpon,
				 const struct pon_gpon_ploam_overhead *msg);
void econet_gpon_hw_burst_length_set(struct econet_gpon *gpon, u8 preranged,
				     u8 ranged);
void econet_gpon_hw_eqd_set(struct econet_gpon *gpon, u32 eqd);
void econet_gpon_hw_eqd_adjust(struct econet_gpon *gpon, u32 from, u32 to);
void econet_gpon_hw_key_load(struct econet_gpon *gpon, const u8 *key);
void econet_gpon_hw_key_switch_set(struct econet_gpon *gpon, u32 superframe);
int econet_gpon_hw_omcc_set(struct econet_gpon *gpon, u16 port, bool on);
int econet_gpon_hw_gem_set(struct econet_gpon *gpon, u16 port, bool valid,
			   bool encrypted);
int econet_gpon_hw_gem_base_set(struct econet_gpon *gpon, unsigned int block,
				u16 base);
int econet_gpon_hw_gem_stats_take(struct econet_gpon *gpon, u16 port,
				  struct pon_gem_stats *stats);
int econet_gpon_hw_tcont_set(struct econet_gpon *gpon, unsigned int slot,
			     u16 alloc_id, bool valid);
int econet_gpon_hw_response_time_get(struct econet_gpon *gpon, u32 *ns);
u32 econet_gpon_hw_gtc_count_get(struct econet_gpon *gpon,
				 enum econet_gpon_gtc_id id);
bool econet_gpon_hw_upstream_fec_get(struct econet_gpon *gpon);

int econet_gpon_alloc_assign(struct econet_gpon *gpon, u16 alloc_id);
void econet_gpon_alloc_release(struct econet_gpon *gpon, u16 alloc_id);
int econet_gpon_alloc_default_set(struct econet_gpon *gpon, u8 onu_id);
void econet_gpon_alloc_flush(struct econet_gpon *gpon);
int econet_gpon_alloc_slot_get(struct econet_gpon *gpon, u16 alloc_id);
int econet_gpon_port_encrypt(struct econet_gpon *gpon, u16 port,
			     bool encrypted);
void econet_gpon_encrypt_flush(struct econet_gpon *gpon);
int econet_gpon_omcc_set(struct econet_gpon *gpon, u16 port, bool on);
void econet_gpon_gem_ports_set(struct econet_gpon *gpon, bool on);
void econet_gpon_gem_ports_forget(struct econet_gpon *gpon);
void econet_gpon_gem_counters_reset(struct econet_gpon *gpon);
void econet_gpon_tables_init(struct econet_gpon *gpon);
void econet_gpon_tables_exit(struct econet_gpon *gpon);

int econet_gpon_tcont_set(struct pon_dev *pdev,
			  const struct pon_tcont_cfg *cfg,
			  struct netlink_ext_ack *extack);
int econet_gpon_tcont_clear(struct pon_dev *pdev,
			    const struct pon_tcont_cfg *cfg,
			    struct netlink_ext_ack *extack);
int econet_gpon_tcont_channel(struct pon_dev *pdev,
			      const struct pon_tcont_cfg *cfg);
int econet_gpon_gem_add(struct pon_dev *pdev, const struct pon_gem_cfg *cfg,
			struct netlink_ext_ack *extack);
int econet_gpon_gem_del(struct pon_dev *pdev, u16 gem_id,
			struct netlink_ext_ack *extack);
int econet_gpon_gem_stats(struct pon_dev *pdev, u16 gem_id,
			  struct pon_gem_stats *stats);
int econet_gpon_gem_encrypted(struct pon_dev *pdev, u16 gem_id,
			      bool *encrypted);
int econet_gpon_gem_tx_get(struct econet_gpon *gpon, u16 gem_id,
			   struct pon_tx_info *info, u16 *tcont_index);
int econet_gpon_gem_xmit(struct pon_dev *pdev, u16 gem_id,
			 struct sk_buff *skb);
int econet_gpon_conduit_xmit(struct econet_gpon *gpon, struct sk_buff *skb,
			     const struct pon_tx_info *info);
int econet_gpon_omci_xmit(struct pon_dev *pdev, struct sk_buff *skb);
int econet_gpon_omci_verify(struct pon_dev *pdev, struct sk_buff *skb);

int econet_gpon_net_create(struct econet_gpon *gpon);
void econet_gpon_net_destroy(struct econet_gpon *gpon);

#endif
