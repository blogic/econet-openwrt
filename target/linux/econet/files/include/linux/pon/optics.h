/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the PHY of a PON MAC needs from the laser driver of a soldered
 * optical front end.
 */

#ifndef _LINUX_PON_OPTICS_H
#define _LINUX_PON_OPTICS_H

#include <linux/types.h>

struct pon_optics;

/**
 * struct pon_optics_ops - operations of a laser driver
 * @tx_supported: tell whether the driver can run the laser. Without it the
 *	transmitter disable line of the board must stay active.
 * @tx_rearm: clear the latches that the chip set while the transmitter
 *	disable line was active. The PHY calls it after each release of the
 *	line.
 * @tx_timing_calibrate: measure the burst timing, optional. The PHY calls it
 *	with the transmitter disable line active, while it sends a test
 *	pattern that is locked to the reference clock.
 *
 * All operations can sleep.
 */
struct pon_optics_ops {
	bool (*tx_supported)(struct pon_optics *optics);
	int (*tx_rearm)(struct pon_optics *optics);
	int (*tx_timing_calibrate)(struct pon_optics *optics);
};

/**
 * struct pon_optics - a laser driver
 * @ops: the operations of the driver
 *
 * The driver embeds it and stores its address as the driver data of its I2C
 * client at the end of a successful probe.
 */
struct pon_optics {
	const struct pon_optics_ops *ops;
};

#endif
