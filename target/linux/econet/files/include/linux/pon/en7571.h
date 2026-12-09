/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 John Crispin <john@phrozen.org> */

#ifndef _LINUX_PON_EN7571_H
#define _LINUX_PON_EN7571_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct device;

#if IS_REACHABLE(CONFIG_PON_OPTICS_EN7571)
bool en7571_tx_supported(struct device *dev);
int en7571_tx_rearm(struct device *dev);
#else
static inline bool en7571_tx_supported(struct device *dev)
{
	return false;
}

static inline int en7571_tx_rearm(struct device *dev)
{
	return -EOPNOTSUPP;
}
#endif

#endif
