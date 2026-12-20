/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Reads of the Ingenic SADC AUX channels (ingenic_adc_aux.c) for the
 * drivers that poll them: the HiBy ADC keys, headphone remote and sound switch,
 * and the panel ID.
 */
#ifndef __MFD_INGENIC_ADC_AUX_H__
#define __MFD_INGENIC_ADC_AUX_H__

#include <linux/errno.h>
#include <linux/kconfig.h>

#if IS_REACHABLE(CONFIG_MFD_INGENIC_SADC_AUX)
/* One AUX channel in mV */
int ingenic_adc_aux_read_mv(unsigned int channel);
#else
static inline int ingenic_adc_aux_read_mv(unsigned int channel)
{
	return -ENODEV;
}
#endif

#endif /* __MFD_INGENIC_ADC_AUX_H__ */
