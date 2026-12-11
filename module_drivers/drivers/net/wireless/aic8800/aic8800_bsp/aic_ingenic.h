/* SPDX-License-Identifier: GPL-2.0 */
/* The Ingenic X1600 board side of aic8800_bsp: see aic_ingenic.c. */
#ifndef __AIC_INGENIC_H
#define __AIC_INGENIC_H

#define AIC_WLAN_RESET		0
#define AIC_WLAN_NORMAL		1

int aic_wlan_init(void);
int aic_wlan_deinit(void);
int aic_wlan_power_on(int flag);
int aic_wlan_power_off(int flag);

void aic_ingenic_init(void);
void aic_ingenic_exit(void);
int aic_ingenic_power_on(void);
void aic_ingenic_power_off(void);

#endif
