/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the HiBy AXP2101 driver (drivers/power/supply/axp2101.c) gives other
 * drivers beside its regulators.
 */
#ifndef __MFD_HIBY_AXP2101_H__
#define __MFD_HIBY_AXP2101_H__

#include <linux/errno.h>
#include <linux/kconfig.h>

struct regulator;

#if IS_REACHABLE(CONFIG_HIBY_AXP2101)
/*
 * regulator_disable() on BLDO1 and BLDO2, both off in the same register
 * write. Each must be enabled once, by the caller alone. On an error both
 * are still counted as enabled, and the call can be repeated.
 */
int axp2101_disable_bldo_pair(struct regulator *bldo1, struct regulator *bldo2);
#else
static inline int axp2101_disable_bldo_pair(struct regulator *bldo1,
					    struct regulator *bldo2)
{
	return -ENODEV;
}
#endif

#endif /* __MFD_HIBY_AXP2101_H__ */
