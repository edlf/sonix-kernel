/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The GPIO port lock of the Ingenic pinctrl driver (pinctrl-ingenic.c),
 * also taken by the SoC gpio.c code in arch/mips.
 */
#ifndef __INGENIC_PINCTRL_EXPORT_H__
#define __INGENIC_PINCTRL_EXPORT_H__

unsigned long ingenic_pinctrl_lock(int port);
void ingenic_pinctrl_unlock(int port, unsigned long flags);

#endif /* __INGENIC_PINCTRL_EXPORT_H__ */
