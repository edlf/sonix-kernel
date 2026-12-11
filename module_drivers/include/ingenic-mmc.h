/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exports of the Ingenic MMC/SDIO host drivers (ingenic_mmc.c,
 * ingenic_sdio.c) for the Wi-Fi and Bluetooth drivers.
 */
#ifndef __INGENIC_MMC_EXPORT_H__
#define __INGENIC_MMC_EXPORT_H__

int jzmmc_manual_detect(int index, int on);
int jzmmc_clk_ctrl(int index, int on);
void rtc32k_enable(void);
void rtc32k_disable(void);
int ingenic_bcmdhd_wlan_power_onoff(int flag);

#endif /* __INGENIC_MMC_EXPORT_H__ */
