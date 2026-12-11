/* SPDX-License-Identifier: GPL-2.0 */
// The HBC3000 FPGA of the HiBy R3 Pro II, for its sound card.

#ifndef __HIBY_HBC3000_H__
#define __HIBY_HBC3000_H__

#include <linux/types.h>

struct device;
struct device_node;
struct hbc3000;

#define HBC3000_MODE_PCM	0
#define HBC3000_MODE_DOP	2

// The HBC3000 behind a phandle, or an ERR_PTR (-EPROBE_DEFER before it has
// probed).
struct hbc3000 *hbc3000_get(struct device *dev, struct device_node *np);

// Sleep. enable powers the FPGA and loads its configuration if it lacks it.
int hbc3000_enable(struct hbc3000 *h);
void hbc3000_disable(struct hbc3000 *h);
void hbc3000_set_spdif(struct hbc3000 *h, bool spdif);

// Atomic-safe: SPI words and the run line only.
void hbc3000_run(struct hbc3000 *h, bool run);
int hbc3000_set_rate(struct hbc3000 *h, unsigned int rate, int mode);
void hbc3000_set_gpo(struct hbc3000 *h, u8 pin, bool value);
void hbc3000_xtal_power_down(struct hbc3000 *h, int xtal, bool down);

#endif
