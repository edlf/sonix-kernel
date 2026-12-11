/* SPDX-License-Identifier: GPL-2.0 */
// The two CS43198 DACs of the HiBy R3 Pro II, for its sound card.

#ifndef __HIBY_CS43198_DUAL_H__
#define __HIBY_CS43198_DUAL_H__

#include <linux/types.h>

struct snd_soc_component;

// Before hw_params: the next prepare loads the DSD (DoP) register set.
void hiby_cs43198_dual_set_dsd(struct snd_soc_component *component, bool dsd);

#endif
